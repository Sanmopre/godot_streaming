#include "streamer.h"

#include "inspect.h"

#include <godot_cpp/classes/display_server.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/json.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rd_shader_source.hpp>
#include <godot_cpp/classes/rd_shader_spirv.hpp>
#include <godot_cpp/classes/rd_sampler_state.hpp>
#include <godot_cpp/classes/rd_texture_format.hpp>
#include <godot_cpp/classes/rd_uniform.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/scene_tree.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/classes/viewport_texture.hpp>
#include <godot_cpp/classes/window.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <cstring>
#include <thread>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/log.h>
}

namespace godot {

Streamer *Streamer::_singleton = nullptr;

namespace {

// RGBA -> YUV 4:2:0 (NV12 or I420) in a storage buffer. One invocation: 8x2 pixels (whole 32-bit words).
const char *kConvertShader = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(set = 0, binding = 1, std430) restrict writeonly buffer Out { uint words[]; } dst;
layout(push_constant, std430) uniform Params {
	ivec2 size;   // output picture (even)
	int stride;   // bytes per Y row (multiple of 8)
	uint flags;   // 1 I420, 2 full range, 4 BT.601, 8 linear source, 16 flip, 32 frame counter
	uint frame;
	uint pad0, pad1, pad2;
} P;

vec3 fetch(ivec2 p) {
	vec2 uv = (vec2(p) + 0.5) / vec2(P.size);
	if ((P.flags & 16u) != 0u) uv.y = 1.0 - uv.y;
	vec3 c = textureLod(src, uv, 0.0).rgb;
	if ((P.flags & 8u) != 0u) { // linear (HDR viewport): clip, sRGB curve
		c = clamp(c, 0.0, 1.0);
		c = mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));
	}
	if ((P.flags & 32u) != 0u && p.y < 16 && p.x < 32 * 16) { // frame counter: 32 bits, 16 px squares
		uint bit = (P.frame >> uint(31 - p.x / 16)) & 1u;
		c = vec3(float(bit));
	}
	if (p.x >= P.size.x) c = vec3(0.0); // row padding
	return clamp(c, 0.0, 1.0);
}

void main() {
	ivec2 g = ivec2(gl_GlobalInvocationID.xy);
	int x0 = g.x * 8;
	int y0 = g.y * 2;
	if (x0 >= P.stride || y0 >= P.size.y) return;
	bool full = (P.flags & 2u) != 0u;
	vec3 k = (P.flags & 4u) != 0u ? vec3(0.299, 0.587, 0.114) : vec3(0.2126, 0.7152, 0.0722);
	float ys = full ? 255.0 : 219.0, yo = full ? 0.0 : 16.0, cs = full ? 255.0 : 224.0;
	uint ybytes[16];
	vec3 sums[4];
	for (int i = 0; i < 4; i++) sums[i] = vec3(0.0);
	for (int row = 0; row < 2; row++) {
		for (int i = 0; i < 8; i++) {
			vec3 c = fetch(ivec2(x0 + i, y0 + row));
			ybytes[row * 8 + i] = uint(clamp(round(yo + ys * dot(c, k)), 0.0, 255.0));
			sums[i / 2] += c;
		}
	}
	int ybase = (y0 * P.stride + x0) / 4;
	for (int row = 0; row < 2; row++) {
		int b = row * 8;
		dst.words[ybase + row * P.stride / 4] = ybytes[b] | (ybytes[b + 1] << 8) | (ybytes[b + 2] << 16) | (ybytes[b + 3] << 24);
		dst.words[ybase + row * P.stride / 4 + 1] = ybytes[b + 4] | (ybytes[b + 5] << 8) | (ybytes[b + 6] << 16) | (ybytes[b + 7] << 24);
	}
	uint u[4], v[4];
	for (int i = 0; i < 4; i++) {
		vec3 c = sums[i] * 0.25;
		float y = dot(c, k);
		u[i] = uint(clamp(round(128.0 + cs * (c.b - y) / (2.0 * (1.0 - k.b))), 0.0, 255.0));
		v[i] = uint(clamp(round(128.0 + cs * (c.r - y) / (2.0 * (1.0 - k.r))), 0.0, 255.0));
	}
	int plane = P.stride * P.size.y;
	if ((P.flags & 1u) == 0u) { // NV12: UVUV...
		int w = (plane + g.y * P.stride + x0) / 4;
		dst.words[w] = u[0] | (v[0] << 8) | (u[1] << 16) | (v[1] << 24);
		dst.words[w + 1] = u[2] | (v[2] << 8) | (u[3] << 16) | (v[3] << 24);
	} else { // I420: U plane, V plane
		int cstride = P.stride / 2;
		dst.words[(plane + g.y * cstride + x0 / 2) / 4] = u[0] | (u[1] << 8) | (u[2] << 16) | (u[3] << 24);
		dst.words[(plane + cstride * (P.size.y / 2) + g.y * cstride + x0 / 2) / 4] = v[0] | (v[1] << 8) | (v[2] << 16) | (v[3] << 24);
	}
}
)GLSL";

