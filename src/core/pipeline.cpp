#include "pipeline.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

namespace gs {

int64_t now_us() {
	return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

namespace {

std::string av_error(int err) {
	char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
	av_strerror(err, buf, sizeof(buf));
	return buf;
}

int interrupt_cb(void *opaque) {
	return static_cast<std::atomic<bool> *>(opaque)->load() ? 1 : 0;
}

void sleep_ms(int ms) {
	std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

constexpr size_t kMaxKlv = 65000; // the PES packet's length field has 16 bits

} // namespace

Pipeline::~Pipeline() {
	stop();
}

std::string Pipeline::start(const StreamConfig &cfg, const std::vector<EncoderInfo> &working) {
	stop();
	_cfg = cfg;
	_target = resolve_output(cfg.url, cfg.format);
	if (_target.url.empty())
		return "no url";
	const AVOutputFormat *ofmt = av_guess_format(_target.format.c_str(), nullptr, nullptr);
	if (!ofmt)
		return "this FFmpeg build has no '" + _target.format + "' muxer";
	_global_header = (ofmt->flags & AVFMT_GLOBALHEADER) != 0;
	_klv = cfg.klv && _target.format == "mpegts";
	_klv_waiting.clear();
	EncoderConfig enc = cfg.encoder;
	enc.global_header = _global_header;
	// Opened on a thread of its own (COM apartment: see probe_encoders)
	std::string err;
	std::thread opener([&] { err = _encoder.open(enc, working); });
	opener.join();
	if (!err.empty())
		return err;
	_layout = _encoder.input_layout();
	_width = _encoder.width();
	_height = _encoder.height();
	_encoder_name = _encoder.name();
	_encoder_hardware = _encoder.hardware();
	_supports_sei = _encoder.supports_sei();
	_full_range = _encoder.full_range();

	_stopping = false;
	_encoder_done = false;
	_abort_io = false;
	_connected = false;
	_want_key = true;
	_paused = false;
	_new_bitrate = 0;
	_last_pts = -1;
	_start_us = now_us();
	{
		std::lock_guard<std::mutex> lock(_stats_mutex);
		_stats = StreamStats();
		_stats.bitrate_kbps_target = _encoder.bitrate_kbps();
		_sent_window.clear();
		_encoded_window.clear();
	}
	{
		std::lock_guard<std::mutex> lock(_sdp_mutex);
		_sdp.clear();
	}
	_running = true;
	_mux_thread = std::thread(&Pipeline::mux_loop, this);
	_enc_thread = std::thread(&Pipeline::encoder_loop, this);
	return "";
}

void Pipeline::stop() {
	if (!_enc_thread.joinable() && !_mux_thread.joinable())
		return;
	_stopping = true;
	if (!_connected.load())
		_abort_io = true; // e.g. a listener still waiting for its first client
	_ring.wake();
	if (_enc_thread.joinable())
		_enc_thread.join();
	_encoder_done = true;
	_queue_cv.notify_all();
	// The mux thread drains the queue and writes the trailer; a blocked network gets 3 s
	const int64_t deadline = now_us() + 3000000;
	while (_running.load() && now_us() < deadline)
		sleep_ms(5);
	_abort_io = true;
	_queue_cv.notify_all();
	if (_mux_thread.joinable())
		_mux_thread.join();
	_encoder.close();
	std::lock_guard<std::mutex> lock(_queue_mutex);
	clear_queue();
	_running = false;
}

void Pipeline::clear_queue() {
	for (Queued &q : _queue) {
		av_packet_free(&q.video);
		av_packet_free(&q.klv);
	}
	_queue.clear();
}

bool Pipeline::set_bitrate(int64_t kbps) {
	if (kbps <= 0)
		return false;
	if (_global_header && family_of(_encoder_name) != Family::NVENC)
		return false;
	_new_bitrate = kbps;
	return true;
}

void Pipeline::push_event(StreamEvent::Type type, const std::string &message) {
	std::lock_guard<std::mutex> lock(_event_mutex);
	if (_events.size() < 256)
		_events.push_back({type, message});
}

bool Pipeline::poll_event(StreamEvent &out) {
	std::lock_guard<std::mutex> lock(_event_mutex);
	if (_events.empty())
		return false;
	out = _events.front();
	_events.pop_front();
	return true;
}

std::string Pipeline::sdp() {
	std::lock_guard<std::mutex> lock(_sdp_mutex);
	return _sdp;
}

StreamStats Pipeline::stats() {
	std::lock_guard<std::mutex> lock(_stats_mutex);
	StreamStats s = _stats;
	const int64_t now = now_us();
	while (!_sent_window.empty() && now - _sent_window.front().first > 1000000)
		_sent_window.pop_front();
	while (!_encoded_window.empty() && now - _encoded_window.front() > 1000000)
		_encoded_window.pop_front();
	uint64_t bytes = 0;
	for (const auto &e : _sent_window)
		bytes += e.second;
	s.bitrate_kbps_actual = double(bytes) * 8.0 / 1000.0;
	s.fps_encoded = double(_encoded_window.size());
	s.dropped_frames += _ring.dropped();
	s.connected = _connected.load();
	s.uptime_s = double(now - _start_us) / 1e6;
	{
		std::lock_guard<std::mutex> q(_queue_mutex);
		s.queue_depth = _ring.queued() + int(_queue.size());
	}
	return s;
}

// The KLV packet of the frame with this pts (null: it has none).
AVPacket *Pipeline::take_klv(int64_t pts) {
	const auto it = _klv_waiting.find(pts);
	if (it == _klv_waiting.end())
		return nullptr;
	const std::string klv = std::move(it->second);
	_klv_waiting.erase(it);
	AVPacket *p = av_packet_alloc();
	if (!p || av_new_packet(p, int(klv.size())) < 0) {
		av_packet_free(&p);
		return nullptr;
	}
	std::memcpy(p->data, klv.data(), klv.size());
	p->pts = p->dts = pts;
	p->flags |= AV_PKT_FLAG_KEY;
	return p;
}

void Pipeline::enqueue(AVPacket *packet) {
	AVPacket *klv = take_klv(packet->pts);
	struct Guard { // what is not queued is freed
		AVPacket **p;
		~Guard() { av_packet_free(p); }
	} guard{&klv};
	const bool key = (packet->flags & AV_PKT_FLAG_KEY) != 0;
	std::lock_guard<std::mutex> lock(_queue_mutex);
	if (!_connected.load()) {
		_drop_until_key = true; // nobody to send to: the next connection starts at a keyframe
		return;
	}
	const size_t limit = size_t(std::max(4.0, _cfg.queue_seconds * std::max(1, _cfg.encoder.fps)));
	if (_queue.size() >= limit) {
		// The network does not keep up: drop what is queued and wait for a keyframe
		std::lock_guard<std::mutex> s(_stats_mutex);
		_stats.dropped_packets += _queue.size();
		_stats.dropped_frames += _queue.size();
		clear_queue();
		_drop_until_key = true;
		_want_key = true;
	}
	if (_drop_until_key) {
		if (!key) {
			_want_key = true;
			return;
		}
		_drop_until_key = false;
	}
	_queue.push_back({av_packet_clone(packet), klv});
	klv = nullptr;
	_queue_cv.notify_one();
}

void Pipeline::encoder_loop() {
	auto sink = [this](AVPacket *p) { enqueue(p); };
	while (!_stopping.load()) {
		const int slot = _ring.begin_read(std::chrono::milliseconds(50));
		if (slot < 0)
			continue;
		Frame &f = _ring.slot(slot);
		if (_paused.load() || !_connected.load()) {
			// Nobody listens: skip the encoder (the next connection starts with a keyframe)
			_ring.end_read(slot);
			_want_key = true;
			continue;
		}
		const int64_t kbps = _new_bitrate.exchange(0);
		if (kbps > 0 && _encoder.set_bitrate(kbps)) {
			std::lock_guard<std::mutex> lock(_stats_mutex);
			_stats.bitrate_kbps_target = kbps;
		}
		if (_want_key.exchange(false))
			_encoder.request_keyframe();
		int64_t pts = (f.capture_us - _start_us) * Encoder::kTimeBase / 1000000;
		if (pts <= _last_pts)
			pts = _last_pts + 1;
		_last_pts = pts;
		if (_klv && !f.klv.empty() && f.klv.size() <= kMaxKlv) {
			_klv_waiting[pts] = f.klv;
			if (_klv_waiting.size() > 256) // frames the encoder swallowed
				_klv_waiting.erase(_klv_waiting.begin());
		}
		const int64_t t0 = now_us();
		const std::string err = _encoder.encode(f, pts, sink);
		const int64_t t1 = now_us();
		_ring.end_read(slot);
		if (!err.empty()) {
			push_event(StreamEvent::Error, "encoder " + _encoder_name + ": " + err);
			break;
		}
		std::lock_guard<std::mutex> lock(_stats_mutex);
		_stats.frames_encoded++;
		const double ms = double(t1 - t0) / 1000.0;
		_stats.encode_ms_avg = _stats.frames_encoded == 1 ? ms : _stats.encode_ms_avg * 0.95 + ms * 0.05;
		_encoded_window.push_back(t1);
		if (_encoded_window.size() > 1000)
			_encoded_window.pop_front();
	}
	_encoder.flush(sink);
	_encoder_done = true;
	_queue_cv.notify_all();
}

void Pipeline::mux_loop() {
	int backoff_ms = 250;
	bool fatal = false;
	while (!fatal && !_abort_io.load() && !(_encoder_done.load() && !_connected.load())) {
		// ---- open the output (blocks until a client connects for listeners; interruptible)
		AVFormatContext *oc = nullptr;
		int err = avformat_alloc_output_context2(&oc, nullptr, _target.format.c_str(), _target.url.c_str());
		if (err < 0 || !oc) {
			push_event(StreamEvent::Error, "output " + _target.url + ": " + av_error(err));
			break;
		}
		oc->interrupt_callback.callback = interrupt_cb;
		oc->interrupt_callback.opaque = &_abort_io;
		oc->flags |= AVFMT_FLAG_FLUSH_PACKETS;
		oc->max_delay = 0;
		AVStream *st = avformat_new_stream(oc, nullptr);
		_encoder.fill_parameters(st->codecpar);
		st->time_base = AVRational{1, Encoder::kTimeBase};
		st->avg_frame_rate = AVRational{_cfg.encoder.fps, 1};
		AVStream *klv_st = nullptr;
		if (_klv) {
			klv_st = avformat_new_stream(oc, nullptr);
			klv_st->codecpar->codec_type = AVMEDIA_TYPE_DATA;
			klv_st->codecpar->codec_id = AV_CODEC_ID_SMPTE_KLV;
			// Every packet has its frame's time stamp either way. The synchronous kind would need the metadata descriptors
			// of MISB ST 1402 in the program map, which FFmpeg 8.1 does not write: GStreamer then does not see the stream
			// FFmpeg gives the packets stream id 0xFC. With ST 1402's 0xBD it would leave out their time stamps
			klv_st->codecpar->profile = AV_PROFILE_KLVA_ASYNC;
			klv_st->time_base = AVRational{1, Encoder::kTimeBase};
		}
		AVDictionary *opts = nullptr;
		if (_target.format == "rtsp" && !_cfg.output_options.count("rtsp_transport"))
			av_dict_set(&opts, "rtsp_transport", "tcp", 0);
		if (_target.format == "mpegts")
			av_dict_set(&opts, "muxdelay", "0", 0);
		for (const auto &kv : _cfg.output_options)
			av_dict_set(&opts, kv.first.c_str(), kv.second.c_str(), 0);
		if (!(oc->oformat->flags & AVFMT_NOFILE)) {
			AVDictionary *io_opts = nullptr;
			av_dict_copy(&io_opts, opts, 0);
			err = avio_open2(&oc->pb, _target.url.c_str(), AVIO_FLAG_WRITE, &oc->interrupt_callback, &io_opts);
			av_dict_free(&io_opts);
		}
		if (err >= 0)
			err = avformat_write_header(oc, &opts);
		av_dict_free(&opts);
		if (err < 0) {
			if (!(oc->oformat->flags & AVFMT_NOFILE))
				avio_closep(&oc->pb);
			avformat_free_context(oc);
			if (_abort_io.load())
				break;
			if (_target.file) {
				push_event(StreamEvent::Error, "cannot open " + _target.url + ": " + av_error(err));
				fatal = true;
				break;
			}
			push_event(StreamEvent::Warning, "cannot reach " + _target.url + " (" + av_error(err) + "), retrying");
			for (int waited = 0; waited < backoff_ms && !_abort_io.load() && !_encoder_done.load(); waited += 20)
				sleep_ms(20);
			backoff_ms = std::min(backoff_ms * 2, int(_cfg.reconnect_max_s * 1000));
			continue;
		}
		backoff_ms = 250;
		if (_target.format == "rtp") {
			char buf[4096] = {0};
			if (av_sdp_create(&oc, 1, buf, sizeof(buf)) == 0) {
				std::lock_guard<std::mutex> lock(_sdp_mutex);
				_sdp = buf;
				if (!_cfg.sdp_path.empty()) {
					if (FILE *f = std::fopen(_cfg.sdp_path.c_str(), "wb")) {
						std::fwrite(_sdp.data(), 1, _sdp.size(), f);
						std::fclose(f);
					}
				}
			}
		}
		{
			std::lock_guard<std::mutex> lock(_queue_mutex);
			_drop_until_key = true;
			_connected = true;
		}
		_want_key = true;
		push_event(StreamEvent::Connected, _target.url);

		// ---- send packets
		bool broken = false;
		while (true) {
			AVPacket *p = nullptr;
			AVPacket *k = nullptr;
			{
				std::unique_lock<std::mutex> lock(_queue_mutex);
				_queue_cv.wait_for(lock, std::chrono::milliseconds(50), [&] {
					return !_queue.empty() || _encoder_done.load() || _abort_io.load();
				});
				if (!_queue.empty()) {
					p = _queue.front().video;
					k = _queue.front().klv;
					_queue.pop_front();
				} else if (_encoder_done.load() || _abort_io.load()) {
					break;
				}
			}
			if (!p)
				continue;
			p->stream_index = 0;
			av_packet_rescale_ts(p, AVRational{1, Encoder::kTimeBase}, st->time_base);
			int size = p->size;
			if (k) {
				// The frame's KLV first, so that a receiver has it when the picture is complete
				size += k->size;
				k->stream_index = klv_st->index;
				av_packet_rescale_ts(k, AVRational{1, Encoder::kTimeBase}, klv_st->time_base);
				err = av_write_frame(oc, k);
				av_packet_free(&k);
			}
			// With two streams, the interleaving queue would hold each frame until the next one
			if (err >= 0)
				err = klv_st ? av_write_frame(oc, p) : av_interleaved_write_frame(oc, p);
			av_packet_free(&p);
			if (err < 0) {
				broken = true;
				break;
			}
			std::lock_guard<std::mutex> lock(_stats_mutex);
			_stats.bytes_sent += size;
			_sent_window.emplace_back(now_us(), uint64_t(size));
			if (_sent_window.size() > 4096)
				_sent_window.pop_front();
		}
		{
			std::lock_guard<std::mutex> lock(_queue_mutex);
			_connected = false;
			clear_queue();
		}
		if (!broken)
			av_write_trailer(oc);
		if (!(oc->oformat->flags & AVFMT_NOFILE))
			avio_closep(&oc->pb);
		avformat_free_context(oc);
		if (broken) {
			if (_target.file) {
				push_event(StreamEvent::Error, "write failed: " + _target.url + " (" + av_error(err) + ")");
				break;
			}
			push_event(StreamEvent::Disconnected, _target.url + " (" + av_error(err) + ")");
			std::lock_guard<std::mutex> lock(_stats_mutex);
			_stats.reconnects++;
			continue; // listeners wait for the next client, callers reconnect
		}
		if (_target.network)
			push_event(StreamEvent::Disconnected, _target.url);
		break;
	}
	_connected = false;
	_running = false;
	push_event(StreamEvent::Stopped, "");
}

} // namespace gs
