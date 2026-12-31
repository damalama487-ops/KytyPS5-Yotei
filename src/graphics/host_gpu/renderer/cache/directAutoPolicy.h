#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_DIRECTAUTOPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_DIRECTAUTOPOLICY_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace Libs::Graphics::DirectAuto {

constexpr uint64_t kMinBufBytes            = 256ull << 10u;   // 256 KiB
constexpr uint64_t kMaxBufBytes            = 2048ull << 10u;  // 2 MiB
constexpr uint64_t kMaxGrowBytes           = 2560ull << 10u;  // 2.5 MiB
constexpr uint64_t kMaxTotalBytes          = 16ull << 20u;    // 16 MiB
constexpr uint64_t kMinUploadBytes         = 32ull << 10u;    // 32 KiB
constexpr uint64_t kOversizeMinDensityDiv     = 4u;              // >= 25% uploaded inside [min_dst, max_end]
constexpr uint64_t kOversizePromoteDensityDiv = 2u;              // >= 50% avg per-frame upload density at promotion
constexpr uint8_t  kMaxAutoGrows              = 16u;             // cap Finish() rightward grow churn per auto range
constexpr uint32_t kHotFrames                 = 6u;
constexpr uint32_t kMaxRanges              = 8u;
constexpr uint64_t kStaleTicks             = 30ull;
constexpr size_t   kMaxDirectRangesEntries = 60u;
constexpr uint64_t kEvictIdleTicks         = 120ull;          // ~4-5 s at 25-30 FPS
constexpr uint64_t kRefusedCooldownTicks   = 600ull;          // ~20-24 s before auto-retry
constexpr uint32_t kMaxEvictionsPerTick    = 2u;              // cap Finish() stalls per GC tick
constexpr size_t   kNpos                   = std::numeric_limits<size_t>::max();

struct AutoUsage {
	uint32_t count = 0;
	uint64_t bytes = 0;
};

enum class UnmapAction : uint8_t {
	None,
	DeactivateManual,
	RetireAutoDeactivateFull,
	RetireAutoDeactivatePartial,
	RetireAutoSlotOnly,
};

template <typename Ranges>
[[nodiscard]] constexpr AutoUsage ComputeUsage(const Ranges& ranges) noexcept {
	AutoUsage usage {};
	for (const auto& r: ranges) {
		if (r.auto_promoted && r.active && !r.refused && !r.slot_free && r.end > r.start) {
			++usage.count;
			usage.bytes += (r.end - r.start);
		}
	}
	return usage;
}

template <typename Range>
constexpr void MarkSlotFree(Range& r) noexcept {
	r.start         = 0;
	r.end           = 0;
	r.active        = false;
	r.refused       = true;
	r.auto_promoted = true;
	r.slot_free     = true;
	r.last_use_tick = 0;
	r.refused_tick  = 0;
	r.refused_grow  = false;
	r.from_oversize = false;
	r.grow_count    = 0;
}

template <typename Ranges>
[[nodiscard]] constexpr bool HasBlockingOverlap(const Ranges& ranges, uint64_t start, uint64_t end) noexcept {
	for (const auto& r: ranges) {
		if (!r.slot_free && start < r.end && r.start < end) return true;
	}
	return false;
}

template <typename Ranges>
[[nodiscard]] constexpr size_t FindFreeSlot(const Ranges& ranges) noexcept {
	for (size_t i = 0; i < ranges.size(); ++i) {
		if (ranges[i].slot_free) return i;
	}
	return kNpos;
}

template <typename Range>
[[nodiscard]] constexpr bool IsRefusedExpired(const Range& r, uint64_t now_tick) noexcept {
	return r.auto_promoted && r.refused && !r.refused_grow && !r.slot_free && !r.active &&
	       now_tick >= r.refused_tick && (now_tick - r.refused_tick) >= kRefusedCooldownTicks;
}

template <typename Candidate>
[[nodiscard]] constexpr bool CanPromoteOversizeCandidate(const Candidate& c) noexcept {
	if (!c.from_oversize) return true;
	if (c.end <= c.start || c.hot_frames == 0u) return false;
	if (c.gpu_write_frames > c.hot_frames) return false;
	const uint64_t size = c.end - c.start;
	// Guard overflow on size * hot_frames
	constexpr uint64_t kMaxU64  = std::numeric_limits<uint64_t>::max();
	const uint64_t     required = (size > kMaxU64 / c.hot_frames) ? kMaxU64 : ((size * c.hot_frames) / kOversizePromoteDensityDiv);
	return c.uploaded_bytes >= required;
}