constexpr uint32_t kFlagI420 = 1, kFlagFull = 2, kFlag601 = 4, kFlagLinear = 8, kFlagFlip = 16, kFlagCounter = 32;

int64_t ticks_us() {
	return gs::now_us();
}

std::string utf8(const String &s) {
	const CharString c = s.utf8();
	return std::string(c.get_data(), size_t(c.length()));
}

void ffmpeg_log(void *avcl, int level, const char *fmt, va_list vl) {
	if (level > av_log_get_level())
		return;
	char line[1024];
	int print_prefix = 1;
	av_log_format_line(avcl, level, fmt, vl, line, sizeof(line), &print_prefix);
	size_t n = std::strlen(line);
	while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
		line[--n] = 0;
	if (n > 0)
		UtilityFunctions::print_verbose(String("[FFmpeg] ") + String::utf8(line));
}

} // namespace

// ------------------------------------------------------------------------------------------- life cycle

Streamer::Streamer() {
	_singleton = this;
	av_log_set_level(_log_level);
	av_log_set_callback(ffmpeg_log);
	avformat_network_init();
}

Streamer::~Streamer() {
	_shutdown();
	av_log_set_callback(av_log_default_callback);
	avformat_network_deinit();
	if (_singleton == this)
		_singleton = nullptr;
}

void Streamer::set_ffmpeg_log_level(int level) {
	_log_level = level;
	av_log_set_level(level);
}

void Streamer::_ensure_helper(Node *near) {
	if (_helper != nullptr && ObjectDB::get_instance(_helper_id) != nullptr)
		return;
	SceneTree *tree = near != nullptr && near->is_inside_tree() ? near->get_tree() : Object::cast_to<SceneTree>(Engine::get_singleton()->get_main_loop());
	if (tree == nullptr || tree->get_root() == nullptr)
		return;
	_helper = memnew(StreamerHelper);
	_helper_id = _helper->get_instance_id();
	_helper->set_name("StreamerHelper");
	_helper->set_process_priority(1 << 30); // after everything else moved the cameras
	_helper->set_process_mode(Node::PROCESS_MODE_ALWAYS);
	tree->get_root()->call_deferred("add_child", _helper, false, Node::INTERNAL_MODE_BACK);
}

void Streamer::_shutdown() {
	stop_all();
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs != nullptr && rs->get_rendering_device() != nullptr && (_shader.is_valid() || _sampler.is_valid()))
		rs->call_on_render_thread(callable_mp(this, &Streamer::_rt_free_shared));
	_helper = nullptr;
}

void StreamerHelper::_process(double) {
	if (Streamer *s = Streamer::get_singleton())
		s->_process();
}

void StreamerHelper::_notification(int what) {
	if (what == NOTIFICATION_EXIT_TREE || what == NOTIFICATION_WM_CLOSE_REQUEST) {
		// Before the RenderingDevice goes: stop the streams and free the GPU buffers
		if (Streamer *s = Streamer::get_singleton())
			s->_shutdown();
	}
}

// ------------------------------------------------------------------------------------------- API

Ref<StreamOutput> Streamer::create_stream(Object *source, const Ref<StreamSettings> &settings) {
	ERR_FAIL_NULL_V_MSG(source, Ref<StreamOutput>(), "Streamer.create_stream: no source");
	Ref<StreamOutput> s;
	s.instantiate();
	s->_id = _next_id++;
	s->_settings = settings.is_valid() ? settings : Ref<StreamSettings>(memnew(StreamSettings));
	s->_source = source->get_instance_id();
	if (Object::cast_to<Camera3D>(source) != nullptr) {
		s->_kind = StreamOutput::SOURCE_CAMERA;
	} else if (Object::cast_to<Viewport>(source) != nullptr) {
		s->_kind = StreamOutput::SOURCE_VIEWPORT;
	} else if (Object::cast_to<Texture2D>(source) != nullptr) {
		s->_kind = StreamOutput::SOURCE_TEXTURE;
	} else {
		ERR_FAIL_V_MSG(Ref<StreamOutput>(), "Streamer.create_stream: the source must be a Viewport, a Camera3D or a Texture2D");
	}
	_ensure_helper(Object::cast_to<Node>(source));
	return s;
}

TypedArray<StreamOutput> Streamer::get_streams() const {
	TypedArray<StreamOutput> out;
	for (const auto &s : _streams)
		out.push_back(s);
	return out;
}

void Streamer::stop_all() {
	const auto streams = _streams;
	for (const auto &s : streams)
		_stop(s.ptr(), true);
}

