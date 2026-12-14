#include "config.h"

#include <algorithm>
#include <cctype>

#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace gs {

namespace {

bool starts_with(const std::string &s, const std::string &prefix) {
	return s.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), s.begin(), [](char a, char b) {
		return std::tolower((unsigned char)a) == std::tolower((unsigned char)b);
	});
}

std::string lower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
	return s;
}

std::string extension_of(const std::string &path) {
	std::string p = path;
	const size_t q = p.find('?');
	if (q != std::string::npos)
		p = p.substr(0, q);
	const size_t slash = p.find_last_of("/\\");
	const size_t dot = p.find_last_of('.');
	if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
		return "";
	return lower(p.substr(dot + 1));
}

} // namespace

const char *codec_label(Codec codec) {
	switch (codec) {
		case Codec::H264: return "h264";
		case Codec::HEVC: return "hevc";
		case Codec::AV1: return "av1";
		case Codec::MJPEG: return "mjpeg";
		default: return "auto";
	}
}

Codec codec_from_label(const std::string &label) {
	const std::string l = lower(label);
	if (l == "h264" || l == "avc")
		return Codec::H264;
	if (l == "hevc" || l == "h265")
		return Codec::HEVC;
	if (l == "av1")
		return Codec::AV1;
	if (l == "mjpeg")
		return Codec::MJPEG;
	return Codec::Auto;
}

Family family_of(const std::string &n) {
	auto has = [&](const char *suffix) {
		const std::string s(suffix);
		return n.size() >= s.size() && n.compare(n.size() - s.size(), s.size(), s) == 0;
	};
	if (has("_nvenc")) return Family::NVENC;
	if (has("_qsv")) return Family::QSV;
	if (has("_amf")) return Family::AMF;
	if (has("_vaapi")) return Family::VAAPI;
	if (has("_mf")) return Family::MediaFoundation;
	if (has("_videotoolbox")) return Family::VideoToolbox;
	if (n == "libopenh264") return Family::OpenH264;
	if (n == "libx264") return Family::X264;
	if (n == "libx265") return Family::X265;
	if (n == "libsvtav1") return Family::SVTAV1;
	if (n == "libaom-av1") return Family::AOM;
	if (n == "mjpeg") return Family::MJPEG;
	return Family::Other;
}

bool is_hardware(Family f) {
	switch (f) {
		case Family::NVENC:
		case Family::QSV:
		case Family::AMF:
		case Family::VAAPI:
		case Family::MediaFoundation: // h264_mf: the GPU's MFT when there is one (hw_encoding), else software
		case Family::VideoToolbox:
			return true;
		default:
			return false;
	}
}

namespace {

// FFmpeg builds such as BtbN's load libva through implib-gen stubs, which abort the process (an assertion) instead of
// failing when the library is missing. VAAPI and, on Linux, QSV (it opens a VAAPI device) are therefore only tried
// when libva and libva-drm can be loaded.
bool family_runtime_present(Family f) {
#ifdef _WIN32
	(void)f;
	return true;
#else
	if (f != Family::VAAPI && f != Family::QSV)
		return true;
	static const bool libva = [] {
		for (const char *name : {"libva.so.2", "libva-drm.so.2"}) {
			void *h = dlopen(name, RTLD_NOW | RTLD_LOCAL);
			if (!h)
				return false;
			dlclose(h);
		}
		return true;
	}();
	return libva;
#endif
}

} // namespace

std::vector<EncoderInfo> encoder_candidates(Codec codec) {
	std::vector<std::string> names;
	switch (codec) {
		case Codec::H264:
			names = {"h264_nvenc", "h264_qsv", "h264_amf", "h264_vaapi", "h264_videotoolbox", "h264_mf", "libopenh264", "libx264"};
			break;
		case Codec::HEVC:
			names = {"hevc_nvenc", "hevc_qsv", "hevc_amf", "hevc_vaapi", "hevc_videotoolbox", "hevc_mf", "libx265"};
			break;
		case Codec::AV1:
			names = {"av1_nvenc", "av1_qsv", "av1_amf", "av1_vaapi", "libsvtav1", "libaom-av1"};
			break;
		case Codec::MJPEG:
			names = {"mjpeg"};
			break;
		default:
			break;
	}
	std::vector<EncoderInfo> out;
	for (const auto &n : names) {
		const Family f = family_of(n);
		if (!family_runtime_present(f))
			continue;
		out.push_back({n, codec, codec_label(codec), is_hardware(f), f});
	}
	return out;
}

