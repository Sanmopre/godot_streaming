#include "stream_output.h"

#include "streamer.h"

#include <godot_cpp/classes/viewport_texture.hpp>
#include <godot_cpp/classes/window.hpp>
#include <godot_cpp/core/class_db.hpp>

namespace godot {

Error StreamOutput::start() {
	ERR_FAIL_NULL_V(Streamer::get_singleton(), ERR_UNAVAILABLE);
	return Streamer::get_singleton()->_start(this);
}

void StreamOutput::stop() {
	if (Streamer::get_singleton() != nullptr)
		Streamer::get_singleton()->_stop(this, true);
}

void StreamOutput::pause() {
	_paused = true;
	if (_pipeline)
		_pipeline->set_paused(true);
}

void StreamOutput::resume() {
	_paused = false;
	if (_pipeline) {
		_pipeline->set_paused(false);
		_pipeline->request_keyframe();
	}
}

void StreamOutput::request_keyframe() {
	if (_pipeline)
		_pipeline->request_keyframe();
}

bool StreamOutput::set_bitrate(int kbps) {
	if (!_pipeline || !_running)
		return false;
	return _pipeline->set_bitrate(kbps);
}

Object *StreamOutput::get_source() const {
	return ObjectDB::get_instance(_source);
}

SubViewport *StreamOutput::get_source_viewport() const {
	return _viewport;
}

String StreamOutput::get_url() const {
	return _settings.is_valid() ? _settings->get_url() : String();
}

String StreamOutput::get_encoder_name() const {
	return _pipeline ? String(_pipeline->encoder_name().c_str()) : String();
}

String StreamOutput::get_sdp() const {
	return _pipeline ? String::utf8(_pipeline->sdp().c_str()) : String();
}

Ref<Texture2D> StreamOutput::_source_texture() const {
	if (_viewport != nullptr)
		return _viewport->get_texture();
	Object *o = ObjectDB::get_instance(_source);
	if (Viewport *vp = Object::cast_to<Viewport>(o))
		return vp->get_texture();
	if (Texture2D *t = Object::cast_to<Texture2D>(o))
		return Ref<Texture2D>(t);
	return Ref<Texture2D>();
}

Vector2i StreamOutput::_source_size() const {
	Object *o = ObjectDB::get_instance(_source);
	if (Camera3D *cam = Object::cast_to<Camera3D>(o)) {
		if (cam->is_inside_tree() && cam->get_viewport() != nullptr)
			return Vector2i(cam->get_viewport()->get_visible_rect().size);
		return Vector2i();
	}
	if (Window *w = Object::cast_to<Window>(o))
		return w->get_size();
	if (SubViewport *sv = Object::cast_to<SubViewport>(o))
		return sv->get_size();
	if (Viewport *vp = Object::cast_to<Viewport>(o))
		return Vector2i(vp->get_visible_rect().size);
	if (Texture2D *t = Object::cast_to<Texture2D>(o))
		return Vector2i(t->get_width(), t->get_height());
	return Vector2i();
}

Dictionary StreamOutput::get_stats() const {
	Dictionary d;
	d["running"] = _running;
	d["paused"] = _paused;
	d["url"] = get_url();
	d["width"] = _size.x;
	d["height"] = _size.y;
	d["frames_captured"] = int64_t(_frames_captured);
	d["error"] = _last_error;
	d["encoder_notes"] = _encoder_notes;
	const int64_t now = gs::now_us();
	int recent = 0;
	for (int64_t t : _capture_times)
		recent += now - t <= 1000000 ? 1 : 0;
	d["fps_captured"] = recent;
	if (!_pipeline) {
		d["encoder_name"] = String();
		return d;
	}
	const gs::StreamStats s = _pipeline->stats();
	d["encoder_name"] = String(_pipeline->encoder_name().c_str());
	d["hardware"] = _pipeline->encoder_hardware();
	d["metadata_supported"] = _pipeline->supports_metadata();
	d["klv"] = _pipeline->klv();
	d["fps_encoded"] = s.fps_encoded;
	d["frames_encoded"] = int64_t(s.frames_encoded);
	const uint64_t gpu_dropped = Streamer::get_singleton() != nullptr ? Streamer::get_singleton()->gpu_dropped(_id) : 0;
	d["dropped_frames"] = int64_t(s.dropped_frames + _frames_skipped + gpu_dropped);
	d["dropped_packets"] = int64_t(s.dropped_packets);
	d["encode_ms_avg"] = s.encode_ms_avg;
	d["bitrate_kbps_actual"] = s.bitrate_kbps_actual;
	d["bitrate_kbps_target"] = s.bitrate_kbps_target;
	d["queue_depth"] = s.queue_depth;
	d["connected"] = s.connected;
	d["reconnects"] = int64_t(s.reconnects);
	d["bytes_sent"] = int64_t(s.bytes_sent);
	d["uptime_s"] = _running ? double(now - _started_us) / 1e6 : s.uptime_s;
	d["gpu_capture"] = Streamer::get_singleton() != nullptr && Streamer::get_singleton()->is_gpu_capture();
	return d;
}

void StreamOutput::_bind_methods() {
	ClassDB::bind_method(D_METHOD("start"), &StreamOutput::start);
	ClassDB::bind_method(D_METHOD("stop"), &StreamOutput::stop);
	ClassDB::bind_method(D_METHOD("pause"), &StreamOutput::pause);
	ClassDB::bind_method(D_METHOD("resume"), &StreamOutput::resume);
	ClassDB::bind_method(D_METHOD("is_paused"), &StreamOutput::is_paused);
	ClassDB::bind_method(D_METHOD("request_keyframe"), &StreamOutput::request_keyframe);
	ClassDB::bind_method(D_METHOD("set_bitrate", "kbps"), &StreamOutput::set_bitrate);
	ClassDB::bind_method(D_METHOD("is_running"), &StreamOutput::is_running);
	ClassDB::bind_method(D_METHOD("get_stats"), &StreamOutput::get_stats);
	ClassDB::bind_method(D_METHOD("get_source_viewport"), &StreamOutput::get_source_viewport);
	ClassDB::bind_method(D_METHOD("get_source"), &StreamOutput::get_source);
	ClassDB::bind_method(D_METHOD("get_settings"), &StreamOutput::get_settings);
	ClassDB::bind_method(D_METHOD("get_url"), &StreamOutput::get_url);
	ClassDB::bind_method(D_METHOD("get_encoder_name"), &StreamOutput::get_encoder_name);
	ClassDB::bind_method(D_METHOD("get_output_size"), &StreamOutput::get_output_size);
	ClassDB::bind_method(D_METHOD("get_sdp"), &StreamOutput::get_sdp);
	ClassDB::bind_method(D_METHOD("get_id"), &StreamOutput::get_id);
	ClassDB::bind_method(D_METHOD("set_frame_metadata_provider", "provider"), &StreamOutput::set_frame_metadata_provider);
	ClassDB::bind_method(D_METHOD("get_frame_metadata_provider"), &StreamOutput::get_frame_metadata_provider);
	ADD_PROPERTY(PropertyInfo(Variant::CALLABLE, "frame_metadata_provider"), "set_frame_metadata_provider", "get_frame_metadata_provider");
	ClassDB::bind_method(D_METHOD("set_frame_klv_provider", "provider"), &StreamOutput::set_frame_klv_provider);
	ClassDB::bind_method(D_METHOD("get_frame_klv_provider"), &StreamOutput::get_frame_klv_provider);
	ADD_PROPERTY(PropertyInfo(Variant::CALLABLE, "frame_klv_provider"), "set_frame_klv_provider", "get_frame_klv_provider");

	ADD_SIGNAL(MethodInfo("started"));
	ADD_SIGNAL(MethodInfo("stopped"));
	ADD_SIGNAL(MethodInfo("error", PropertyInfo(Variant::STRING, "message")));
	ADD_SIGNAL(MethodInfo("warning", PropertyInfo(Variant::STRING, "message")));
	ADD_SIGNAL(MethodInfo("client_connected", PropertyInfo(Variant::STRING, "url")));
	ADD_SIGNAL(MethodInfo("client_disconnected", PropertyInfo(Variant::STRING, "url")));
}

} // namespace godot