const std::vector<gs::EncoderInfo> &Streamer::_working_encoders() {
	if (!_probed) {
		const int64_t t0 = ticks_us();
		_encoders = gs::probe_encoders();
		_probed = true;
		String names;
		for (const auto &e : _encoders)
			names += String(e.name.c_str()) + (e.hardware ? " (hw) " : " ");
		UtilityFunctions::print_verbose(vformat("Streamer: encoders (%.2f s): %s", (ticks_us() - t0) / 1e6, names));
	}
	return _encoders;
}

TypedArray<Dictionary> Streamer::get_available_encoders() {
	TypedArray<Dictionary> out;
	for (const auto &e : _working_encoders()) {
		Dictionary d;
		d["codec"] = String(e.codec_name.c_str());
		d["name"] = String(e.name.c_str());
		d["hardware"] = e.hardware;
		out.push_back(d);
	}
	return out;
}

String Streamer::get_default_encoder(int codec) {
	const auto &list = _working_encoders();
	std::vector<gs::Codec> codecs = codec == 0 ? std::vector<gs::Codec>{gs::Codec::H264, gs::Codec::HEVC, gs::Codec::AV1, gs::Codec::MJPEG}
											   : std::vector<gs::Codec>{gs::Codec(codec)};
	for (gs::Codec c : codecs)
		for (const auto &e : list)
			if (e.codec == c)
				return String(e.name.c_str());
	return String();
}

bool Streamer::is_codec_supported(int codec) {
	return !get_default_encoder(codec).is_empty();
}

PackedStringArray Streamer::get_protocols() const {
	PackedStringArray out;
	void *opaque = nullptr;
	const char *p;
	while ((p = avio_enum_protocols(&opaque, 1)))
		out.push_back(String(p));
	return out;
}

String Streamer::get_ffmpeg_version() const {
	return String(av_version_info());
}

bool Streamer::is_gpu_capture() const {
	return RenderingServer::get_singleton()->get_rendering_device() != nullptr;
}

Dictionary Streamer::inspect(const String &url, int max_frames, double timeout_s, int image_frame) {
	String u = url;
	if (u.begins_with("res://") || u.begins_with("user://"))
		u = ProjectSettings::get_singleton()->globalize_path(u);
	const gs::InspectResult r = gs::inspect(utf8(u), MAX(1, max_frames), timeout_s, image_frame);
	Dictionary d;
	d["error"] = String::utf8(r.error.c_str());
	d["format"] = String(r.format.c_str());
	d["codec"] = String(r.codec.c_str());
	d["width"] = r.width;
	d["height"] = r.height;
	d["frames"] = r.frames;
	d["keyframes"] = r.keyframes;
	d["fps"] = r.fps;
	d["duration_s"] = r.duration_s;
	d["pix_fmt"] = String(r.pix_fmt.c_str());
	d["color_range"] = String(r.color_range.c_str());
	Array meta;
	PackedInt64Array meta_frames;
	for (size_t i = 0; i < r.metadata.size(); i++) {
		PackedByteArray b;
		b.resize(int64_t(r.metadata[i].size()));
		if (!r.metadata[i].empty())
			std::memcpy(b.ptrw(), r.metadata[i].data(), r.metadata[i].size());
		meta.push_back(b);
		meta_frames.push_back(int64_t(r.metadata_frame[i]));
	}
	d["metadata"] = meta;
	d["metadata_frames"] = meta_frames;
	TypedArray<PackedByteArray> klv;
	PackedInt64Array klv_frames;
	for (size_t i = 0; i < r.klv.size(); i++) {
		PackedByteArray b;
		b.resize(int64_t(r.klv[i].size()));
		std::memcpy(b.ptrw(), r.klv[i].data(), r.klv[i].size());
		klv.push_back(b);
		klv_frames.push_back(r.klv_frame[i]);
	}
	d["klv_stream"] = r.klv_stream;
	d["klv"] = klv;
	d["klv_frames"] = klv_frames;
	if (!r.image_rgb.empty()) {
		PackedByteArray px;
		px.resize(int64_t(r.image_rgb.size()));
		std::memcpy(px.ptrw(), r.image_rgb.data(), r.image_rgb.size());
		d["image"] = Image::create_from_data(r.image_width, r.image_height, false, Image::FORMAT_RGB8, px);
	}
	return d;
}

// ------------------------------------------------------------------------------------------- start / stop

