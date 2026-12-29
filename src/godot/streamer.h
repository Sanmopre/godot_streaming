#pragma once

#include "stream_output.h"

#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/templates/hash_map.hpp>
#include <godot_cpp/variant/typed_array.hpp>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace godot {

class StreamerHelper;

// Per-stream GPU state, used on the render thread only.
struct GpuStream {
	std::shared_ptr<gs::Pipeline> pipeline;
	int width = 0, height = 0, stride = 0;
	uint32_t buffer_size = 0;
	gs::PixelLayout layout = gs::PixelLayout::NV12;
	uint32_t flags = 0;
	bool auto_color_space = true;
	RID format_checked; // the texture whose format was looked at last
	bool linear_source = false;
	// Readbacks complete a few frames later (Godot's frame queue, more when the GPU is the bottleneck): enough
	// buffers for a capture every frame. NV12 1080p: 3 MB each.
	static constexpr int kBuffers = 6;
	RID buffers[kBuffers];
	RID uniform_sets[kBuffers];
	RID set_texture[kBuffers]; // the RD texture each uniform set was made for
	bool busy[kBuffers] = {};
	std::atomic<uint64_t> dropped{0}; // captures with every buffer still in flight
	struct Pending {
		int64_t capture_us = 0;
		uint64_t frame_id = 0;
		bool keyframe = false;
		std::string metadata;
		std::string klv;
	} pending[kBuffers];
	bool released = false;
};

// Engine singleton `Streamer`: makes streams and drives them (capture pacing, GPU conversion, signals).
class Streamer : public Object {
	GDCLASS(Streamer, Object)

public:
	static Streamer *get_singleton() { return _singleton; }
	// Captures of a stream dropped on the render thread (every readback buffer still in flight).
	uint64_t gpu_dropped(int id);
	Streamer();
	~Streamer() override;

	Ref<StreamOutput> create_stream(Object *source, const Ref<StreamSettings> &settings = Ref<StreamSettings>());
	TypedArray<StreamOutput> get_streams() const;
	void stop_all();
	TypedArray<Dictionary> get_available_encoders();
	String get_default_encoder(int codec);
	bool is_codec_supported(int codec);
	PackedStringArray get_protocols() const;
	String get_ffmpeg_version() const;
	Dictionary inspect(const String &url, int max_frames = 60, double timeout_s = 5.0, int image_frame = -1);
	bool is_gpu_capture() const;

	void set_nvenc_session_limit(int n) { _nvenc_limit = n; }
	int get_nvenc_session_limit() const { return _nvenc_limit; }
	void set_ffmpeg_log_level(int level);
	int get_ffmpeg_log_level() const { return _log_level; }

	// StreamOutput
	Error _start(StreamOutput *s);
	void _stop(StreamOutput *s, bool emit);
	const std::vector<gs::EncoderInfo> &_working_encoders();

	// StreamerHelper
	void _process();
	void _shutdown();

protected:
	static void _bind_methods();

private:
	void _ensure_helper(Node *near);
	void _capture(StreamOutput *s, int64_t now_us);
	void _capture_cpu(StreamOutput *s, const Ref<Texture2D> &tex, int64_t now_us, uint64_t frame_id, bool key, const std::string &meta, const PackedByteArray &klv);
	void _sync_camera(StreamOutput *s);
	void _poll_events(StreamOutput *s);
	std::string _metadata_for(StreamOutput *s, uint64_t frame_id);
	PackedByteArray _klv_for(StreamOutput *s, uint64_t frame_id);

	// Render thread
	void _rt_capture(int id, RID texture, int64_t capture_us, int64_t frame_id, bool key, const PackedByteArray &metadata, const PackedByteArray &klv);
	void _rt_readback(const PackedByteArray &data, int id, int index);
	void _rt_release(int id);
	void _rt_free_shared();
	bool _rt_ensure_pipeline(RenderingDevice *rd);

	static Streamer *_singleton;
	StreamerHelper *_helper = nullptr;
	ObjectID _helper_id;
	int _next_id = 1;
	std::vector<Ref<StreamOutput>> _streams; // running ones (kept alive while they run)
	std::vector<gs::EncoderInfo> _encoders;
	bool _probed = false;
	int _nvenc_limit = 8;
	int _log_level = 16; // AV_LOG_ERROR

	std::mutex _gpu_mutex;
	std::map<int, std::shared_ptr<GpuStream>> _gpu; // by stream id
	RID _shader, _pipeline_rid, _sampler;
	bool _pipeline_failed = false;
};

// Internal node under the scene root: drives the streams every frame (after everything else) and stops them
// before the RenderingDevice goes away.
class StreamerHelper : public Node {
	GDCLASS(StreamerHelper, Node)

public:
	void _process(double delta) override;
	void _notification(int what);

protected:
	static void _bind_methods() {}
};

} // namespace godot
