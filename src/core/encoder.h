#pragma once
// One libavcodec video encoder: picks the best working encoder for the codec (hardware first), applies the
// preset bundle, converts frames when the layout differs from the encoder's, and runs the runtime controls
// (keyframe, bitrate). Used by one thread at a time.

#include "config.h"
#include "frame_ring.h"

#include <functional>
#include <string>
#include <vector>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct AVBufferRef;
struct SwsContext;
struct AVCodecParameters;

namespace gs {

// Identifies our SEI "user data unregistered" messages (16-byte UUID: "godot_streaming1").
extern const uint8_t kSeiUuid[16];

// The encoders that open and encode a test frame on this machine (cached by the caller). Slow (each hardware
// encoder is opened): call once.
std::vector<EncoderInfo> probe_encoders();

class Encoder {
public:
	using PacketSink = std::function<void(AVPacket *packet)>;

	Encoder() = default;
	~Encoder();
	Encoder(const Encoder &) = delete;
	Encoder &operator=(const Encoder &) = delete;

	// Opens the encoder (the first working candidate unless cfg.encoder_name names one). "" or an error.
	// `working`: the probe's result, to try only encoders known to work ({} = try all candidates).
	std::string open(const EncoderConfig &cfg, const std::vector<EncoderInfo> &working = {});
	void close();
	bool is_open() const { return _ctx != nullptr; }

	// The layout to hand it (NV12 or I420); other layouts are converted.
	PixelLayout input_layout() const { return _layout; }
	const std::string &name() const { return _name; }
	Family family() const { return _family; }
	Codec codec() const { return _codec; }
	bool hardware() const { return is_hardware(_family); }
	int width() const { return _cfg.width; }
	int height() const { return _cfg.height; }
	int64_t bitrate_kbps() const { return _bitrate / 1000; }
	bool supports_sei() const;
	// Full-range (0-255) YUV wanted (MJPEG, or full_range set); limited (16-235) otherwise.
	bool full_range() const;
	// Codec parameters for a muxer stream, and the packets' time base (1/90000).
	void fill_parameters(AVCodecParameters *par) const;
	static constexpr int kTimeBase = 90000;

	// Encodes a frame (pts in kTimeBase units, strictly increasing); packets go to `sink`. "" or an error.
	std::string encode(const Frame &frame, int64_t pts, const PacketSink &sink);
	// Drains the encoder (end of stream).
	void flush(const PacketSink &sink);
	// Next frame is a keyframe (IDR).
	void request_keyframe() { _force_key = true; }
	// New target bitrate: reconfigured in place (NVENC) or by re-opening at the next frame (then an IDR).
	// False if the output cannot take a new encoder (containers with global headers).
	bool set_bitrate(int64_t kbps);

private:
	std::string open_one(const EncoderInfo &info);
	std::string fill_frame(const Frame &frame);
	std::string apply_bitrate_change(const PacketSink &sink);
	std::string send(AVFrame *frame, const PacketSink &sink);

	EncoderConfig _cfg;
	AVCodecContext *_ctx = nullptr;
	AVFrame *_frame = nullptr;     // system-memory input
	AVFrame *_hw_frame = nullptr;  // VAAPI surface
	AVBufferRef *_hw_device = nullptr;
	AVBufferRef *_hw_frames = nullptr;
	AVPacket *_packet = nullptr;
	SwsContext *_sws = nullptr;
	int _sws_w = 0, _sws_h = 0, _sws_fmt = -1;
	PixelLayout _layout = PixelLayout::NV12;
	std::string _name;
	Family _family = Family::Other;
	Codec _codec = Codec::H264;
	EncoderInfo _info{};
	int64_t _bitrate = 0;
	int64_t _pending_bitrate = 0;
	bool _force_key = true;
};

} // namespace gs
