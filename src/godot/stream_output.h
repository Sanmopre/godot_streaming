#pragma once

#include "pipeline.h"
#include "stream_settings.h"

#include <godot_cpp/classes/camera3d.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/classes/sub_viewport.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/variant/callable.hpp>

#include <memory>

namespace godot {

class Streamer;

// One stream: a source (Viewport, Camera3D or Texture2D), its settings, an encoder and an output. Made by
// Streamer.create_stream(). Frames are captured on the GPU, converted to YUV there and read back asynchronously;
// encoding and sending run on their own threads, so a slow network drops stream frames, never game frames.
class StreamOutput : public RefCounted {
	GDCLASS(StreamOutput, RefCounted)
	friend class Streamer;

public:
	Error start();
	void stop();
	void pause();
	void resume();
	bool is_paused() const { return _paused; }
	void request_keyframe();
	bool set_bitrate(int kbps);
	bool is_running() const { return _running; }
	Dictionary get_stats() const;
	SubViewport *get_source_viewport() const;
	Object *get_source() const;
	Ref<StreamSettings> get_settings() const { return _settings; }
	String get_url() const;
	String get_encoder_name() const;
	Vector2i get_output_size() const { return _size; }
	String get_sdp() const;
	void set_frame_metadata_provider(const Callable &c) { _metadata_provider = c; }
	Callable get_frame_metadata_provider() const { return _metadata_provider; }
	void set_frame_klv_provider(const Callable &c) { _klv_provider = c; }
	Callable get_frame_klv_provider() const { return _klv_provider; }
	int get_id() const { return _id; }

protected:
	static void _bind_methods();

private:
	enum SourceKind { SOURCE_VIEWPORT, SOURCE_CAMERA, SOURCE_TEXTURE };

	// Set up by Streamer
	int _id = 0;
	SourceKind _kind = SOURCE_VIEWPORT;
	ObjectID _source;
	Ref<StreamSettings> _settings;
	Callable _metadata_provider;
	Callable _klv_provider;

	// Owned viewport (Camera3D sources)
	SubViewport *_viewport = nullptr;
	ObjectID _viewport_id;
	Camera3D *_mirror = nullptr;

	// Run state (main thread)
	std::shared_ptr<gs::Pipeline> _pipeline;
	bool _running = false;
	bool _paused = false;
	Vector2i _size;
	double _next_due = 0.0;       // seconds (engine ticks)
	bool _render_requested = false; // owned viewport: rendering this frame, captured next frame
	uint64_t _frames_captured = 0;
	uint64_t _frames_skipped = 0;  // no free GPU buffer / no texture
	std::vector<int64_t> _capture_times; // last second, for fps_captured
	int64_t _started_us = 0;
	String _last_error;
	String _encoder_notes;

	Ref<Texture2D> _source_texture() const;
	Vector2i _source_size() const;
};

} // namespace godot
