#pragma once

#include "pipeline.h"

#include <godot_cpp/classes/environment.hpp>
#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/classes/viewport.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/vector2i.hpp>

namespace godot {

// Everything about one stream: output, codec and encoder tuning, and (for Camera3D sources, whose viewport the
// plugin owns) the render settings. A Resource: save it as .tres, edit it in the inspector.
class StreamSettings : public Resource {
	GDCLASS(StreamSettings, Resource)

public:
	enum Codec { CODEC_AUTO, CODEC_H264, CODEC_HEVC, CODEC_AV1, CODEC_MJPEG };
	enum QualityMode { QUALITY_FAST_GOOD, QUALITY_ULTRA_LOW_LATENCY, QUALITY_HIGH_QUALITY, QUALITY_LOW_BANDWIDTH };
	enum RateControl { RATE_CONTROL_AUTO, RATE_CONTROL_CBR, RATE_CONTROL_VBR, RATE_CONTROL_CQP };
	enum EncoderPref { ENCODER_AUTO, ENCODER_HARDWARE_ONLY, ENCODER_SOFTWARE_ONLY };
	enum SourceColorSpace { COLOR_SPACE_AUTO, COLOR_SPACE_SRGB, COLOR_SPACE_LINEAR };

	// The plain configuration (paths made absolute).
	gs::StreamConfig to_config(int width, int height) const;
	Vector2i output_size(Vector2i source_size) const;

#define GS_PROP(type, name, def)                     \
private:                                             \
	type name = def;                                 \
                                                     \
public:                                              \
	void set_##name(const type &v) { name = v; emit_changed(); } \
	type get_##name() const { return name; }

	GS_PROP(String, url, "srt://0.0.0.0:9000?mode=listener")
	GS_PROP(String, format, "")
	GS_PROP(int, codec, CODEC_AUTO)
	GS_PROP(String, encoder_name, "")
	GS_PROP(int, encoder_pref, ENCODER_AUTO)
	GS_PROP(int, quality_mode, QUALITY_FAST_GOOD)
	GS_PROP(Vector2i, size, Vector2i())
	GS_PROP(int, fps, 30)
	GS_PROP(int, rate_control, RATE_CONTROL_AUTO)
	GS_PROP(int, bitrate_kbps, 0)
	GS_PROP(int, max_bitrate_kbps, 0)
	GS_PROP(int, qp, 23)
	GS_PROP(double, gop_seconds, 2.0)
	GS_PROP(int, b_frames, 0)
	GS_PROP(bool, full_range, false)
	GS_PROP(bool, intra_refresh, false)
	GS_PROP(int, slices, 0)
	GS_PROP(String, profile, "")
	GS_PROP(Dictionary, extra_options, Dictionary())
	GS_PROP(Dictionary, output_options, Dictionary())
	GS_PROP(String, sdp_path, "")
	GS_PROP(int, source_color_space, COLOR_SPACE_AUTO)
	GS_PROP(bool, flip_vertical, false)
	GS_PROP(bool, burn_in_frame_counter, false)
	GS_PROP(double, render_scale, 1.0)
	GS_PROP(int, msaa_3d, Viewport::MSAA_DISABLED)
	GS_PROP(int, screen_space_aa, Viewport::SCREEN_SPACE_AA_DISABLED)
	GS_PROP(bool, use_taa, false)
	GS_PROP(Ref<Environment>, environment_override, Ref<Environment>())
	GS_PROP(bool, copy_camera_effects, true)
#undef GS_PROP

protected:
	static void _bind_methods();
};

} // namespace godot

VARIANT_ENUM_CAST(StreamSettings::Codec);
VARIANT_ENUM_CAST(StreamSettings::QualityMode);
VARIANT_ENUM_CAST(StreamSettings::RateControl);
VARIANT_ENUM_CAST(StreamSettings::EncoderPref);
VARIANT_ENUM_CAST(StreamSettings::SourceColorSpace);
