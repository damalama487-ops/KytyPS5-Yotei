#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_FRAME_READINESS_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_FRAME_READINESS_H_

#include "common/timer.h"

#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace Libs::Graphics::FrameReadiness {

inline const char* CsvPath() noexcept {
	static const char* const path = std::getenv("KYTY_FRAME_READINESS_CSV");
	return path != nullptr && *path != '\0' ? path : nullptr;
}

inline uint32_t ArmDelay() noexcept {
	static const uint32_t delay = [] {
		const char* value = std::getenv("KYTY_FRAME_READINESS_ARM_FRAMES");
		return value == nullptr ? 0u : static_cast<uint32_t>(std::strtoul(value, nullptr, 10));
	}();
	return delay;
}

inline std::atomic<bool> armed {false};

inline bool Enabled() noexcept {
	return CsvPath() != nullptr && (ArmDelay() == 0 || armed.load(std::memory_order_relaxed));
}

// PresentThread only. The optional delay allows a continuous OFF/ON pair in a loaded scene.
inline void ArmAfterGameplay(uint32_t frame, bool gameplay_started) {
	if (CsvPath() == nullptr || ArmDelay() == 0 || !gameplay_started ||
	    armed.load(std::memory_order_relaxed)) return;
	static const uint32_t world_frame = frame;
	if (frame - world_frame < ArmDelay()) return;
	const auto qpc = Common::Timer::QueryPerformanceCounter();
	armed.store(true, std::memory_order_relaxed);
	std::fprintf(stderr, "FRAME_READINESS_ARM frame=%" PRIu32 " qpc=%" PRIu64 "\n", frame, qpc);
}
inline uint64_t Stamp() noexcept {
	return Enabled() ? Common::Timer::QueryPerformanceCounter() : 0;
}

struct Sample {
	const char* event;
	uint64_t id;
	uint64_t qpc;
	uint64_t prepared = 0;
	uint64_t gpu_observed = 0;
	uint64_t pending = 0;
	uint64_t ready = 0;
	int result = 0;
};

inline thread_local uint64_t present_id = 0;

class PresentScope {
public:
	explicit PresentScope(uint64_t id) noexcept : previous(present_id) { present_id = id; }
	~PresentScope() { present_id = previous; }
	PresentScope(const PresentScope&) = delete;
	PresentScope& operator=(const PresentScope&) = delete;
private:
	uint64_t previous;
};

struct Recorder {
	std::mutex mutex;
	std::array<Sample, 512> samples {};
	size_t count = 0;
	uint64_t lost = 0;
	std::FILE* file = nullptr;
	bool tried_open = false;
};

inline Recorder& Buffer() {
	static Recorder recorder;
	return recorder;
}

inline void Record(Sample sample) {
	auto& buffer = Buffer();
	std::lock_guard lock(buffer.mutex);
	if (buffer.count == buffer.samples.size()) {
		++buffer.lost;
		return;
	}
	buffer.samples[buffer.count++] = sample;
}

// Called only by PresentThread, outside the queue and renderer locks.
inline void Drain(bool final = false) {
	if (!Enabled()) return;
	auto& buffer = Buffer();
	std::array<Sample, 512> batch;
	size_t count;
	uint64_t lost;
	{
		std::lock_guard lock(buffer.mutex);
		if (!final && buffer.count < 64) return;
		count = buffer.count;
		lost = buffer.lost;
		for (size_t i = 0; i < count; ++i) batch[i] = buffer.samples[i];
		buffer.count = 0;
		buffer.lost = 0;
	}
	if (!buffer.tried_open) {
		buffer.tried_open = true;
		buffer.file = std::fopen(CsvPath(), "wb");
		if (buffer.file == nullptr) {
			std::fprintf(stderr, "Could not open KYTY_FRAME_READINESS_CSV\n");
		} else {
			std::fputs("event,id,qpc,prepared_qpc,gpu_observed_qpc,pending,ready,result,qpc_hz\n", buffer.file);
		}
	}
	if (buffer.file == nullptr) return;
	const auto frequency = Common::Timer::QueryPerformanceFrequency();
	const auto write = [&buffer, frequency](const Sample& s) {
		std::fprintf(buffer.file, "%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
		             ",%" PRIu64 ",%" PRIu64 ",%d,%" PRIu64 "\n",
		             s.event, s.id, s.qpc, s.prepared, s.gpu_observed, s.pending, s.ready, s.result, frequency);
	};
	for (size_t i = 0; i < count; ++i) write(batch[i]);
	if (lost != 0) write({"lost", 0, Common::Timer::QueryPerformanceCounter(), 0, 0, lost});
	std::fflush(buffer.file);
	if (final) {
		std::fclose(buffer.file);
		buffer.file = nullptr;
	}
}

} // namespace Libs::Graphics::FrameReadiness

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_FRAME_READINESS_H_
