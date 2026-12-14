#include "encoder.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

namespace gs {

const uint8_t kSeiUuid[16] = {'g', 'o', 'd', 'o', 't', '_', 's', 't', 'r', 'e', 'a', 'm', 'i', 'n', 'g', '1'};

namespace {

std::string av_error(int err) {
	char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
	av_strerror(err, buf, sizeof(buf));
	return buf;
}

// Pointers and line sizes of the planes of a frame in a FrameRing slot.
AVPixelFormat frame_planes(const Frame &f, const uint8_t *data[4], int linesize[4]) {
	const uint8_t *base = f.data.data();
	data[0] = data[1] = data[2] = data[3] = nullptr;
	linesize[0] = linesize[1] = linesize[2] = linesize[3] = 0;
	switch (f.layout) {
		case PixelLayout::NV12:
			data[0] = base;
			linesize[0] = f.stride;
			data[1] = base + size_t(f.stride) * f.height;
			linesize[1] = f.stride;
			return AV_PIX_FMT_NV12;
		case PixelLayout::I420:
			data[0] = base;
			linesize[0] = f.stride;
			data[1] = base + size_t(f.stride) * f.height;
			linesize[1] = f.stride / 2;
			data[2] = data[1] + size_t(f.stride / 2) * (f.height / 2);
			linesize[2] = f.stride / 2;
			return AV_PIX_FMT_YUV420P;
		case PixelLayout::RGBA:
			data[0] = base;
			linesize[0] = f.stride;
			return AV_PIX_FMT_RGBA;
	}
	return AV_PIX_FMT_NONE;
}

bool has_option(void *obj, const char *name) {
	return av_opt_find(obj, name, nullptr, 0, AV_OPT_SEARCH_CHILDREN) != nullptr;
}

// Encoders that do not take system-memory frames, and their device.
AVHWDeviceType hw_upload_type(Family family) {
	return family == Family::VAAPI ? AV_HWDEVICE_TYPE_VAAPI : AV_HWDEVICE_TYPE_NONE;
}

// FFmpeg's own log goes nowhere while probing (every missing GPU would print errors).
struct QuietLog {
	int level;
	QuietLog() : level(av_log_get_level()) { av_log_set_level(AV_LOG_QUIET); }
	~QuietLog() { av_log_set_level(level); }
};

} // namespace

Encoder::~Encoder() {
	close();
}

void Encoder::close() {
	avcodec_free_context(&_ctx);
	av_frame_free(&_frame);
	av_frame_free(&_hw_frame);
	av_packet_free(&_packet);
	av_buffer_unref(&_hw_frames);
	av_buffer_unref(&_hw_device);
	sws_freeContext(_sws);
	_sws = nullptr;
	_sws_fmt = -1;
}

std::string Encoder::open(const EncoderConfig &cfg_in, const std::vector<EncoderInfo> &working) {
	close();
	_cfg = cfg_in;
	_cfg.width = std::max(2, _cfg.width & ~1);
	_cfg.height = std::max(2, _cfg.height & ~1);
	_cfg.fps = std::max(1, _cfg.fps);

	std::vector<Codec> codecs;
	if (_cfg.codec == Codec::Auto)
		codecs = {Codec::H264, Codec::HEVC, Codec::AV1, Codec::MJPEG}; // the first codec with a working encoder
	else
		codecs = {_cfg.codec};

	std::string errors;
	for (Codec codec : codecs) {
		for (const EncoderInfo &info : encoder_candidates(codec)) {
			if (!_cfg.encoder_name.empty() && info.name != _cfg.encoder_name)
				continue;
			if (_cfg.encoder_name.empty()) {
				if (_cfg.pref == EncoderPref::HardwareOnly && !info.hardware)
					continue;
				if (_cfg.pref == EncoderPref::SoftwareOnly && info.hardware)
					continue;
				if (!working.empty() && std::none_of(working.begin(), working.end(), [&](const EncoderInfo &w) { return w.name == info.name; }))
					continue;
			}
			if (std::find(_cfg.skip_encoders.begin(), _cfg.skip_encoders.end(), info.name) != _cfg.skip_encoders.end())
				continue;
			const std::string err = open_one(info);
			if (err.empty())
				return "";
			errors += (errors.empty() ? "" : "; ") + info.name + ": " + err;
			close();
		}
	}
	if (!_cfg.encoder_name.empty() && errors.empty())
		return "unknown encoder '" + _cfg.encoder_name + "' (not a " + codec_label(_cfg.codec) + " encoder of this FFmpeg build)";
	return errors.empty() ? std::string("no working encoder for ") + codec_label(_cfg.codec) : errors;
}

std::string Encoder::open_one(const EncoderInfo &info) {
	const AVCodec *codec = avcodec_find_encoder_by_name(info.name.c_str());
	if (!codec)
		return "not in this FFmpeg build";
	_ctx = avcodec_alloc_context3(codec);
	if (!_ctx)
		return "out of memory";
	_info = info;
	_name = info.name;
	_family = info.family;
	_codec = info.codec;

	// Input pixel format: NV12 when the encoder takes it, else planar 4:2:0
	const void *formats = nullptr;
	int count = 0;
	avcodec_get_supported_config(_ctx, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, &formats, &count);
	const AVPixelFormat *fmts = static_cast<const AVPixelFormat *>(formats);
	auto supports = [&](AVPixelFormat f) {
		if (!fmts)
			return f == AV_PIX_FMT_YUV420P;
		for (int i = 0; fmts[i] != AV_PIX_FMT_NONE; i++)
			if (fmts[i] == f)
				return true;
		return false;
	};
	AVPixelFormat pix = AV_PIX_FMT_NONE;
	const AVHWDeviceType hw_type = hw_upload_type(_family);
	const bool jpeg = _codec == Codec::MJPEG;
	if (hw_type != AV_HWDEVICE_TYPE_NONE) {
		pix = AV_PIX_FMT_NV12; // uploaded to the device
	} else if (jpeg && supports(AV_PIX_FMT_YUVJ420P)) {
		pix = AV_PIX_FMT_YUVJ420P;
	} else if (supports(AV_PIX_FMT_NV12)) {
		pix = AV_PIX_FMT_NV12;
	} else if (supports(AV_PIX_FMT_YUV420P)) {
		pix = AV_PIX_FMT_YUV420P;
	} else {
		return "takes neither NV12 nor YUV 4:2:0";
	}
	_layout = pix == AV_PIX_FMT_NV12 ? PixelLayout::NV12 : PixelLayout::I420;

	const PresetValues preset = build_preset(_cfg, _family, _codec);
	_bitrate = preset.bitrate;
	_ctx->width = _cfg.width;
	_ctx->height = _cfg.height;
	_ctx->time_base = AVRational{1, kTimeBase};
	_ctx->framerate = AVRational{_cfg.fps, 1};
	_ctx->pix_fmt = pix;
	_ctx->gop_size = preset.gop;
	_ctx->max_b_frames = preset.b_frames;
	_ctx->bit_rate = preset.bitrate;
	if (!preset.constant_qp && preset.max_rate_allowed) {
		_ctx->rc_max_rate = preset.max_rate;
		_ctx->rc_buffer_size = int(std::min<int64_t>(preset.buffer_size, INT32_MAX));
	}
	if (preset.slices > 0)
		_ctx->slices = preset.slices;
	if (preset.constant_qp) {
		_ctx->global_quality = FF_QP2LAMBDA * _cfg.qp;
		_ctx->flags |= AV_CODEC_FLAG_QSCALE;
	}
	const bool full = _cfg.full_range || jpeg;
	_ctx->color_range = full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
	_ctx->colorspace = jpeg ? AVCOL_SPC_BT470BG : AVCOL_SPC_BT709;
	_ctx->color_primaries = AVCOL_PRI_BT709;
	_ctx->color_trc = AVCOL_TRC_BT709;
	if (jpeg)
		_ctx->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
	if (_cfg.global_header)
		_ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
	_ctx->thread_count = 0; // software encoders: one thread per core; they keep zero-latency with slice threads

	if (hw_type != AV_HWDEVICE_TYPE_NONE) {
		int err = av_hwdevice_ctx_create(&_hw_device, hw_type, nullptr, nullptr, 0);
		if (err < 0)
			return "no device (" + av_error(err) + ")";
		_hw_frames = av_hwframe_ctx_alloc(_hw_device);
		auto *fc = reinterpret_cast<AVHWFramesContext *>(_hw_frames->data);
		fc->format = AV_PIX_FMT_VAAPI;
		fc->sw_format = AV_PIX_FMT_NV12;
		fc->width = _cfg.width;
		fc->height = _cfg.height;
		fc->initial_pool_size = 8;
		if ((err = av_hwframe_ctx_init(_hw_frames)) < 0)
			return "no frame pool (" + av_error(err) + ")";
		_ctx->pix_fmt = AV_PIX_FMT_VAAPI;
		_ctx->hw_frames_ctx = av_buffer_ref(_hw_frames);
	}

	// The user's options must exist (on the encoder or the codec context)
	for (const auto &kv : _cfg.extra_options)
		if (!has_option(_ctx->priv_data, kv.first.c_str()) && !has_option(_ctx, kv.first.c_str()))
			return "unknown option '" + kv.first + "'";
	// Preset and user options: generated ones the encoder lacks are skipped
	AVDictionary *opts = nullptr;
	for (const auto &kv : preset.options) {
		const bool user = _cfg.extra_options.count(kv.first) > 0;
		if (!user && !has_option(_ctx->priv_data, kv.first.c_str()) && !has_option(_ctx, kv.first.c_str()))
			continue;
		av_dict_set(&opts, kv.first.c_str(), kv.second.c_str(), 0);
	}
	int err = avcodec_open2(_ctx, codec, &opts);
	std::vector<std::string> unused;
	const AVDictionaryEntry *e = nullptr;
	while ((e = av_dict_iterate(opts, e)))
		unused.push_back(e->key);
	av_dict_free(&opts);
	if (err < 0)
		return "cannot open (" + av_error(err) + ")";
	for (const auto &key : unused)
		if (_cfg.extra_options.count(key))
			return "unknown option '" + key + "'";

	_frame = av_frame_alloc();
	_packet = av_packet_alloc();
	_frame->format = pix;
	_frame->width = _cfg.width;
	_frame->height = _cfg.height;
	_frame->color_range = _ctx->color_range;
	_frame->colorspace = _ctx->colorspace;
	if ((err = av_frame_get_buffer(_frame, 32)) < 0)
		return "no frame buffer (" + av_error(err) + ")";
	if (_hw_frames)
		_hw_frame = av_frame_alloc();
	_force_key = true;
	return "";
}

bool Encoder::supports_sei() const {
	return _family == Family::X264 || _family == Family::X265 || _family == Family::NVENC;
}

bool Encoder::full_range() const {
	return _ctx && _ctx->color_range == AVCOL_RANGE_JPEG;
}

void Encoder::fill_parameters(AVCodecParameters *par) const {
	avcodec_parameters_from_context(par, _ctx);
}

std::string Encoder::fill_frame(const Frame &f) {
	int err = av_frame_make_writable(_frame);
	if (err < 0)
		return "frame not writable (" + av_error(err) + ")";
	const uint8_t *src[4];
	int src_lines[4];
	const AVPixelFormat src_fmt = frame_planes(f, src, src_lines);
	const AVPixelFormat dst_fmt = AVPixelFormat(_frame->format);
	const bool same_layout = (src_fmt == AV_PIX_FMT_NV12 && dst_fmt == AV_PIX_FMT_NV12) ||
			(src_fmt == AV_PIX_FMT_YUV420P && (dst_fmt == AV_PIX_FMT_YUV420P || dst_fmt == AV_PIX_FMT_YUVJ420P));
	if (same_layout && f.width == _cfg.width && f.height == _cfg.height) {
		av_image_copy_plane(_frame->data[0], _frame->linesize[0], src[0], src_lines[0], _cfg.width, _cfg.height);
		if (src_fmt == AV_PIX_FMT_NV12) {
			av_image_copy_plane(_frame->data[1], _frame->linesize[1], src[1], src_lines[1], _cfg.width, _cfg.height / 2);
		} else {
			av_image_copy_plane(_frame->data[1], _frame->linesize[1], src[1], src_lines[1], _cfg.width / 2, _cfg.height / 2);
			av_image_copy_plane(_frame->data[2], _frame->linesize[2], src[2], src_lines[2], _cfg.width / 2, _cfg.height / 2);
		}
		return "";
	}
	// Different layout or size (CPU fallback): swscale
	if (!_sws || _sws_w != f.width || _sws_h != f.height || _sws_fmt != src_fmt) {
		sws_freeContext(_sws);
		_sws = sws_getContext(f.width, f.height, src_fmt, _cfg.width, _cfg.height, dst_fmt, SWS_BILINEAR, nullptr, nullptr, nullptr);
		if (!_sws)
			return "no colour converter";
		// RGBA input is sRGB-encoded full range; output BT.709 (limited unless full_range)
		const int *coeffs = sws_getCoefficients(_codec == Codec::MJPEG ? SWS_CS_ITU601 : SWS_CS_ITU709);
		const bool full_out = _ctx->color_range == AVCOL_RANGE_JPEG;
		sws_setColorspaceDetails(_sws, coeffs, 1, coeffs, full_out ? 1 : 0, 0, 1 << 16, 1 << 16);
		_sws_w = f.width;
		_sws_h = f.height;
		_sws_fmt = src_fmt;
	}
	sws_scale(_sws, src, src_lines, 0, f.height, _frame->data, _frame->linesize);
	return "";
}

std::string Encoder::encode(const Frame &f, int64_t pts, const PacketSink &sink) {
	if (!_ctx)
		return "encoder not open";
	if (_pending_bitrate > 0) {
		const std::string err = apply_bitrate_change(sink);
		if (!err.empty())
			return err;
	}
	std::string err = fill_frame(f);
	if (!err.empty())
		return err;
	_frame->pts = pts;
	const bool key = _force_key || f.keyframe;
	_frame->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
	if (key)
		_frame->flags |= AV_FRAME_FLAG_KEY;
	else
		_frame->flags &= ~AV_FRAME_FLAG_KEY;
	_force_key = false;
	av_frame_remove_side_data(_frame, AV_FRAME_DATA_SEI_UNREGISTERED);
	if (!f.metadata.empty()) {
		AVFrameSideData *sd = av_frame_new_side_data(_frame, AV_FRAME_DATA_SEI_UNREGISTERED, 16 + f.metadata.size());
		if (sd) {
			std::memcpy(sd->data, kSeiUuid, 16);
			std::memcpy(sd->data + 16, f.metadata.data(), f.metadata.size());
		}
	}
	AVFrame *in = _frame;
	if (_hw_frames) {
		av_frame_unref(_hw_frame);
		int e = av_hwframe_get_buffer(_hw_frames, _hw_frame, 0);
		if (e < 0)
			return "no device surface (" + av_error(e) + ")";
		if ((e = av_hwframe_transfer_data(_hw_frame, _frame, 0)) < 0)
			return "upload failed (" + av_error(e) + ")";
		av_frame_copy_props(_hw_frame, _frame);
		in = _hw_frame;
	}
	return send(in, sink);
}

std::string Encoder::send(AVFrame *frame, const PacketSink &sink) {
	int err = avcodec_send_frame(_ctx, frame);
	if (err < 0 && err != AVERROR_EOF)
		return "encode failed (" + av_error(err) + ")";
	while (true) {
		err = avcodec_receive_packet(_ctx, _packet);
		if (err == AVERROR(EAGAIN) || err == AVERROR_EOF)
			return "";
		if (err < 0)
			return "encode failed (" + av_error(err) + ")";
		sink(_packet);
		av_packet_unref(_packet);
	}
}

void Encoder::flush(const PacketSink &sink) {
	if (_ctx)
		send(nullptr, sink);
}

bool Encoder::set_bitrate(int64_t kbps) {
	if (!_ctx || kbps <= 0)
		return false;
	if (_family != Family::NVENC && _cfg.global_header)
		return false;
	_pending_bitrate = kbps;
	return true;
}

std::string Encoder::apply_bitrate_change(const PacketSink &sink) {
	const int64_t kbps = _pending_bitrate;
	_pending_bitrate = 0;
	_cfg.bitrate_kbps = kbps;
	if (_cfg.max_bitrate_kbps > 0 && _cfg.max_bitrate_kbps < kbps)
		_cfg.max_bitrate_kbps = 0;
	const PresetValues preset = build_preset(_cfg, _family, _codec);
	if (_family == Family::NVENC) {
		// NVENC reconfigures the rate control at the next frame (no new session, no IDR)
		_ctx->bit_rate = preset.bitrate;
		if (preset.max_rate_allowed)
			_ctx->rc_max_rate = preset.max_rate;
		_ctx->rc_buffer_size = int(std::min<int64_t>(preset.buffer_size, INT32_MAX));
		_bitrate = preset.bitrate;
		return "";
	}
	// Others: drain, re-open the same encoder, start with an IDR
	flush(sink);
	EncoderConfig cfg = _cfg;
	cfg.encoder_name = _name;
	const PixelLayout layout = _layout;
	std::string err = open(cfg);
	if (err.empty() && _layout != layout)
		err = "the encoder changed its input layout";
	return err;
}

static std::vector<EncoderInfo> probe_encoders_here();

// On a thread of its own: Media Foundation needs a multithreaded COM apartment, and the caller's thread (e.g.
// Godot's main thread) may be single-threaded.
std::vector<EncoderInfo> probe_encoders() {
	std::vector<EncoderInfo> out;
	std::thread t([&] { out = probe_encoders_here(); });
	t.join();
	return out;
}

static std::vector<EncoderInfo> probe_encoders_here() {
	QuietLog quiet;
	// SVT-AV1 logs to stdout on its own: errors only, unless the user set SVT_LOG
	if (!std::getenv("SVT_LOG")) {
#ifdef _WIN32
		_putenv_s("SVT_LOG", "1");
#else
		setenv("SVT_LOG", "1", 0);
#endif
	}
	std::vector<EncoderInfo> out;
	for (Codec codec : {Codec::H264, Codec::HEVC, Codec::AV1, Codec::MJPEG}) {
		for (const EncoderInfo &info : encoder_candidates(codec)) {
			if (!avcodec_find_encoder_by_name(info.name.c_str()))
				continue;
			EncoderConfig cfg;
			cfg.codec = codec;
			cfg.encoder_name = info.name;
			cfg.width = 256;
			cfg.height = 256;
			cfg.fps = 30;
			Encoder enc;
			if (!enc.open(cfg).empty())
				continue;
			Frame f;
			f.layout = enc.input_layout();
			f.width = 256;
			f.height = 256;
			f.stride = 256;
			f.data.assign(256 * 256 * 3 / 2, 128);
			std::fill(f.data.begin(), f.data.begin() + 256 * 256, uint8_t(16));
			int packets = 0;
			auto sink = [&](AVPacket *) { packets++; };
			bool ok = enc.encode(f, 0, sink).empty();
			// Some encoders (async hardware MFTs) want a few frames before the first packet
			for (int i = 1; ok && packets == 0 && i < 4; i++)
				ok = enc.encode(f, int64_t(i) * Encoder::kTimeBase / 30, sink).empty();
			if (ok)
				enc.flush(sink);
			if (ok && packets > 0)
				out.push_back(info);
		}
	}
	return out;
}

} // namespace gs