template <typename Ranges>
[[nodiscard]] constexpr size_t FindEvictableVictim(const Ranges& ranges, uint64_t now_tick) noexcept {
	size_t   best      = kNpos;
	uint64_t best_tick = 0;
	uint64_t best_size = 0;
	for (size_t i = 0; i < ranges.size(); ++i) {
		const auto& r = ranges[i];
		if (!r.auto_promoted || !r.active || r.refused || r.slot_free || r.end <= r.start) continue;
		if (now_tick < r.last_use_tick || (now_tick - r.last_use_tick) < kEvictIdleTicks) continue;
		const uint64_t sz = r.end - r.start;
		if (best == kNpos || r.last_use_tick < best_tick || (r.last_use_tick == best_tick && sz > best_size)) {
			best      = i;
			best_tick = r.last_use_tick;
			best_size = sz;
		}
	}
	return best;
}

[[nodiscard]] constexpr bool CanAcceptAutoGrow(uint64_t current_auto_bytes, uint64_t old_size,
                                               uint64_t new_size) noexcept {
	if (new_size > kMaxGrowBytes) return false;
	if (new_size <= old_size) return true;
	const uint64_t delta = new_size - old_size;
	return current_auto_bytes <= kMaxTotalBytes && delta <= (kMaxTotalBytes - current_auto_bytes);
}

[[nodiscard]] constexpr bool IsAutoGrowCapped(uint64_t old_start, uint64_t new_start, uint8_t grow_count) noexcept {
	// Any leftward grow indicates a suballocator / sliding ring rather than a fixed-base buffer.
	return (static_cast<unsigned>(new_start < old_start) | static_cast<unsigned>(grow_count >= kMaxAutoGrows)) != 0u;
}

[[nodiscard]] constexpr bool NeedsQuotaRoom(const AutoUsage& usage, uint64_t candidate_size) noexcept {
	return usage.count >= kMaxRanges || usage.bytes > kMaxTotalBytes ||
	       candidate_size > (kMaxTotalBytes - usage.bytes);
}

template <typename Range>
[[nodiscard]] constexpr UnmapAction ClassifyUnmap(const Range& r, uint64_t vaddr, uint64_t end) noexcept {
	if (r.slot_free || !(vaddr < r.end && r.start < end)) return UnmapAction::None;
	if (!r.auto_promoted) return r.active ? UnmapAction::DeactivateManual : UnmapAction::None;
	if (!r.active) return UnmapAction::RetireAutoSlotOnly;
	if (vaddr <= r.start && end >= r.end) return UnmapAction::RetireAutoDeactivateFull;
	return UnmapAction::RetireAutoDeactivatePartial;
}

struct UploadWindow {
	uint64_t start          = 0;
	uint64_t end            = 0;
	uint64_t total_uploaded = 0;
	bool     valid          = false;
	bool     from_oversize  = false;
};

template <typename Copies>
[[nodiscard]] constexpr UploadWindow ResolveUploadWindow(uint64_t buf_addr, uint64_t buf_size, const Copies& copies,
                                                         uint64_t page_size) noexcept {
	if (buf_size < kMinBufBytes || copies.empty() || page_size == 0u || (page_size & (page_size - 1u)) != 0u) {
		return {};
	}
	constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
	if (buf_addr > kMaxU64 - buf_size) return {};
	const uint64_t mask = page_size - 1u;
	auto align_down = [mask](uint64_t v) noexcept -> uint64_t { return v & ~mask; };
	auto align_up   = [mask](uint64_t v, uint64_t& out) noexcept -> bool {
		if (v > kMaxU64 - mask) return false;
		out = (v + mask) & ~mask;
		return true;
	};
	uint64_t total_uploaded = 0;
	uint64_t min_dst        = kMaxU64;
	uint64_t max_end        = 0;
	for (const auto& c: copies) {
		if (c.size == 0u) continue;
		total_uploaded = (kMaxU64 - total_uploaded < c.size) ? kMaxU64 : (total_uploaded + c.size);
		if (c.dstOffset < buf_size) {
			const uint64_t c_end = (c.size > buf_size - c.dstOffset) ? buf_size : (c.dstOffset + c.size);
			if (c.dstOffset < min_dst) min_dst = c.dstOffset;
			if (c_end > max_end) max_end = c_end;
		}
	}
	if (total_uploaded < kMinUploadBytes) return {};
	if (buf_size <= kMaxBufBytes) {
		const uint64_t start = align_down(buf_addr);
		uint64_t       end   = 0;
		if (!align_up(buf_addr + buf_size, end)) return {};
		if (end <= start || (end - start) > kMaxBufBytes) return {};
		return UploadWindow {start, end, total_uploaded, true, false};
	}
	if (min_dst >= max_end) return {};
	const uint64_t start = align_down(buf_addr + min_dst);
	uint64_t       end   = 0;
	if (!align_up(buf_addr + max_end, end)) return {};
	if (end <= start) return {};
	const uint64_t span = end - start;
	if (span > kMaxBufBytes) return {};
	if (total_uploaded < (span / kOversizeMinDensityDiv)) return {};
	return UploadWindow {start, end, total_uploaded, true, true};
}

