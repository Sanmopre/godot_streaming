#pragma once
// One stream after capture: FrameRing -> encoder thread -> bounded packet queue -> mux thread (network / file).
// Never blocks its producer. Events (connected, errors...) are queued for the owner to poll on its own thread.

#include "config.h"
#include "encoder.h"
#include "frame_ring.h"

#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct AVPacket;

namespace gs {

struct StreamConfig {
	EncoderConfig encoder;
	std::string url;
	std::string format;                        // "" = from the URL
	std::map<std::string, std::string> output_options; // protocol / muxer AVOptions (e.g. rtsp_transport)
	std::string sdp_path;                      // rtp: where to write the SDP ("" = none, see Pipeline::sdp)
	double reconnect_max_s = 8.0;              // backoff cap for outputs that call out
	bool klv = false;                          // MPEG-TS: a KLV data stream next to the video, from Frame::klv
	double queue_seconds = 1.0;                // packet queue bound (beyond it: drop until the next keyframe)
};

struct StreamStats {
	double fps_encoded = 0;
	uint64_t frames_encoded = 0;
	uint64_t dropped_frames = 0;   // frames dropped before encoding (ring full) or after (queue overflow)
	uint64_t dropped_packets = 0;
	double encode_ms_avg = 0;
	double bitrate_kbps_actual = 0;
	int queue_depth = 0;           // frames waiting + packets waiting
	bool connected = false;
	uint64_t reconnects = 0;
	uint64_t bytes_sent = 0;
	double uptime_s = 0;
	int64_t bitrate_kbps_target = 0;
};

struct StreamEvent {
	enum Type { Connected, Disconnected, Error, Warning, Stopped };
	Type type;
	std::string message;
};

class Pipeline {
public:
	Pipeline() = default;
	~Pipeline();
	Pipeline(const Pipeline &) = delete;
	Pipeline &operator=(const Pipeline &) = delete;

	// Opens the encoder (on the calling thread: errors come back here) and starts the threads. "" or an error.
	std::string start(const StreamConfig &cfg, const std::vector<EncoderInfo> &working = {});
	// Flushes the encoder, finishes the output (trailer) and joins the threads. Waits at most ~3 s for the network.
	void stop();
	bool running() const { return _running.load(); }

	FrameRing &ring() { return _ring; }
	PixelLayout input_layout() const { return _layout; }
	int width() const { return _width; }
	int height() const { return _height; }
	const std::string &encoder_name() const { return _encoder_name; }
	bool encoder_hardware() const { return _encoder_hardware; }
	bool supports_metadata() const { return _supports_sei; }
	bool klv() const { return _klv; } // the output has a KLV stream
	bool full_range() const { return _full_range; }
	const OutputTarget &target() const { return _target; }

	void request_keyframe() { _want_key.store(true); }
	bool set_bitrate(int64_t kbps);
	void set_paused(bool paused) { _paused.store(paused); }

	StreamStats stats();
	bool poll_event(StreamEvent &out);
	std::string sdp();

private:
	void encoder_loop();
	void mux_loop();
	void push_event(StreamEvent::Type type, const std::string &message);
	void enqueue(AVPacket *packet);
	AVPacket *take_klv(int64_t pts);

	StreamConfig _cfg;
	OutputTarget _target;
	Encoder _encoder;
	FrameRing _ring;
	PixelLayout _layout = PixelLayout::NV12;
	int _width = 0, _height = 0;
	std::string _encoder_name;
	bool _encoder_hardware = false;
	bool _supports_sei = false;
	bool _full_range = false;
	bool _global_header = false;
	bool _klv = false;

	std::thread _enc_thread, _mux_thread;
	std::atomic<bool> _running{false};
	std::atomic<bool> _stopping{false};    // no new frames
	std::atomic<bool> _encoder_done{false}; // all packets queued
	std::atomic<bool> _abort_io{false};    // interrupt blocking network calls
	std::atomic<bool> _connected{false};
	std::atomic<bool> _want_key{false};
	std::atomic<bool> _paused{false};
	std::atomic<int64_t> _new_bitrate{0};

	// Packets: encoder thread -> mux thread
	std::mutex _queue_mutex;
	std::condition_variable _queue_cv;
	struct Queued {
		AVPacket *video;
		AVPacket *klv; // of the same frame, or null
	};
	void clear_queue(); // under _queue_mutex
	std::deque<Queued> _queue;
	bool _drop_until_key = true; // under _queue_mutex: a new connection starts at a keyframe

	std::mutex _stats_mutex;
	StreamStats _stats;
	int64_t _start_us = 0;
	int64_t _last_pts = -1;
	std::deque<std::pair<int64_t, uint64_t>> _sent_window; // (time us, bytes) of the last second
	std::deque<int64_t> _encoded_window;
	std::map<int64_t, std::string> _klv_waiting; // by pts, for the frames inside the encoder (encoder thread)

	std::mutex _event_mutex;
	std::deque<StreamEvent> _events;
	std::mutex _sdp_mutex;
	std::string _sdp;
};

int64_t now_us();

} // namespace gs