Error Streamer::_start(StreamOutput *s) {
	if (s->_running)
		return OK;
	Object *src = ObjectDB::get_instance(s->_source);
	ERR_FAIL_NULL_V_MSG(src, ERR_INVALID_PARAMETER, "StreamOutput.start: the source was freed");
	_ensure_helper(Object::cast_to<Node>(src));
	const Ref<StreamSettings> &st = s->_settings;
	s->_size = st->output_size(s->_source_size());

	// Camera3D: our own SubViewport rendering the camera's world through a mirror camera
	if (s->_kind == StreamOutput::SOURCE_CAMERA && s->_viewport == nullptr) {
		Camera3D *cam = Object::cast_to<Camera3D>(src);
		SubViewport *vp = memnew(SubViewport);
		vp->set_name(vformat("Stream%d", s->_id));
		vp->set_size(s->_size);
		vp->set_update_mode(SubViewport::UPDATE_DISABLED);
		vp->set_msaa_3d(Viewport::MSAA(st->get_msaa_3d()));
		vp->set_screen_space_aa(Viewport::ScreenSpaceAA(st->get_screen_space_aa()));
		vp->set_use_taa(st->get_use_taa());
		vp->set_scaling_3d_scale(float(st->get_render_scale()));
		vp->set_disable_input(true);
		if (cam->is_inside_tree())
			vp->set_world_3d(cam->get_world_3d());
		Camera3D *mirror = memnew(Camera3D);
		mirror->set_name("Camera");
		vp->add_child(mirror);
		mirror->set_current(true);
		s->_viewport = vp;
		s->_viewport_id = vp->get_instance_id();
		s->_mirror = mirror;
		if (_helper != nullptr)
			_helper->call_deferred("add_child", vp);
		_sync_camera(s);
	}

	gs::StreamConfig cfg = st->to_config(s->_size.x, s->_size.y);
	cfg.klv = s->_klv_provider.is_valid();
	// NVENC: GeForce cards take a limited number of sessions; past it, the next encoder
	int nvenc = 0;
	for (const auto &o : _streams)
		if (o->_pipeline && gs::family_of(o->_pipeline->encoder_name()) == gs::Family::NVENC)
			nvenc++;
	if (_nvenc_limit > 0 && nvenc >= _nvenc_limit)
		for (const char *n : {"h264_nvenc", "hevc_nvenc", "av1_nvenc"})
			cfg.encoder.skip_encoders.push_back(n);

	auto pipeline = std::make_shared<gs::Pipeline>();
	const std::string err = pipeline->start(cfg, _working_encoders());
	if (!err.empty()) {
		s->_last_error = String::utf8(err.c_str());
		s->emit_signal("error", s->_last_error);
		if (s->_viewport != nullptr) {
			s->_viewport->queue_free();
			s->_viewport = nullptr;
			s->_mirror = nullptr;
		}
		return ERR_CANT_CREATE;
	}
	// Tell when it is not the first choice (another encoder failed, or the session limit)
	s->_encoder_notes = String();
	for (const auto &e : _working_encoders()) {
		if (cfg.encoder.codec != gs::Codec::Auto && e.codec != cfg.encoder.codec)
			continue;
		if (cfg.encoder.pref == gs::EncoderPref::SoftwareOnly && e.hardware)
			continue;
		if (cfg.encoder.encoder_name.empty() && e.name != pipeline->encoder_name()) {
			s->_encoder_notes = vformat("using %s, not %s%s", pipeline->encoder_name().c_str(), e.name.c_str(),
					nvenc >= _nvenc_limit && _nvenc_limit > 0 ? String(" (NVENC session limit)") : String(" (it did not open)"));
			s->emit_signal("warning", s->_encoder_notes);
		}
		break;
	}

	auto gpu = std::make_shared<GpuStream>();
	gpu->pipeline = pipeline;
	gpu->width = pipeline->width();
	gpu->height = pipeline->height();
	gpu->stride = (gpu->width + 7) & ~7;
	gpu->layout = pipeline->input_layout();
	gpu->buffer_size = uint32_t(gpu->stride) * uint32_t(gpu->height) * 3 / 2;
	uint32_t flags = 0;
	if (gpu->layout == gs::PixelLayout::I420)
		flags |= kFlagI420;
	if (pipeline->full_range())
		flags |= kFlagFull;
	if (gs::family_of(pipeline->encoder_name()) == gs::Family::MJPEG)
		flags |= kFlag601;
	if (st->get_source_color_space() == StreamSettings::COLOR_SPACE_LINEAR)
		flags |= kFlagLinear;
	if (st->get_flip_vertical())
		flags |= kFlagFlip;
	if (st->get_burn_in_frame_counter())
		flags |= kFlagCounter;
	gpu->flags = flags;
	gpu->auto_color_space = st->get_source_color_space() == StreamSettings::COLOR_SPACE_AUTO;
	{
		std::lock_guard<std::mutex> lock(_gpu_mutex);
		_gpu[s->_id] = gpu;
	}
	s->_pipeline = pipeline;
	s->_running = true;
	s->_paused = false;
	s->_render_requested = false;
	s->_frames_captured = 0;
	s->_frames_skipped = 0;
	s->_capture_times.clear();
	s->_started_us = ticks_us();
	s->_next_due = double(ticks_us()) / 1e6;
	s->_last_error = String();
	_streams.push_back(Ref<StreamOutput>(s));
	s->call_deferred("emit_signal", "started");
	return OK;
}

