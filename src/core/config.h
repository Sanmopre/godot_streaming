#pragma once
// Plain stream configuration (no Godot types): what the encoder and the muxer need. The Godot StreamSettings
// resource is converted to this when a stream starts.

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace gs {

enum class Codec { Auto = 0, H264, HEVC, AV1, MJPEG };
enum class QualityMode { FastGood = 0, UltraLowLatency, HighQuality, LowBandwidth };
enum class RateControl { Auto = 0, CBR, VBR, CQP };
enum class EncoderPref { Auto = 0, HardwareOnly, SoftwareOnly };

// Encoder families: the preset tables are per family.
enum class Family { NVENC, QSV, AMF, VAAPI, MediaFoundation, VideoToolbox, OpenH264, X264, X265, SVTAV1, AOM, MJPEG, Other };

struct EncoderConfig {
	Codec codec = Codec::Auto;
	std::string encoder_name;     // "" = best working one for the codec
	EncoderPref pref = EncoderPref::Auto;
	QualityMode quality = QualityMode::FastGood;
	RateControl rate_control = RateControl::Auto;
	int width = 1280, height = 720; // even
	int fps = 30;
	int64_t bitrate_kbps = 0;     // 0 = auto
	int64_t max_bitrate_kbps = 0; // 0 = auto (1.5x)
	int qp = 23;                  // CQP
	double gop_seconds = 2.0;
	int b_frames = 0;
	bool full_range = false;
	bool intra_refresh = false;   // forced on by UltraLowLatency where the encoder has it
	int slices = 0;               // 0 = encoder default
	std::string profile;          // "" = encoder default (H.264: high)
	std::map<std::string, std::string> extra_options; // raw AVOptions on the encoder
	bool global_header = false;   // set from the container
	std::vector<std::string> skip_encoders; // e.g. NVENC over its session limit
};

struct EncoderInfo {
	std::string name;   // h264_nvenc
	Codec codec;
	std::string codec_name; // h264
	bool hardware;
	Family family;
};

// Candidate encoders of a codec, best first (only the ones compiled into the FFmpeg in use are listed later).
std::vector<EncoderInfo> encoder_candidates(Codec codec);
Family family_of(const std::string &encoder_name);
bool is_hardware(Family family);
const char *codec_label(Codec codec); // "h264"
Codec codec_from_label(const std::string &label);

// W * H * fps * 0.07 bits for H.264 at FastGood, scaled by codec efficiency and mode.
int64_t auto_bitrate_kbps(int width, int height, int fps, Codec codec, QualityMode mode);

// Encoder settings of a preset bundle for one family: private AVOptions (missing ones are skipped when the
// encoder does not have them) and the generic rate-control values.
struct PresetValues {
	std::map<std::string, std::string> options;
	int64_t bitrate = 0, max_rate = 0, buffer_size = 0; // bits
	int b_frames = 0;
	int gop = 0;
	int slices = 0;
	bool constant_qp = false;
	bool max_rate_allowed = true; // SVT-AV1 takes a max rate only with CRF
};
PresetValues build_preset(const EncoderConfig &cfg, Family family, Codec codec);

// Output: the container (FFmpeg muxer name) and the URL handed to libavformat, from the URL scheme or file
// extension. whip+http(s)://... -> the whip muxer on http(s)://...
struct OutputTarget {
	std::string url;
	std::string format; // muxer
	bool network = false;
	bool listener = false; // waits for a client (srt ...mode=listener, tcp ...?listen)
	bool file = false;
};
OutputTarget resolve_output(const std::string &url, const std::string &format_override = "");

} // namespace gs
