#pragma once
// Fixed-size ring of preallocated frames between the render thread (producer) and an encoder thread (consumer).
// Lock-free for the producer: every slot has an atomic state (with its sequence number). The producer takes a free slot, or steals the
// oldest ready one (that frame is dropped: the stream drops frames, never the simulation). The consumer takes the
// oldest ready slot. No allocation once the slots are sized. The producer never locks: it only notifies a
// condition variable (a lost wake-up costs the consumer at most one short timed wait).

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace gs {

enum class PixelLayout : uint8_t {
	NV12, // Y plane, then interleaved UV (4:2:0)
	I420, // Y plane, U plane, V plane (4:2:0)
	RGBA, // 8-bit RGBA rows (CPU fallback: converted by the encoder thread)
};

struct Frame {
	std::vector<uint8_t> data;
	PixelLayout layout = PixelLayout::NV12;
	int width = 0;  // picture size (RGBA: the source size; the encoder scales it)
	int height = 0;
	int stride = 0; // bytes per row of the first plane (Y, or RGBA); the chroma planes follow (see plane_offsets)
	int64_t capture_us = 0;   // monotonic capture time
	uint64_t frame_id = 0;    // capture counter
	bool keyframe = false;    // force a keyframe
	std::string metadata;     // user data for an SEI message ("" = none)
	std::string klv;          // KLV packet for the container's KLV stream ("" = none, see StreamConfig::klv)
};

class FrameRing {
public:
	static constexpr int kSlots = 4;

	FrameRing() {
		for (auto &s : _slot)
			s.store(kFree, std::memory_order_relaxed);
	}

	// Producer: a slot to fill (a free one, or the oldest ready one, then counted as dropped). Never blocks.
	// -1 if every slot is being read or written (not possible with one producer and one consumer).
	int begin_write() {
		for (int attempt = 0; attempt < 8; attempt++) {
			for (int i = 0; i < kSlots; i++) {
				uint64_t v = _slot[i].load(std::memory_order_acquire);
				if (state(v) == kFree && _slot[i].compare_exchange_strong(v, with_state(v, kWriting), std::memory_order_acquire))
					return i;
			}
			uint64_t v = 0;
			const int oldest = oldest_ready(v);
			if (oldest >= 0 && _slot[oldest].compare_exchange_strong(v, with_state(v, kWriting), std::memory_order_acquire)) {
				_dropped.fetch_add(1, std::memory_order_relaxed);
				return oldest;
			}
		}
		return -1;
	}

	Frame &slot(int i) { return _frames[i]; }

	void end_write(int i) {
		_slot[i].store((_next_seq++ << 2) | kReady, std::memory_order_release);
		_cv.notify_one();
	}

	// Producer gives a slot back unfilled.
	void cancel_write(int i) { _slot[i].store(with_state(_slot[i].load(), kFree), std::memory_order_release); }

	// Consumer: the oldest ready slot, or -1 after `timeout` (or after wake()).
	int begin_read(std::chrono::milliseconds timeout) {
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (true) {
			for (int attempt = 0; attempt < 4; attempt++) {
				uint64_t v = 0;
				const int oldest = oldest_ready(v);
				if (oldest < 0)
					break;
				// Same sequence and still ready: nobody refilled it since it was chosen
				if (_slot[oldest].compare_exchange_strong(v, with_state(v, kReading), std::memory_order_acquire))
					return oldest;
			}
			if (_woken.exchange(false) || std::chrono::steady_clock::now() >= deadline)
				return -1;
			std::unique_lock<std::mutex> lock(_mutex);
			_cv.wait_for(lock, std::chrono::milliseconds(2));
		}
	}

	void end_read(int i) { _slot[i].store(with_state(_slot[i].load(), kFree), std::memory_order_release); }

	// Makes a consumer waiting in begin_read return (e.g. to stop).
	void wake() {
		_woken.store(true);
		_cv.notify_all();
	}

	int queued() const {
		int n = 0;
		for (int i = 0; i < kSlots; i++)
			n += state(_slot[i].load(std::memory_order_relaxed)) == kReady ? 1 : 0;
		return n;
	}

	uint64_t dropped() const { return _dropped.load(std::memory_order_relaxed); }

private:
	// Each slot: (sequence << 2) | state, in one atomic word, so "ready with sequence n" is read and claimed at once
	static constexpr uint64_t kFree = 0, kWriting = 1, kReady = 2, kReading = 3;
	static uint64_t state(uint64_t v) { return v & 3; }
	static uint64_t with_state(uint64_t v, uint64_t st) { return (v & ~uint64_t(3)) | st; }

	int oldest_ready(uint64_t &value) const {
		int oldest = -1;
		uint64_t oldest_seq = UINT64_MAX;
		for (int i = 0; i < kSlots; i++) {
			const uint64_t v = _slot[i].load(std::memory_order_acquire);
			if (state(v) == kReady && (v >> 2) < oldest_seq) {
				oldest_seq = v >> 2;
				oldest = i;
				value = v;
			}
		}
		return oldest;
	}

	std::array<Frame, kSlots> _frames;
	std::array<std::atomic<uint64_t>, kSlots> _slot;
	uint64_t _next_seq = 1; // producer only
	std::atomic<uint64_t> _dropped{0};
	std::atomic<bool> _woken{false};
	std::mutex _mutex;
	std::condition_variable _cv;
};

} // namespace gs