void Streamer::_stop(StreamOutput *s, bool emit) {
	if (!s->_running)
		return;
	Ref<StreamOutput> keep(s); // alive until the end of this function
	s->_running = false;
	if (s->_pipeline)
		s->_pipeline->stop();
	_poll_events(s); // the last events (disconnected...)
	{
		std::lock_guard<std::mutex> lock(_gpu_mutex);
		auto it = _gpu.find(s->_id);
		if (it != _gpu.end())
			it->second->released = true;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs != nullptr && rs->get_rendering_device() != nullptr)
		rs->call_on_render_thread(callable_mp(this, &Streamer::_rt_release).bind(s->_id));
	else {
		std::lock_guard<std::mutex> lock(_gpu_mutex);
		_gpu.erase(s->_id);
	}
	if (s->_viewport != nullptr) {
		if (ObjectDB::get_instance(s->_viewport_id) != nullptr)
			s->_viewport->queue_free();
		s->_viewport = nullptr;
		s->_mirror = nullptr;
	}
	for (auto it = _streams.begin(); it != _streams.end(); ++it) {
		if (it->ptr() == s) {
			_streams.erase(it);
			break;
		}
	}
	if (emit)
		s->emit_signal("stopped");
}

// ------------------------------------------------------------------------------------------- per frame

void Streamer::_process() {
	const int64_t now = ticks_us();
	const auto streams = _streams;
	for (const auto &ref : streams) {
		StreamOutput *s = ref.ptr();
		_poll_events(s);
		if (!s->_running)
			continue;
		if (ObjectDB::get_instance(s->_source) == nullptr) {
			s->_last_error = "the source was freed";
			s->emit_signal("error", s->_last_error);
			_stop(s, true);
			continue;
		}
		if (s->_kind == StreamOutput::SOURCE_CAMERA)
			_sync_camera(s);
		if (s->_paused)
			continue;
		// An owned viewport rendered last frame because a capture was due: its texture holds it now
		if (s->_render_requested) {
			s->_render_requested = false;
			_capture(s, now);
		}
		const double t = double(now) / 1e6;
		const double period = 1.0 / MAX(1, s->_settings->get_fps());
		if (t + 0.004 >= s->_next_due) {
			s->_next_due += period;
			if (s->_next_due < t)
				s->_next_due = t + period; // late (hitch): no burst of catch-up frames
			if (s->_viewport != nullptr) {
				s->_viewport->set_update_mode(SubViewport::UPDATE_ONCE); // render it this frame, capture next frame
				s->_render_requested = true;
			} else {
				_capture(s, now);
			}
		}
	}
}

void Streamer::_poll_events(StreamOutput *s) {
	if (!s->_pipeline)
		return;
	gs::StreamEvent e;
	bool ended = false;
	while (s->_pipeline->poll_event(e)) {
		const String msg = String::utf8(e.message.c_str());
		switch (e.type) {
			case gs::StreamEvent::Connected:
				s->emit_signal("client_connected", msg);
				break;
			case gs::StreamEvent::Disconnected:
				s->emit_signal("client_disconnected", msg);
				break;
			case gs::StreamEvent::Warning:
				s->emit_signal("warning", msg);
				break;
			case gs::StreamEvent::Error:
				s->_last_error = msg;
				s->emit_signal("error", msg);
				ended = true;
				break;
			case gs::StreamEvent::Stopped:
				ended = true;
				break;
		}
	}
	if (ended && s->_running)
		_stop(s, true);
}

void Streamer::_sync_camera(StreamOutput *s) {
	Camera3D *cam = Object::cast_to<Camera3D>(ObjectDB::get_instance(s->_source));
	Camera3D *m = s->_mirror;
	if (cam == nullptr || m == nullptr || !cam->is_inside_tree())
		return;
	if (s->_viewport->get_world_3d() != cam->get_world_3d())
		s->_viewport->set_world_3d(cam->get_world_3d());
	if (m->is_inside_tree())
		m->set_global_transform(cam->get_global_transform());
	m->set_projection(cam->get_projection());
	m->set_keep_aspect_mode(cam->get_keep_aspect_mode());
	m->set_fov(cam->get_fov());
	m->set_size(cam->get_size());
	m->set_frustum_offset(cam->get_frustum_offset());
	m->set_near(cam->get_near());
	m->set_far(cam->get_far());
	m->set_h_offset(cam->get_h_offset());
	m->set_v_offset(cam->get_v_offset());
	m->set_cull_mask(cam->get_cull_mask());
	const Ref<StreamSettings> &st = s->_settings;
	if (st->get_environment_override().is_valid())
		m->set_environment(st->get_environment_override());
	else if (st->get_copy_camera_effects())
		m->set_environment(cam->get_environment());
	if (st->get_copy_camera_effects()) {
		m->set_attributes(cam->get_attributes());
		m->set_compositor(cam->get_compositor());
	}
}

