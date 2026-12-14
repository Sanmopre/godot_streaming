#pragma once

#include "stream_output.h"

#include <godot_cpp/classes/node.hpp>

namespace godot {

// Drag-and-drop streaming: streams `source` (a Camera3D or Viewport; empty = the parent if it is one, else the
// window) with `settings`; starts on ready when `autostart`, stops when it leaves the tree.
class StreamSource : public Node {
	GDCLASS(StreamSource, Node)

public:
	void set_source(const NodePath &p) { _source = p; }
	NodePath get_source() const { return _source; }
	void set_settings(const Ref<StreamSettings> &s) { _settings = s; }
	Ref<StreamSettings> get_settings() const { return _settings; }
	void set_autostart(bool v) { _autostart = v; }
	bool get_autostart() const { return _autostart; }

	Error start();
	void stop();
	Ref<StreamOutput> get_output() const { return _output; }

	void _notification(int what);

protected:
	static void _bind_methods();

private:
	Object *_resolve_source();
	NodePath _source;
	Ref<StreamSettings> _settings;
	bool _autostart = true;
	Ref<StreamOutput> _output;
};

} // namespace godot