int64_t auto_bitrate_kbps(int width, int height, int fps, Codec codec, QualityMode mode) {
	double bits = double(width) * double(height) * double(std::max(fps, 1)) * 0.07;
	switch (codec) {
		case Codec::HEVC: bits *= 0.7; break;
		case Codec::AV1: bits *= 0.6; break;
		case Codec::MJPEG: bits *= 5.0; break;
		default: break;
	}
	switch (mode) {
		case QualityMode::HighQuality: bits *= 1.6; break;
		case QualityMode::LowBandwidth: bits *= 0.45; break;
		default: break;
	}
	return std::max<int64_t>(int64_t(bits / 1000.0), 200);
}

PresetValues build_preset(const EncoderConfig &cfg, Family family, Codec codec) {
	PresetValues v;
	const int fps = std::max(cfg.fps, 1);
	const int64_t kbps = cfg.bitrate_kbps > 0 ? cfg.bitrate_kbps : auto_bitrate_kbps(cfg.width, cfg.height, fps, codec, cfg.quality);
	const int64_t max_kbps = cfg.max_bitrate_kbps > 0 ? std::max(cfg.max_bitrate_kbps, kbps) : kbps * 3 / 2;
	v.bitrate = kbps * 1000;
	v.max_rate = max_kbps * 1000;
	v.gop = std::max(1, int(cfg.gop_seconds * fps + 0.5));
	v.b_frames = cfg.b_frames;
	v.slices = cfg.slices;

	RateControl rc = cfg.rate_control;
	const bool ull = cfg.quality == QualityMode::UltraLowLatency;
	const bool hq = cfg.quality == QualityMode::HighQuality;
	const bool low_bw = cfg.quality == QualityMode::LowBandwidth;
	if (rc == RateControl::Auto)
		rc = (ull || low_bw) ? RateControl::CBR : RateControl::VBR;
	if (rc == RateControl::CBR)
		v.max_rate = v.bitrate;
	// VBV: one frame for ultra low latency (no bursts), half a second otherwise
	v.buffer_size = ull ? std::max<int64_t>(v.bitrate / fps, 1000) : v.max_rate / 2;
	if (!hq && cfg.b_frames == 0)
		v.b_frames = 0;
	const bool intra_refresh = cfg.intra_refresh || ull;
	if (ull && v.slices == 0)
		v.slices = 4; // a lost packet damages one slice, not the frame
	if (rc == RateControl::CQP)
		v.constant_qp = true;
	auto &o = v.options;
	const std::string qp = std::to_string(cfg.qp);

	switch (family) {
		case Family::NVENC:
			o["preset"] = ull ? "p1" : hq ? "p6" : low_bw ? "p5" : "p4";
			o["tune"] = ull ? "ull" : hq ? "hq" : "ll";
			o["rc"] = rc == RateControl::CQP ? "constqp" : rc == RateControl::CBR ? "cbr" : "vbr";
			if (rc == RateControl::CQP)
				o["qp"] = qp;
			if (!ull)
				o["multipass"] = hq ? "fullres" : "qres";
			o["zerolatency"] = hq ? "0" : "1";
			o["delay"] = hq ? "-1" : "0";
			o["forced-idr"] = "1";
			o["udu_sei"] = "1"; // pass the frames' SEI metadata on
			if (hq || low_bw)
				o["spatial-aq"] = "1";
			if (intra_refresh)
				o["intra-refresh"] = "1";
			break;
		case Family::QSV:
			o["preset"] = ull ? "veryfast" : hq ? "slower" : "medium";
			o["look_ahead"] = "0";
			o["async_depth"] = hq ? "4" : "1";
			o["forced_idr"] = "1";
			if (intra_refresh)
				o["int_ref_type"] = "vertical";
			if (rc == RateControl::CQP)
				o["global_quality"] = qp; // ICQ-style
			break;
		case Family::AMF:
			o["usage"] = ull ? "ultralowlatency" : hq ? "transcoding" : "lowlatency";
			o["quality"] = ull ? "speed" : hq ? "quality" : "balanced";
			o["rc"] = rc == RateControl::CQP ? "cqp" : rc == RateControl::CBR ? "cbr" : "vbr_peak";
			if (rc == RateControl::CQP) {
				o["qp_i"] = qp;
				o["qp_p"] = qp;
			}
			o["forced_idr"] = "1";
			if (intra_refresh)
				o["intra_refresh_mb"] = "255";
			break;
		case Family::VAAPI:
			o["rc_mode"] = rc == RateControl::CQP ? "CQP" : rc == RateControl::CBR ? "CBR" : "VBR";
			if (rc == RateControl::CQP)
				o["qp"] = qp;
			o["async_depth"] = ull ? "1" : "2";
			break;
		case Family::MediaFoundation:
			o["scenario"] = ull ? "display_remoting" : "live_streaming";
			o["rate_control"] = rc == RateControl::CQP ? "quality" : rc == RateControl::CBR ? (ull ? "ld_cbr" : "cbr") : "ld_vbr";
			if (rc == RateControl::CQP)
				o["quality"] = std::to_string(std::clamp(100 - cfg.qp * 2, 1, 100));
			o["hw_encoding"] = "0"; // 0 = let MF pick: the GPU's MFT if there is one
			break;
		case Family::VideoToolbox:
			o["realtime"] = hq ? "0" : "1";
			o["prio_speed"] = hq ? "0" : "1";
			break;
		case Family::OpenH264:
			o["rc_mode"] = rc == RateControl::CQP ? "quality" : "bitrate";
			o["allow_skip_frames"] = ull ? "1" : "0";
			break;
		case Family::X264:
			o["udu_sei"] = "1";
			o["preset"] = ull ? "ultrafast" : hq ? "medium" : low_bw ? "faster" : "veryfast";
			if (!hq)
				o["tune"] = "zerolatency";
			o["forced-idr"] = "1";
			if (intra_refresh)
				o["intra-refresh"] = "1";
			if (rc == RateControl::CQP)
				o["qp"] = qp;
			break;
		case Family::X265:
			o["udu_sei"] = "1";
			o["preset"] = ull ? "ultrafast" : hq ? "medium" : "veryfast";
			if (!hq)
				o["tune"] = "zerolatency";
			o["forced-idr"] = "1";
			break;
		case Family::SVTAV1:
			v.max_rate_allowed = rc == RateControl::CBR;
			o["preset"] = ull ? "12" : hq ? "6" : "10";
			if (rc == RateControl::CQP)
				o["qp"] = qp;
			break;
		case Family::AOM:
			o["cpu-used"] = ull ? "8" : hq ? "4" : "7";
			o["usage"] = hq ? "good" : "realtime";
			o["lag-in-frames"] = hq ? "19" : "0";
			break;
		case Family::MJPEG:
		case Family::Other:
			break;
	}
	// H.264 High profile by default (better compression, every decoder has it)
	if (codec == Codec::H264 && cfg.profile.empty() && family != Family::OpenH264 && family != Family::MediaFoundation)
		o["profile"] = "high";
	if (!cfg.profile.empty())
		o["profile"] = cfg.profile;
	for (const auto &kv : cfg.extra_options)
		o[kv.first] = kv.second;
	return v;
}

