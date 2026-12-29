#pragma once
// Reads a stream or recording back (receiver side): container, codec, size, frame count, keyframes, the SEI
// metadata and the KLV packets this plugin writes, and one decoded frame as RGB. For tests, tools and health checks.

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace gs {

struct InspectResult {
	std::string error;      // "" = ok
	std::string format;
	std::string codec;
	int width = 0, height = 0;
	int frames = 0;         // decoded frames
	int keyframes = 0;
	double fps = 0;         // from the timestamps of the decoded frames
	double duration_s = 0;  // last minus first timestamp
	std::string pix_fmt;
	std::string color_range; // "tv" / "pc"
	std::vector<std::string> metadata; // SEI user data with our UUID, in decode order
	std::vector<uint64_t> metadata_frame; // index of the frame each entry came with
	bool klv_stream = false; // the container has a KLV data stream (MPEG-TS)
	std::vector<std::string> klv; // its packets, in order
	std::vector<int64_t> klv_frame; // index of the frame each packet belongs to (same time stamp), -1 = none
	int image_width = 0, image_height = 0;
	std::vector<uint8_t> image_rgb; // frame `image_frame` (or the last one), RGB24
};

// Opens `url` (file path or network URL), decodes up to `max_frames` frames or for `timeout_s` seconds.
// image_frame: which decoded frame to keep as RGB (-1 = the last one). `cancel` stops it early.
InspectResult inspect(const std::string &url, int max_frames, double timeout_s, int image_frame = -1,
		const std::string &format = "", std::atomic<bool> *cancel = nullptr);

} // namespace gs