template <typename Candidates, typename Ranges>
constexpr bool RecordUploadCandidate(Candidates& candidates, const Ranges& ranges, const UploadWindow& window,
                                     uint64_t gc_tick) noexcept {
	if (!window.valid || window.end <= window.start || candidates.empty()) return false;
	if (HasBlockingOverlap(ranges, window.start, window.end)) return false;
	using CandidateT    = std::remove_reference_t<decltype(candidates[0])>;
	CandidateT* match   = nullptr;
	CandidateT* empty   = nullptr;
	CandidateT* oldest  = &candidates[0];
	uint64_t    m_start = window.start;
	uint64_t    m_end   = window.end;
	for (auto& c: candidates) {
		if (c.end == 0u) {
			if (empty == nullptr) empty = &c;
			continue;
		}
		if (c.start == window.start && c.end == window.end) {
			match   = &c;
			m_start = c.start;
			m_end   = c.end;
			break;
		}
		if (window.from_oversize && c.from_oversize &&
		    (window.start == c.start || (window.start >= c.start && window.end <= c.end))) {
			const uint64_t cand_start = std::min(c.start, window.start);
			const uint64_t cand_end   = std::max(c.end, window.end);
			if ((cand_end - cand_start) <= kMaxBufBytes && !HasBlockingOverlap(ranges, cand_start, cand_end)) {
				if (match == nullptr) {
					match   = &c;
					m_start = cand_start;
					m_end   = cand_end;
				}
			}
		}
		if (c.last_gc_tick < oldest->last_gc_tick) oldest = &c;
	}
	if (match == nullptr) {
		if ((window.end - window.start) < kMinBufBytes) return false;
		match                = empty != nullptr ? empty : oldest;
		*match               = CandidateT {};
		match->start         = window.start;
		match->end           = window.end;
		match->from_oversize = window.from_oversize;
	} else {
		match->from_oversize = match->from_oversize || window.from_oversize;
		if (window.from_oversize) {
			match->start = m_start;
			match->end   = m_end;
		}
	}
	constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
	match->uploaded_bytes =
	    (kMaxU64 - match->uploaded_bytes < window.total_uploaded) ? kMaxU64 : (match->uploaded_bytes + window.total_uploaded);
	if (match->hot_frames == 0u || match->last_gc_tick != gc_tick) {
		match->hot_frames++;
		match->last_gc_tick = gc_tick;
	}
	return true;
}

constexpr uint32_t kDefaultPreSyncRatio = 24u;

struct PreSyncSplitConfig {
	uint32_t ratio_thresh  = kDefaultPreSyncRatio; // 0 = disabled; 1..1024 = block when outside >= ratio_thresh * cand_size
	uint64_t min_mod_bytes = 0u; // 0 = fast tracker bool only; >0 = require exact outside_gpu_mod >= min_mod_bytes
};

[[nodiscard]] constexpr bool PreSyncOutsideMeetsRatio(uint64_t cand_size, uint64_t outside_bytes,
                                                      uint32_t ratio_thresh) noexcept {
	if (ratio_thresh == 0u || cand_size == 0u) return false;
	constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
	if (cand_size > kMaxU64 / static_cast<uint64_t>(ratio_thresh)) return false;
	return outside_bytes >= static_cast<uint64_t>(ratio_thresh) * cand_size;
}

[[nodiscard]] constexpr bool ShouldRejectPreSyncSplit(uint64_t cand_size, uint64_t outside_bytes,
                                                      bool tracker_outside_gpu_mod, uint64_t exact_outside_gpu_mod,
                                                      const PreSyncSplitConfig& cfg) noexcept {
	if (!PreSyncOutsideMeetsRatio(cand_size, outside_bytes, cfg.ratio_thresh)) return false;
	if (!tracker_outside_gpu_mod) return false;
	if (cfg.min_mod_bytes > 0u) return exact_outside_gpu_mod >= cfg.min_mod_bytes;
	return true;
}

} // namespace Libs::Graphics::DirectAuto

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_DIRECTAUTOPOLICY_H_