std::string Streamer::_metadata_for(StreamOutput *s, uint64_t frame_id) {
	if (!s->_metadata_provider.is_valid())
		return {};
	const Variant v = s->_metadata_provider.call(int64_t(frame_id));
	if (v.get_type() == Variant::PACKED_BYTE_ARRAY) {
		const PackedByteArray b = v;
		return std::string(reinterpret_cast<const char *>(b.ptr()), size_t(b.size()));
	}
	if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME)
		return utf8(String(v));
	if (v.get_type() == Variant::DICTIONARY || v.get_type() == Variant::ARRAY)
		return utf8(JSON::stringify(v));
	return {};
}

PackedByteArray Streamer::_klv_for(StreamOutput *s, uint64_t frame_id) {
	if (!s->_pipeline->klv() || !s->_klv_provider.is_valid())
		return PackedByteArray();
	const Variant v = s->_klv_provider.call(int64_t(frame_id));
	return v.get_type() == Variant::PACKED_BYTE_ARRAY ? PackedByteArray(v) : PackedByteArray();
}

uint64_t Streamer::gpu_dropped(int id) {
	std::lock_guard<std::mutex> lock(_gpu_mutex);
	auto it = _gpu.find(id);
	return it != _gpu.end() ? it->second->dropped.load() : 0;
}

void Streamer::_capture(StreamOutput *s, int64_t now) {
	const Ref<Texture2D> tex = s->_source_texture();
	if (tex.is_null()) {
		s->_frames_skipped++;
		return;
	}
	const uint64_t frame_id = s->_frames_captured++;
	s->_capture_times.push_back(now);
	while (!s->_capture_times.empty() && now - s->_capture_times.front() > 1000000)
		s->_capture_times.erase(s->_capture_times.begin());
	const std::string meta = _metadata_for(s, frame_id);
	const PackedByteArray klv = _klv_for(s, frame_id);
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs->get_rendering_device() == nullptr) {
		_capture_cpu(s, tex, now, frame_id, false, meta, klv);
		return;
	}
	const RID rd_tex = rs->texture_get_rd_texture(tex->get_rid());
	if (!rd_tex.is_valid()) {
		s->_frames_skipped++;
		return;
	}
	PackedByteArray meta_bytes;
	meta_bytes.resize(int64_t(meta.size()));
	if (!meta.empty())
		std::memcpy(meta_bytes.ptrw(), meta.data(), meta.size());
	rs->call_on_render_thread(callable_mp(this, &Streamer::_rt_capture).bind(s->_id, rd_tex, now, int64_t(frame_id), false, meta_bytes, klv));
}

// Compatibility renderer (no RenderingDevice): a synchronous read of the texture, converted by the encoder thread.
void Streamer::_capture_cpu(StreamOutput *s, const Ref<Texture2D> &tex, int64_t now, uint64_t frame_id, bool key, const std::string &meta, const PackedByteArray &klv) {
	if (DisplayServer::get_singleton()->get_name() == "headless") {
		s->_frames_skipped++; // the dummy renderer has no pixels
		return;
	}
	Ref<Image> img = tex->get_image();
	if (img.is_null() || img->is_empty()) {
		s->_frames_skipped++;
		return;
	}
	if (img->get_format() != Image::FORMAT_RGBA8)
		img->convert(Image::FORMAT_RGBA8);
	gs::FrameRing &ring = s->_pipeline->ring();
	const int slot = ring.begin_write();
	if (slot < 0) {
		s->_frames_skipped++;
		return;
	}
	gs::Frame &f = ring.slot(slot);
	const PackedByteArray px = img->get_data();
	f.data.resize(size_t(px.size()));
	std::memcpy(f.data.data(), px.ptr(), size_t(px.size()));
	f.layout = gs::PixelLayout::RGBA;
	f.width = img->get_width();
	f.height = img->get_height();
	f.stride = f.width * 4;
	f.capture_us = now;
	f.frame_id = frame_id;
	f.keyframe = key;
	f.metadata = meta;
	f.klv.assign(reinterpret_cast<const char *>(klv.ptr()), size_t(klv.size()));
	ring.end_write(slot);
}

// ------------------------------------------------------------------------------------------- render thread