OutputTarget resolve_output(const std::string &url_in, const std::string &format_override) {
	OutputTarget t;
	std::string url = url_in;
	if (starts_with(url, "whip+")) {
		url = url.substr(5);
		t.format = "whip";
		t.network = true;
	} else if (starts_with(url, "srt://") || starts_with(url, "udp://") || starts_with(url, "tcp://")) {
		t.format = "mpegts";
		t.network = true;
		const std::string l = lower(url);
		t.listener = l.find("mode=listener") != std::string::npos || (starts_with(url, "tcp://") && l.find("listen") != std::string::npos);
		if (starts_with(url, "udp://") && l.find("pkt_size") == std::string::npos)
			url += (url.find('?') == std::string::npos ? "?" : "&") + std::string("pkt_size=1316");
	} else if (starts_with(url, "rtp://")) {
		t.format = "rtp";
		t.network = true;
	} else if (starts_with(url, "rtsp://") || starts_with(url, "rtsps://")) {
		t.format = "rtsp";
		t.network = true;
	} else if (starts_with(url, "rtmp://") || starts_with(url, "rtmps://")) {
		t.format = "flv";
		t.network = true;
	} else {
		if (starts_with(url, "file:"))
			url = url.substr(5);
		t.file = true;
		const std::string ext = extension_of(url);
		if (ext == "mkv")
			t.format = "matroska";
		else if (ext == "mp4" || ext == "mov")
			t.format = ext == "mp4" ? "mp4" : "mov";
		else if (ext == "ts" || ext == "m2ts")
			t.format = "mpegts";
		else if (ext == "avi")
			t.format = "avi";
		else if (ext == "h264" || ext == "264")
			t.format = "h264";
		else if (ext == "hevc" || ext == "h265")
			t.format = "hevc";
		else if (ext == "ivf")
			t.format = "ivf";
		else
			t.format = "matroska";
	}
	if (!format_override.empty())
		t.format = format_override;
	t.url = url;
	return t;
}

} // namespace gs
