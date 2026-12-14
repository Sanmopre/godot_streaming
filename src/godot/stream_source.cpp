#include "stream_source.h"

#include "streamer.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/viewport.hpp>
#include <godot_cpp/core/class_db.hpp>

namespace godot {

Object *StreamSource::_resolve_source() {
	if (!_source.is_empty())
		return get_node_or_null(_source);
	Node *parent = get_parent();
	if (Object::cast_to<Camera3D>(parent) != nullptr || Object::cast_to<Viewport>(parent) != nullptr)
		return parent;
	return get_viewport();
}

Error StreamSource::start() {
	ERR_FAIL_NULL_V(Streamer::get_singleton(), ERR_UNAVAILABLE);
	if (_output.is_valid() && _output->is_running())
		return OK;
	Object *src = _resolve_source();
	ERR_FAIL_NULL_V_MSG(src, ERR_INVALID_PARAMETER, "StreamSource: no source at " + String(_source));
	_output = Streamer::get_singleton()->create_stream(src, _settings);
	ERR_FAIL_COND_V(_output.is_null(), ERR_CANT_CREATE);
	return _output->start();
}

void StreamSource::stop() {
	if (_output.is_valid())
		_output->stop();
}

void StreamSource::_notification(int what) {
	if (Engine::get_singleton()->is_editor_hint())
		return;
	if (what == NOTIFICATION_READY && _autostart)
		start();
	else if (what == NOTIFICATION_EXIT_TREE)
		stop();
}

void StreamSource::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_source", "path"), &StreamSource::set_source);
	ClassDB::bind_method(D_METHOD("get_source"), &StreamSource::get_source);
	ClassDB::bind_method(D_METHOD("set_settings", "settings"), &StreamSource::set_settings);
	ClassDB::bind_method(D_METHOD("get_settings"), &StreamSource::get_settings);
	ClassDB::bind_method(D_METHOD("set_autostart", "enabled"), &StreamSource::set_autostart);
	ClassDB::bind_method(D_METHOD("get_autostart"), &StreamSource::get_autostart);
	ClassDB::bind_method(D_METHOD("start"), &StreamSource::start);
	ClassDB::bind_method(D_METHOD("stop"), &StreamSource::stop);
	ClassDB::bind_method(D_METHOD("get_output"), &StreamSource::get_output);
	ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "source", PROPERTY_HINT_NODE_PATH_VALID_TYPES, "Camera3D,Viewport"), "set_source", "get_source");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "settings", PROPERTY_HINT_RESOURCE_TYPE, "StreamSettings"), "set_settings", "get_settings");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "autostart"), "set_autostart", "get_autostart");
}

} // namespace godot