bool Streamer::_rt_ensure_pipeline(RenderingDevice *rd) {
	if (_pipeline_rid.is_valid())
		return true;
	if (_pipeline_failed)
		return false;
	Ref<RDShaderSource> src;
	src.instantiate();
	src->set_language(RenderingDevice::SHADER_LANGUAGE_GLSL);
	src->set_stage_source(RenderingDevice::SHADER_STAGE_COMPUTE, kConvertShader);
	Ref<RDShaderSPIRV> spirv = rd->shader_compile_spirv_from_source(src);
	if (spirv.is_null() || !spirv->get_stage_compile_error(RenderingDevice::SHADER_STAGE_COMPUTE).is_empty()) {
		_pipeline_failed = true;
		ERR_FAIL_V_MSG(false, "Streamer: the conversion shader does not compile: " +
						(spirv.is_valid() ? spirv->get_stage_compile_error(RenderingDevice::SHADER_STAGE_COMPUTE) : String()));
	}
	_shader = rd->shader_create_from_spirv(spirv, "godot_streaming RGBA->YUV");
	_pipeline_rid = rd->compute_pipeline_create(_shader);
	Ref<RDSamplerState> ss;
	ss.instantiate();
	ss->set_min_filter(RenderingDevice::SAMPLER_FILTER_LINEAR);
	ss->set_mag_filter(RenderingDevice::SAMPLER_FILTER_LINEAR);
	ss->set_repeat_u(RenderingDevice::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE);
	ss->set_repeat_v(RenderingDevice::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE);
	_sampler = rd->sampler_create(ss);
	return _pipeline_rid.is_valid();
}

void Streamer::_rt_capture(int id, RID texture, int64_t capture_us, int64_t frame_id, bool key, const PackedByteArray &metadata, const PackedByteArray &klv) {
	RenderingDevice *rd = RenderingServer::get_singleton()->get_rendering_device();
	if (rd == nullptr || !_rt_ensure_pipeline(rd))
		return;
	std::shared_ptr<GpuStream> g;
	{
		std::lock_guard<std::mutex> lock(_gpu_mutex);
		auto it = _gpu.find(id);
		if (it == _gpu.end() || it->second->released)
			return;
		g = it->second;
	}
	if (!rd->texture_is_valid(texture))
		return;
	int index = -1;
	for (int i = 0; i < GpuStream::kBuffers; i++) {
		if (!g->busy[i]) {
			index = i;
			break;
		}
	}
	if (index < 0) {
		g->dropped++; // every buffer still in flight: this frame is dropped
		return;
	}
	if (!g->buffers[index].is_valid())
		g->buffers[index] = rd->storage_buffer_create(g->buffer_size);
	uint32_t flags = g->flags;
	if (!g->uniform_sets[index].is_valid() || g->set_texture[index] != texture || !rd->uniform_set_is_valid(g->uniform_sets[index])) {
		if (g->uniform_sets[index].is_valid() && rd->uniform_set_is_valid(g->uniform_sets[index]))
			rd->free_rid(g->uniform_sets[index]);
		Ref<RDUniform> u0;
		u0.instantiate();
		u0->set_uniform_type(RenderingDevice::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE);
		u0->set_binding(0);
		u0->add_id(_sampler);
		u0->add_id(texture);
		Ref<RDUniform> u1;
		u1.instantiate();
		u1->set_uniform_type(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER);
		u1->set_binding(1);
		u1->add_id(g->buffers[index]);
		TypedArray<RDUniform> uniforms;
		uniforms.push_back(u0);
		uniforms.push_back(u1);
		g->uniform_sets[index] = rd->uniform_set_create(uniforms, _shader, 0);
		g->set_texture[index] = texture;
	}
	// Auto colour space: a float (HDR) texture holds linear values
	if (g->auto_color_space && !(flags & kFlagLinear)) {
		if (g->format_checked != texture) { // once per texture (it changes when the viewport is resized)
			Ref<RDTextureFormat> fmt = rd->texture_get_format(texture);
			g->linear_source = fmt.is_valid() && (fmt->get_format() == RenderingDevice::DATA_FORMAT_R16G16B16A16_SFLOAT ||
										 fmt->get_format() == RenderingDevice::DATA_FORMAT_R32G32B32A32_SFLOAT);
			g->format_checked = texture;
		}
		if (g->linear_source)
			flags |= kFlagLinear;
	}
	struct {
		int32_t w, h, stride;
		uint32_t flags, frame, pad0, pad1, pad2;
	} pc{g->width, g->height, g->stride, flags, uint32_t(frame_id), 0, 0, 0};
	PackedByteArray pcb;
	pcb.resize(sizeof(pc));
	std::memcpy(pcb.ptrw(), &pc, sizeof(pc));
	const int64_t list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(list, _pipeline_rid);
	rd->compute_list_bind_uniform_set(list, g->uniform_sets[index], 0);
	rd->compute_list_set_push_constant(list, pcb, sizeof(pc));
	rd->compute_list_dispatch(list, (g->stride / 8 + 7) / 8, (g->height / 2 + 7) / 8, 1);
	rd->compute_list_end();
	g->busy[index] = true;
	g->pending[index].capture_us = capture_us;
	g->pending[index].frame_id = uint64_t(frame_id);
	g->pending[index].keyframe = key;
	g->pending[index].metadata.assign(reinterpret_cast<const char *>(metadata.ptr()), size_t(metadata.size()));
	g->pending[index].klv.assign(reinterpret_cast<const char *>(klv.ptr()), size_t(klv.size()));
	const Error err = rd->buffer_get_data_async(g->buffers[index], callable_mp(this, &Streamer::_rt_readback).bind(id, index), 0, g->buffer_size);
	if (err != OK)
		g->busy[index] = false;
}

