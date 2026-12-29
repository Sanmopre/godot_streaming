// Unit tests of the core (no Godot): frame ring, presets and URL mapping, encoder probe, encode -> file and
// -> UDP / SRT loopback, read back with the inspector (frames, keyframes, colours, SEI metadata).
//   gs_unit_tests [--verbose]

#include "config.h"
#include "encoder.h"
#include "frame_ring.h"
#include "inspect.h"
#include "pipeline.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
}

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, ...)                                    \
	do {                                                    \
		g_checks++;                                         \
		if (cond) {                                         \
			std::printf("  ok   ");                         \
		} else {                                            \
			g_failures++;                                   \
			std::printf("  FAIL ");                         \
		}                                                   \
		std::printf(__VA_ARGS__);                           \
		std::printf("\n");                                  \
		std::fflush(stdout);                                \
	} while (0)

using namespace gs;

// ------------------------------------------------------------------ helpers

// A frame of one colour (sRGB 0..255) in the layout given, BT.709 limited range (as the GPU shader writes it).
static void fill_colour(Frame &f, PixelLayout layout, int w, int h, int r, int g, int b, bool full = false) {
	const double R = r / 255.0, G = g / 255.0, B = b / 255.0;
	const double Y = 0.2126 * R + 0.7152 * G + 0.0722 * B;
	const double U = (B - Y) / 1.8556, V = (R - Y) / 1.5748;
	// MJPEG: BT.601 full range (JPEG), as the GPU shader writes it for full-range encoders
	const double ky = full ? 255 : 219, kc = full ? 255 : 224, y0 = full ? 0 : 16;
	double Yv = Y, Uv = U, Vv = V;
	if (full) {
		Yv = 0.299 * R + 0.587 * G + 0.114 * B;
		Uv = (B - Yv) / 1.772;
		Vv = (R - Yv) / 1.402;
	}
	const uint8_t y = uint8_t(std::lround(y0 + ky * Yv));
	const uint8_t u = uint8_t(std::clamp(std::lround(128 + kc * Uv), 0L, 255L));
	const uint8_t v = uint8_t(std::clamp(std::lround(128 + kc * Vv), 0L, 255L));
	f.layout = layout;
	f.width = w;
	f.height = h;
	f.stride = (w + 7) & ~7;
	f.data.assign(size_t(f.stride) * h * 3 / 2, 0);
	std::memset(f.data.data(), y, size_t(f.stride) * h);
	uint8_t *c = f.data.data() + size_t(f.stride) * h;
	if (layout == PixelLayout::NV12) {
		for (int i = 0; i < f.stride * h / 2; i += 2) {
			c[i] = u;
			c[i + 1] = v;
		}
	} else {
		std::memset(c, u, size_t(f.stride / 2) * (h / 2));
		std::memset(c + size_t(f.stride / 2) * (h / 2), v, size_t(f.stride / 2) * (h / 2));
	}
}

static bool near_rgb(const InspectResult &r, int x, int y, int R, int G, int B, int tol) {
	if (r.image_rgb.empty())
		return false;
	const uint8_t *p = &r.image_rgb[(size_t(y) * r.image_width + x) * 3];
	return std::abs(p[0] - R) <= tol && std::abs(p[1] - G) <= tol && std::abs(p[2] - B) <= tol;
}

static std::string rgb_at(const InspectResult &r, int x, int y) {
	if (r.image_rgb.empty())
		return "none";
	const uint8_t *p = &r.image_rgb[(size_t(y) * r.image_width + x) * 3];
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%d,%d,%d", p[0], p[1], p[2]);
	return buf;
}

static bool has_protocol(const char *name) {
	void *opaque = nullptr;
	const char *p;
	while ((p = avio_enum_protocols(&opaque, 1)))
		if (std::strcmp(p, name) == 0)
			return true;
	return false;
}

