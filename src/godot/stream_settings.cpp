#include "stream_settings.h"

#include <godot_cpp/classes/project_settings.hpp>

namespace godot {

static std::string utf8(const String &s) {
	const CharString c = s.utf8();
	return std::string(c.get_data(), size_t(c.length()));
}

static std::map<std::string, std::string> to_map(const Dictionary &d) {
	std::map<std::string, std::string> out;
	const Array keys = d.keys();
	for (int i = 0; i < keys.size(); i++)
		out[utf8(String(keys[i]))] = utf8(String(d[keys[i]]));
	return out;
}

Vector2i StreamSettings::output_size(Vector2i source) const {
	Vector2i s = size;
	if (s.x <= 0 || s.y <= 0)
		s = source;
	if (s.x <= 0 || s.y <= 0)
		s = Vector2i(1280, 720);
	// 4:2:0 needs even sizes
	return Vector2i(MAX(16, s.x & ~1), MAX(16, s.y & ~1));
}

gs::StreamConfig StreamSettings::to_config(int width, int height) const {
	gs::StreamConfig c;
	String u = url.strip_edges();
	if (u.begins_with("res://") || u.begins_with("user://"))
		u = ProjectSettings::get_singleton()->globalize_path(u);
	c.url = utf8(u);
	c.format = utf8(format);
	c.output_options = to_map(output_options);
	String sdp = sdp_path;
	if (sdp.begins_with("res://") || sdp.begins_with("user://"))
		sdp = ProjectSettings::get_singleton()->globalize_path(sdp);
	c.sdp_path = utf8(sdp);
	gs::EncoderConfig &e = c.encoder;
	e.codec = gs::Codec(codec);
	e.encoder_name = utf8(encoder_name.strip_edges());
	e.pref = gs::EncoderPref(encoder_pref);
	e.quality = gs::QualityMode(quality_mode);
	e.rate_control = gs::RateControl(rate_control);
	e.width = width;
	e.height = height;
	e.fps = MAX(1, fps);
	e.bitrate_kbps = bitrate_kbps;
	e.max_bitrate_kbps = max_bitrate_kbps;
	e.qp = qp;
	e.gop_seconds = gop_seconds > 0.0 ? gop_seconds : 2.0;
	e.b_frames = MAX(0, b_frames);
	e.full_range = full_range;
	e.intra_refresh = intra_refresh;
	e.slices = MAX(0, slices);
	e.profile = utf8(profile);
	e.extra_options = to_map(extra_options);
	return c;
}

void StreamSettings::_bind_methods() {
#define BIND(type, name, hint, hint_string)                                                                         \
	ClassDB::bind_method(D_METHOD("set_" #name, "value"), &StreamSettings::set_##name);                             \
	ClassDB::bind_method(D_METHOD("get_" #name), &StreamSettings::get_##name);                                      \
	ADD_PROPERTY(PropertyInfo(type, #name, hint, hint_string), "set_" #name, "get_" #name);

	ADD_GROUP("Output", "");
	BIND(Variant::STRING, url, PROPERTY_HINT_NONE, "")
	BIND(Variant::STRING, format, PROPERTY_HINT_NONE, "")
	BIND(Variant::DICTIONARY, output_options, PROPERTY_HINT_NONE, "")
	BIND(Variant::STRING, sdp_path, PROPERTY_HINT_NONE, "")
	ADD_GROUP("Video", "");
	BIND(Variant::VECTOR2I, size, PROPERTY_HINT_NONE, "")
	BIND(Variant::INT, fps, PROPERTY_HINT_RANGE, "1,240,1")
	ADD_GROUP("Encoder", "");
	BIND(Variant::INT, codec, PROPERTY_HINT_ENUM, "Auto,H264,HEVC,AV1,MJPEG")
	BIND(Variant::STRING, encoder_name, PROPERTY_HINT_NONE, "")
	BIND(Variant::INT, encoder_pref, PROPERTY_HINT_ENUM, "Auto,Hardware Only,Software Only")
	BIND(Variant::INT, quality_mode, PROPERTY_HINT_ENUM, "Fast Good,Ultra Low Latency,High Quality,Low Bandwidth")
	BIND(Variant::INT, rate_control, PROPERTY_HINT_ENUM, "Auto,CBR,VBR,CQP")
	BIND(Variant::INT, bitrate_kbps, PROPERTY_HINT_RANGE, "0,500000,1,or_greater,suffix:kbps")
	BIND(Variant::INT, max_bitrate_kbps, PROPERTY_HINT_RANGE, "0,500000,1,or_greater,suffix:kbps")
	BIND(Variant::INT, qp, PROPERTY_HINT_RANGE, "0,51,1")
	BIND(Variant::FLOAT, gop_seconds, PROPERTY_HINT_RANGE, "0.1,60,0.1,suffix:s")
	BIND(Variant::INT, b_frames, PROPERTY_HINT_RANGE, "0,4,1")
	BIND(Variant::BOOL, full_range, PROPERTY_HINT_NONE, "")
	BIND(Variant::BOOL, intra_refresh, PROPERTY_HINT_NONE, "")
	BIND(Variant::INT, slices, PROPERTY_HINT_RANGE, "0,32,1")
	BIND(Variant::STRING, profile, PROPERTY_HINT_NONE, "")
	BIND(Variant::DICTIONARY, extra_options, PROPERTY_HINT_NONE, "")
	ADD_GROUP("Capture", "");
	BIND(Variant::INT, source_color_space, PROPERTY_HINT_ENUM, "Auto,sRGB,Linear")
	BIND(Variant::BOOL, flip_vertical, PROPERTY_HINT_NONE, "")
	BIND(Variant::BOOL, burn_in_frame_counter, PROPERTY_HINT_NONE, "")
	ADD_GROUP("Camera Render", "");
	BIND(Variant::FLOAT, render_scale, PROPERTY_HINT_RANGE, "0.25,2,0.05")
	BIND(Variant::INT, msaa_3d, PROPERTY_HINT_ENUM, "Disabled,2x,4x,8x")
	BIND(Variant::INT, screen_space_aa, PROPERTY_HINT_ENUM, "Disabled,FXAA,SMAA")
	BIND(Variant::BOOL, use_taa, PROPERTY_HINT_NONE, "")
	BIND(Variant::OBJECT, environment_override, PROPERTY_HINT_RESOURCE_TYPE, "Environment")
	BIND(Variant::BOOL, copy_camera_effects, PROPERTY_HINT_NONE, "")
#undef BIND

	BIND_ENUM_CONSTANT(CODEC_AUTO);
	BIND_ENUM_CONSTANT(CODEC_H264);
	BIND_ENUM_CONSTANT(CODEC_HEVC);
	BIND_ENUM_CONSTANT(CODEC_AV1);
	BIND_ENUM_CONSTANT(CODEC_MJPEG);
	BIND_ENUM_CONSTANT(QUALITY_FAST_GOOD);
	BIND_ENUM_CONSTANT(QUALITY_ULTRA_LOW_LATENCY);
	BIND_ENUM_CONSTANT(QUALITY_HIGH_QUALITY);
	BIND_ENUM_CONSTANT(QUALITY_LOW_BANDWIDTH);
	BIND_ENUM_CONSTANT(RATE_CONTROL_AUTO);
	BIND_ENUM_CONSTANT(RATE_CONTROL_CBR);
	BIND_ENUM_CONSTANT(RATE_CONTROL_VBR);
	BIND_ENUM_CONSTANT(RATE_CONTROL_CQP);
	BIND_ENUM_CONSTANT(ENCODER_AUTO);
	BIND_ENUM_CONSTANT(ENCODER_HARDWARE_ONLY);
	BIND_ENUM_CONSTANT(ENCODER_SOFTWARE_ONLY);
	BIND_ENUM_CONSTANT(COLOR_SPACE_AUTO);
	BIND_ENUM_CONSTANT(COLOR_SPACE_SRGB);
	BIND_ENUM_CONSTANT(COLOR_SPACE_LINEAR);
}

} // namespace godot