void Streamer::_rt_readback(const PackedByteArray &data, int id, int index) {
	std::shared_ptr<GpuStream> g;
	{
		std::lock_guard<std::mutex> lock(_gpu_mutex);
		auto it = _gpu.find(id);
		if (it == _gpu.end())
			return;
		g = it->second;
	}
	g->busy[index] = false;
	if (g->released || !g->pipeline || int64_t(data.size()) < int64_t(g->buffer_size))
		return;
	gs::FrameRing &ring = g->pipeline->ring();
	const int slot = ring.begin_write();
	if (slot < 0)
		return;
	gs::Frame &f = ring.slot(slot);
	if (f.data.size() != g->buffer_size)
		f.data.resize(g->buffer_size); // once per slot
	std::memcpy(f.data.data(), data.ptr(), g->buffer_size);
	f.layout = g->layout;
	f.width = g->width;
	f.height = g->height;
	f.stride = g->stride;
	f.capture_us = g->pending[index].capture_us;
	f.frame_id = g->pending[index].frame_id;
	f.keyframe = g->pending[index].keyframe;
	f.metadata = g->pending[index].metadata;
	f.klv = g->pending[index].klv;
	ring.end_write(slot);
}

void Streamer::_rt_release(int id) {
	std::shared_ptr<GpuStream> g;
	{
		std::lock_guard<std::mutex> lock(_gpu_mutex);
		auto it = _gpu.find(id);
		if (it == _gpu.end())
			return;
		g = it->second;
		_gpu.erase(it);
	}
	RenderingDevice *rd = RenderingServer::get_singleton()->get_rendering_device();
	if (rd == nullptr)
		return;
	for (int i = 0; i < GpuStream::kBuffers; i++) {
		if (g->uniform_sets[i].is_valid() && rd->uniform_set_is_valid(g->uniform_sets[i]))
			rd->free_rid(g->uniform_sets[i]);
		if (g->buffers[i].is_valid())
			rd->free_rid(g->buffers[i]); // RD frees it once the frame's GPU work (and pending readbacks) are done
	}
}

void Streamer::_rt_free_shared() {
	RenderingDevice *rd = RenderingServer::get_singleton()->get_rendering_device();
	if (rd == nullptr)
		return;
	if (_pipeline_rid.is_valid() && rd->compute_pipeline_is_valid(_pipeline_rid))
		rd->free_rid(_pipeline_rid);
	if (_shader.is_valid())
		rd->free_rid(_shader);
	if (_sampler.is_valid())
		rd->free_rid(_sampler);
	_pipeline_rid = RID();
	_shader = RID();
	_sampler = RID();
}

// ------------------------------------------------------------------------------------------- binding

void Streamer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("create_stream", "source", "settings"), &Streamer::create_stream, DEFVAL(Ref<StreamSettings>()));
	ClassDB::bind_method(D_METHOD("get_streams"), &Streamer::get_streams);
	ClassDB::bind_method(D_METHOD("stop_all"), &Streamer::stop_all);
	ClassDB::bind_method(D_METHOD("get_available_encoders"), &Streamer::get_available_encoders);
	ClassDB::bind_method(D_METHOD("get_default_encoder", "codec"), &Streamer::get_default_encoder);
	ClassDB::bind_method(D_METHOD("is_codec_supported", "codec"), &Streamer::is_codec_supported);
	ClassDB::bind_method(D_METHOD("get_protocols"), &Streamer::get_protocols);
	ClassDB::bind_method(D_METHOD("get_ffmpeg_version"), &Streamer::get_ffmpeg_version);
	ClassDB::bind_method(D_METHOD("inspect", "url", "max_frames", "timeout_s", "image_frame"), &Streamer::inspect, DEFVAL(60), DEFVAL(5.0), DEFVAL(-1));
	ClassDB::bind_method(D_METHOD("is_gpu_capture"), &Streamer::is_gpu_capture);
	ClassDB::bind_method(D_METHOD("set_nvenc_session_limit", "limit"), &Streamer::set_nvenc_session_limit);
	ClassDB::bind_method(D_METHOD("get_nvenc_session_limit"), &Streamer::get_nvenc_session_limit);
	ClassDB::bind_method(D_METHOD("set_ffmpeg_log_level", "level"), &Streamer::set_ffmpeg_log_level);
	ClassDB::bind_method(D_METHOD("get_ffmpeg_log_level"), &Streamer::get_ffmpeg_log_level);
	ADD_PROPERTY(PropertyInfo(Variant::INT, "nvenc_session_limit"), "set_nvenc_session_limit", "get_nvenc_session_limit");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "ffmpeg_log_level"), "set_ffmpeg_log_level", "get_ffmpeg_log_level");
}

} // namespace godot