// Feeds `count` frames at `fps` into a running pipeline (as the render thread would).
static void feed(Pipeline &pipe, int count, int fps, int r, int g, int b, bool metadata) {
	const int64_t t0 = now_us();
	for (int i = 0; i < count; i++) {
		const int slot = pipe.ring().begin_write();
		if (slot >= 0) {
			Frame &f = pipe.ring().slot(slot);
			fill_colour(f, pipe.input_layout(), pipe.width(), pipe.height(), r, g, b, pipe.full_range());
			f.capture_us = now_us();
			f.frame_id = uint64_t(i);
			f.metadata = metadata ? "frame=" + std::to_string(i) : "";
			// Of every length around a TS packet's
			f.klv = metadata ? "klv" + std::to_string(i) + ":" + std::string(size_t(100 + i * 5), char('a' + i % 26)) : "";
			pipe.ring().end_write(slot);
		}
		const int64_t next = t0 + int64_t(i + 1) * 1000000 / fps;
		while (now_us() < next)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

// Until the file is open: frames before that are not recorded, and it can take a slow machine a while.
static void wait_connected(Pipeline &pipe) {
	for (int i = 0; i < 1000 && !pipe.stats().connected; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

static void drain_events(Pipeline &pipe, std::vector<StreamEvent> &events) {
	StreamEvent e;
	while (pipe.poll_event(e)) {
		events.push_back(e);
		if (e.type == StreamEvent::Error || e.type == StreamEvent::Warning)
			std::printf("       event: %s\n", e.message.c_str());
	}
}

// ------------------------------------------------------------------ tests

static void test_ring() {
	std::printf("frame ring\n");
	FrameRing ring;
	for (int i = 0; i < FrameRing::kSlots; i++) {
		const int s = ring.begin_write();
		ring.slot(s).frame_id = uint64_t(i);
		ring.end_write(s);
	}
	CHECK(ring.queued() == FrameRing::kSlots && ring.dropped() == 0, "fills %d slots without drops", FrameRing::kSlots);
	const int s = ring.begin_write(); // full: steals the oldest (frame 0)
	ring.slot(s).frame_id = 99;
	ring.end_write(s);
	CHECK(ring.dropped() == 1, "full ring drops the oldest frame (dropped %llu)", (unsigned long long)ring.dropped());
	std::vector<uint64_t> order;
	int r;
	while ((r = ring.begin_read(std::chrono::milliseconds(0))) >= 0) {
		order.push_back(ring.slot(r).frame_id);
		ring.end_read(r);
	}
	CHECK(order == std::vector<uint64_t>({1, 2, 3, 99}), "reads oldest first (1 2 3 99)");

	// Producer / consumer threads: every frame read is newer than the last, none read twice
	FrameRing ring2;
	std::atomic<bool> done{false};
	std::atomic<uint64_t> read_count{0}, bad{0};
	std::thread consumer([&] {
		uint64_t last = 0;
		bool first = true;
		while (!done.load() || ring2.queued() > 0) {
			const int i = ring2.begin_read(std::chrono::milliseconds(5));
			if (i < 0)
				continue;
			const uint64_t id = ring2.slot(i).frame_id;
			if (!first && id <= last)
				bad++;
			first = false;
			last = id;
			read_count++;
			if (id % 7 == 0)
				std::this_thread::sleep_for(std::chrono::microseconds(50)); // a slow consumer
			ring2.end_read(i);
		}
	});
	const uint64_t produced = 200000;
	for (uint64_t id = 1; id <= produced; id++) {
		const int i = ring2.begin_write();
		if (i < 0) {
			bad++;
			continue;
		}
		ring2.slot(i).frame_id = id;
		ring2.end_write(i);
	}
	done = true;
	ring2.wake();
	consumer.join();
	CHECK(bad.load() == 0, "threads: frames in order, no slot lost (%llu read + %llu dropped of %llu)",
			(unsigned long long)read_count.load(), (unsigned long long)ring2.dropped(), (unsigned long long)produced);
	CHECK(read_count.load() + ring2.dropped() == produced, "threads: read + dropped = produced");

	// Paced producer (5 kHz, far above any frame rate): the consumer keeps up, nothing is dropped
	FrameRing ring3;
	std::atomic<bool> done3{false};
	std::atomic<uint64_t> read3{0};
	std::thread consumer3([&] {
		while (!done3.load() || ring3.queued() > 0) {
			const int i = ring3.begin_read(std::chrono::milliseconds(5));
			if (i >= 0) {
				read3++;
				ring3.end_read(i);
			}
		}
	});
	const int paced = 2000;
	const int64_t t0 = now_us();
	for (int k = 0; k < paced; k++) {
		const int i = ring3.begin_write();
		ring3.slot(i).frame_id = uint64_t(k);
		ring3.end_write(i);
		while (now_us() < t0 + int64_t(k + 1) * 200) {
		}
	}
	done3 = true;
	ring3.wake();
	consumer3.join();
	// Nothing lost (every frame read or counted as dropped); a shared CI runner can preempt the consumer for a few
	// frames' time, so up to 1 % may be dropped.
	CHECK(read3.load() + ring3.dropped() == uint64_t(paced) && ring3.dropped() <= uint64_t(paced / 100),
			"paced 5 kHz: %llu of %d read, %llu dropped",
			(unsigned long long)read3.load(), paced, (unsigned long long)ring3.dropped());
}

static void test_config() {
	std::printf("presets and outputs\n");
	CHECK(auto_bitrate_kbps(1920, 1080, 60, Codec::H264, QualityMode::FastGood) == 8709, "auto bitrate 1080p60 H.264 = 8709 kbps");
	CHECK(auto_bitrate_kbps(1920, 1080, 60, Codec::HEVC, QualityMode::FastGood) < 8709, "HEVC needs less");
	auto t = resolve_output("srt://0.0.0.0:9000?mode=listener");
	CHECK(t.format == "mpegts" && t.network && t.listener, "srt listener -> mpegts, waits for a client");
	t = resolve_output("udp://239.0.0.1:5000");
	CHECK(t.format == "mpegts" && t.url == "udp://239.0.0.1:5000?pkt_size=1316", "udp -> mpegts, pkt_size 1316 added");
	t = resolve_output("rtsp://127.0.0.1:8554/iris/cam1");
	CHECK(t.format == "rtsp" && !t.listener, "rtsp -> rtsp publisher");
	t = resolve_output("whip+http://127.0.0.1:8889/iris/whip");
	CHECK(t.format == "whip" && t.url == "http://127.0.0.1:8889/iris/whip", "whip+http -> whip muxer on http");
	t = resolve_output("C:/rec/out.mkv");
	CHECK(t.format == "matroska" && t.file, "file .mkv -> matroska");
	t = resolve_output("file:/tmp/x.ts?y");
	CHECK(t.format == "mpegts" && t.url == "/tmp/x.ts?y", "file: prefix stripped, .ts -> mpegts");
	t = resolve_output("rtp://127.0.0.1:5004");
	CHECK(t.format == "rtp", "rtp -> rtp (SDP)");

	EncoderConfig cfg;
	cfg.width = 1280;
	cfg.height = 720;
	cfg.fps = 60;
	PresetValues p = build_preset(cfg, Family::NVENC, Codec::H264);
	CHECK(p.options["preset"] == "p4" && p.options["tune"] == "ll" && p.options["rc"] == "vbr" && p.b_frames == 0 && p.gop == 120,
			"FAST_GOOD on NVENC: p4, tune ll, vbr, no B-frames, 2 s GOP");
	cfg.quality = QualityMode::UltraLowLatency;
	p = build_preset(cfg, Family::NVENC, Codec::H264);
	CHECK(p.options["tune"] == "ull" && p.options["rc"] == "cbr" && p.options["intra-refresh"] == "1" && p.buffer_size == p.bitrate / 60,
			"ULTRA_LOW_LATENCY: ull, cbr, intra refresh, one-frame VBV");
	cfg.quality = QualityMode::FastGood;
	cfg.extra_options["spatial-aq"] = "1";
	p = build_preset(cfg, Family::NVENC, Codec::H264);
	CHECK(p.options["spatial-aq"] == "1", "extra options pass through");
}

static std::vector<EncoderInfo> test_probe() {
	std::printf("encoder probe\n");
	const int64_t t0 = now_us();
	auto list = probe_encoders();
	std::string names;
	for (const auto &e : list)
		names += e.name + (e.hardware ? "(hw) " : " ");
	CHECK(!list.empty(), "working encoders (%.1f s): %s", (now_us() - t0) / 1e6, names.c_str());
	CHECK(std::any_of(list.begin(), list.end(), [](const EncoderInfo &e) { return e.name == "mjpeg"; }), "mjpeg always works");
	return list;
}

static void test_file(const std::vector<EncoderInfo> &working, Codec codec, const std::string &encoder, const std::string &ext) {
	const std::string path = (std::filesystem::temp_directory_path() / ("gs_unit_" + (encoder.empty() ? std::string(codec_label(codec)) : encoder) + ext)).string();
	std::printf("file %s (%s)\n", path.c_str(), encoder.empty() ? codec_label(codec) : encoder.c_str());
	std::filesystem::remove(path);
	Pipeline pipe;
	StreamConfig cfg;
	cfg.url = path;
	cfg.encoder.codec = codec;
	cfg.encoder.encoder_name = encoder;
	cfg.encoder.width = 640;
	cfg.encoder.height = 360;
	cfg.encoder.fps = 30;
	cfg.encoder.gop_seconds = 1.0;
	cfg.klv = true;
	const std::string err = pipe.start(cfg, working);
	CHECK(err.empty(), "starts (%s, %s input)%s%s", pipe.encoder_name().c_str(), pipe.input_layout() == PixelLayout::NV12 ? "NV12" : "I420",
			err.empty() ? "" : ": ", err.c_str());
	if (!err.empty())
		return;
	wait_connected(pipe);
	feed(pipe, 30, 30, 255, 0, 0, true);  // red, then
	feed(pipe, 30, 30, 0, 0, 255, true);  // blue
	pipe.request_keyframe();
	feed(pipe, 30, 30, 0, 255, 0, true);  // green
	const StreamStats st = pipe.stats();
	pipe.stop();
	std::vector<StreamEvent> events;
	drain_events(pipe, events);
	CHECK(std::none_of(events.begin(), events.end(), [](auto &e) { return e.type == StreamEvent::Error; }), "no errors");
	CHECK(st.frames_encoded >= 85, "encoded %llu of 90 frames (%.2f ms/frame, %.0f fps)", (unsigned long long)st.frames_encoded,
			st.encode_ms_avg, st.fps_encoded);
	const InspectResult r = inspect(path, 1000, 10.0, 10);
	CHECK(r.error.empty(), "reads back%s%s", r.error.empty() ? "" : ": ", r.error.c_str());
	CHECK(r.width == 640 && r.height == 360, "640x360 (got %dx%d, %s %s)", r.width, r.height, r.codec.c_str(), r.pix_fmt.c_str());
	CHECK(r.frames >= 85, "%d frames decoded, %d keyframes", r.frames, r.keyframes);
	CHECK(r.keyframes >= 3, "a keyframe each second (GOP 1 s) plus the forced one");
	CHECK(r.fps > 25 && r.fps < 35, "timestamps at %.1f fps", r.fps);
	const int tol = codec == Codec::MJPEG ? 12 : 10;
	CHECK(near_rgb(r, 320, 180, 255, 0, 0, tol), "frame 10 is red (%s)", rgb_at(r, 320, 180).c_str());
	const InspectResult last = inspect(path, 1000, 10.0, -1);
	CHECK(near_rgb(last, 320, 180, 0, 255, 0, tol), "last frame is green (%s)", rgb_at(last, 320, 180).c_str());
	if (pipe.supports_metadata()) {
		CHECK(!r.metadata.empty() && r.metadata[0].rfind("frame=", 0) == 0, "SEI metadata read back (%zu, first '%s')", r.metadata.size(),
				r.metadata.empty() ? "" : r.metadata[0].c_str());
	} else {
		std::printf("       (no SEI metadata with %s)\n", pipe.encoder_name().c_str());
	}
	CHECK(pipe.klv() == (ext == ".ts") && r.klv_stream == pipe.klv(), "KLV stream only in MPEG-TS (%d)", int(r.klv_stream));
	if (pipe.klv()) {
		// Whole and unchanged, each with the time stamp of its own frame
		size_t good = 0, paired = 0;
		for (size_t i = 0; i < r.klv.size(); i++) {
			const int n = std::atoi(r.klv[i].c_str() + 3);
			good += r.klv[i] == "klv" + std::to_string(n) + ":" + std::string(size_t(100 + n * 5), char('a' + n % 26));
			paired += r.klv_frame[i] == int64_t(i);
		}
		CHECK(int(r.klv.size()) == r.frames && good == r.klv.size() && paired == r.klv.size(),
				"a KLV packet per frame (%zu of %d; %zu unchanged, %zu with their frame's time)", r.klv.size(), r.frames, good, paired);
	}
	std::filesystem::remove(path);
}

static void test_network(const std::vector<EncoderInfo> &working, const std::string &send_url, const std::string &receive_url, bool receiver_first) {
	std::printf("network %s\n", send_url.c_str());
	std::atomic<bool> cancel{false};
	InspectResult received;
	std::thread receiver;
	auto start_receiver = [&] {
		receiver = std::thread([&] { received = inspect(receive_url, 30, 12.0, -1, "", &cancel); });
	};
	if (receiver_first) {
		start_receiver();
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
	}
	Pipeline pipe;
	StreamConfig cfg;
	cfg.url = send_url;
	cfg.encoder.width = 320;
	cfg.encoder.height = 240;
	cfg.encoder.fps = 30;
	cfg.encoder.gop_seconds = 0.5;
	const std::string err = pipe.start(cfg, working);
	CHECK(err.empty(), "starts (%s)%s%s", pipe.encoder_name().c_str(), err.empty() ? "" : ": ", err.c_str());
	if (!receiver_first) {
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		start_receiver();
	}
	// Frames for up to 8 s or until the receiver has its 30
	std::atomic<bool> feeding{true};
	std::thread feeder([&] {
		const int64_t until = now_us() + 8000000;
		while (feeding.load() && now_us() < until)
			feed(pipe, 5, 30, 255, 255, 0, false);
	});
	receiver.join();
	feeding = false;
	feeder.join();
	const StreamStats st = pipe.stats();
	pipe.stop();
	std::vector<StreamEvent> events;
	drain_events(pipe, events);
	const bool connected = std::any_of(events.begin(), events.end(), [](auto &e) { return e.type == StreamEvent::Connected; });
	CHECK(connected, "output connected (%llu bytes sent)", (unsigned long long)st.bytes_sent);
	CHECK(received.error.empty() && received.frames >= 20, "receiver decoded %d frames (%s)%s%s", received.frames, received.codec.c_str(),
			received.error.empty() ? "" : ": ", received.error.c_str());
	CHECK(near_rgb(received, 160, 120, 255, 255, 0, 12), "received picture is yellow (%s)", rgb_at(received, 160, 120).c_str());
}

// RTP: the sender writes the SDP; the receiver opens it (and the RTP port it names)
static void test_rtp(const std::vector<EncoderInfo> &working) {
	std::printf("network rtp://127.0.0.1:47014 (SDP)\n");
	const std::string sdp = (std::filesystem::temp_directory_path() / "gs_unit_rtp.sdp").string();
	std::filesystem::remove(sdp);
	Pipeline pipe;
	StreamConfig cfg;
	cfg.url = "rtp://127.0.0.1:47014";
	cfg.sdp_path = sdp;
	cfg.encoder.width = 320;
	cfg.encoder.height = 240;
	cfg.encoder.fps = 30;
	cfg.encoder.gop_seconds = 0.5;
	CHECK(pipe.start(cfg, working).empty(), "starts (%s)", pipe.encoder_name().c_str());
	for (int i = 0; i < 50 && !std::filesystem::exists(sdp); i++)
		feed(pipe, 1, 30, 0, 255, 255, false);
	CHECK(std::filesystem::exists(sdp) && pipe.sdp().find("m=video") != std::string::npos, "SDP written (%zu bytes)", pipe.sdp().size());
	std::atomic<bool> feeding{true};
	std::thread feeder([&] {
		while (feeding.load())
			feed(pipe, 5, 30, 0, 255, 255, false);
	});
	const InspectResult r = inspect(sdp, 20, 10.0, -1);
	feeding = false;
	feeder.join();
	pipe.stop();
	CHECK(r.error.empty() && r.frames >= 20, "receiver decoded %d frames via the SDP%s%s", r.frames, r.error.empty() ? "" : ": ", r.error.c_str());
	CHECK(near_rgb(r, 160, 120, 0, 255, 255, 12), "received picture is cyan (%s)", rgb_at(r, 160, 120).c_str());
	std::filesystem::remove(sdp);
}

static void test_runtime(const std::vector<EncoderInfo> &working) {
	std::printf("runtime controls\n");
	const std::string path = (std::filesystem::temp_directory_path() / "gs_unit_runtime.ts").string();
	Pipeline pipe;
	StreamConfig cfg;
	cfg.url = path;
	cfg.encoder.width = 640;
	cfg.encoder.height = 360;
	cfg.encoder.fps = 30;
	cfg.encoder.gop_seconds = 10.0;
	CHECK(pipe.start(cfg, working).empty(), "starts (%s)", pipe.encoder_name().c_str());
	wait_connected(pipe);
	feed(pipe, 20, 30, 128, 128, 128, false);
	const bool bitrate_ok = pipe.set_bitrate(500);
	pipe.request_keyframe();
	feed(pipe, 20, 30, 128, 128, 128, false);
	pipe.set_paused(true);
	const uint64_t before = pipe.stats().frames_encoded;
	feed(pipe, 10, 30, 128, 128, 128, false);
	const uint64_t paused = pipe.stats().frames_encoded - before;
	pipe.set_paused(false);
	feed(pipe, 10, 30, 128, 128, 128, false);
	const StreamStats st = pipe.stats();
	pipe.stop();
	CHECK(bitrate_ok && st.bitrate_kbps_target == 500, "bitrate changed at run time (target %lld kbps)", (long long)st.bitrate_kbps_target);
	CHECK(paused <= 1, "paused: no frames encoded (%llu)", (unsigned long long)paused);
	const InspectResult r = inspect(path, 1000, 10.0, -1);
	CHECK(r.keyframes >= 2 && r.frames >= 45, "forced keyframe inside a 10 s GOP (%d keyframes, %d frames, %llu dropped)", r.keyframes, r.frames, (unsigned long long)(st.dropped_frames + st.dropped_packets));
	std::filesystem::remove(path);
}

int main(int argc, char **argv) {
	if (!(argc > 1 && std::strcmp(argv[1], "--verbose") == 0))
		av_log_set_level(AV_LOG_ERROR);
	avformat_network_init();
	test_ring();
	test_config();
	const auto working = test_probe();
	test_file(working, Codec::Auto, "", ".mkv");
	test_file(working, Codec::MJPEG, "", ".mkv");
	for (const auto &e : working)
		if (e.codec != Codec::MJPEG && (e.hardware || e.name == "libopenh264" || e.name == "libsvtav1"))
			test_file(working, e.codec, e.name, e.codec == Codec::AV1 ? ".mkv" : ".ts"); // FFmpeg reads no AV1 back from MPEG-TS
	test_runtime(working);
	test_network(working, "udp://127.0.0.1:47011", "udp://127.0.0.1:47011", true);
	test_rtp(working);
	if (has_protocol("srt")) {
		test_network(working, "srt://127.0.0.1:47012?mode=listener", "srt://127.0.0.1:47012?mode=caller", false);
	} else {
		std::printf("(no srt protocol in this FFmpeg build)\n");
	}
	std::printf("%s: %d checks, %d failed\n", g_failures == 0 ? "== all passed" : "== FAILED", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
