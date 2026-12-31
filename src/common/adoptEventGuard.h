// Copyright 2026 KytyPS5-Yotei research (GPL-2.0-only).
// ADOPT PURE EVENT GUARD: minimal event-driven FAST/GUARDED state machine for FastVerifyLoggedReads.
// Zero per-read work, zero bloom, zero min/max, zero ReadLog scanning in FAST state.
// Off by default (KYTY_ADOPT_EVENT_GUARD=0) -> exact stock R5 behavior.
//
// Finalization fix (2026-12-21):
// - Hot path (HotState / BeginResolveEpoch / IsGuarded / CanFastAdopt) remains 100% lock-free:
//   one acquire load of m_hot_state + bit/epoch check.
// - All cold transitions (Reset, EnterMutation, LeaveMutation, Trip, OnFramePresented state update)
//   are serialized by a single leaf mutex (m_transition_mutex) with zero external calls, zero NowQpc(),
//   and zero fprintf() under the lock. This closes the OnFramePresented vs Trip/EnterMutation race
//   where a stale settle_until could clear a freshly published GUARDED bit.
// - Both TripLocked and LeaveMutation advance the epoch so operations resolved before any event or
//   during an active mutation are rejected even after returning to FAST.
// - Continuing buffer/bindless bursts re-trip on every multiple of burst (count % burst == 0).
#ifndef EMULATOR_SRC_COMMON_ADOPTEVENTGUARD_H_
#define EMULATOR_SRC_COMMON_ADOPTEVENTGUARD_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#include "common/timer.h"
#endif

namespace Common::AdoptEventGuard {

[[nodiscard]] inline uint64_t NowQpc() noexcept {
#if defined(_WIN32)
	return Common::Timer::QueryPerformanceCounter();
#else
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	        .count());
#endif
}

enum class TripReason : uint8_t {
	Startup = 0,
	VmMapChange,
	DirectRangeChanged,
	StageFClamped,
	AheadRefused,
	BufferBurst,
	BindlessBurst,
	FlipRateChanged,
	Count,
};

enum class BlockReason : uint8_t {
	None = 0,
	PhaseGuarded,
	EpochMismatch,
	Count,
};

[[nodiscard]] inline constexpr const char* TripName(TripReason r) noexcept {
	switch (r) {
		case TripReason::Startup: return "startup";
		case TripReason::VmMapChange: return "vm_map";
		case TripReason::DirectRangeChanged: return "direct_range";
		case TripReason::StageFClamped: return "stagef_clamped";
		case TripReason::AheadRefused: return "ahead_refused";
		case TripReason::BufferBurst: return "buf_burst";
		case TripReason::BindlessBurst: return "bindless_burst";
		case TripReason::FlipRateChanged: return "flip_rate";
		case TripReason::Count: break;
	}
	return "unknown";
}

struct Config {
	bool causes = false, registry = false;
	bool     enabled              = false; // KYTY_ADOPT_EVENT_GUARD=1
	bool     check                = false; // KYTY_ADOPT_EVENT_GUARD_CHECK=1 (Shadow oracle; auto-enables stats)
	bool     stats                = false; // KYTY_ADOPT_EVENT_GUARD_STATS=1
	uint32_t settle_frames        = 30;    // KYTY_ADOPT_EVENT_GUARD_SETTLE [1..600] (long guard: DirectRange, StageF, Ahead, Bindless, FlipRate)
	uint32_t stream_settle_frames = 0;     // KYTY_ADOPT_EVENT_GUARD_STREAM_SETTLE [1..600] (0 => use settle_frames; short guard: VmMapChange, BufferBurst)
	uint32_t buf_burst            = 16;    // KYTY_ADOPT_EVENT_GUARD_BUF_BURST [0..4096]
	uint32_t bindless_burst       = 32;    // KYTY_ADOPT_EVENT_GUARD_BINDLESS_BURST [0..4096]
};

namespace detail {

[[nodiscard]] inline bool ParseBool(const char* text, bool fallback) noexcept {
	if (text == nullptr || text[0] == '\0') return fallback;
	if (std::strcmp(text, "0") == 0 || std::strcmp(text, "false") == 0 || std::strcmp(text, "off") == 0) {
		return false;
	}
	if (std::strcmp(text, "1") == 0 || std::strcmp(text, "true") == 0 || std::strcmp(text, "on") == 0) {
		return true;
	}
	return fallback;
}

[[nodiscard]] inline uint32_t ParseU32Clamped(const char* text, uint32_t fallback, uint32_t lo, uint32_t hi) noexcept {
	if (text == nullptr || text[0] == '\0') return fallback;
	char*               end = nullptr;
	const unsigned long v   = std::strtoul(text, &end, 10);
	if (end == text || *end != '\0') return fallback;
	return static_cast<uint32_t>(std::clamp<unsigned long>(v, lo, hi));
}

} // namespace detail

template <typename GetEnvFn>
[[nodiscard]] inline Config ResolveConfig(GetEnvFn&& getenv_fn) noexcept {
	Config cfg {};
	cfg.enabled        = detail::ParseBool(getenv_fn("KYTY_ADOPT_EVENT_GUARD"), false);
	cfg.check          = detail::ParseBool(getenv_fn("KYTY_ADOPT_EVENT_GUARD_CHECK"), false);
	cfg.stats          = detail::ParseBool(getenv_fn("KYTY_ADOPT_EVENT_GUARD_STATS"), cfg.check);
	if (cfg.check) cfg.stats = true;
	cfg.settle_frames        = detail::ParseU32Clamped(getenv_fn("KYTY_ADOPT_EVENT_GUARD_SETTLE"), 30u, 1u, 600u);
	cfg.stream_settle_frames = detail::ParseU32Clamped(getenv_fn("KYTY_ADOPT_EVENT_GUARD_STREAM_SETTLE"), cfg.settle_frames, 1u, 600u);
	cfg.buf_burst            = detail::ParseU32Clamped(getenv_fn("KYTY_ADOPT_EVENT_GUARD_BUF_BURST"), 16u, 0u, 4096u);
	cfg.bindless_burst       = detail::ParseU32Clamped(getenv_fn("KYTY_ADOPT_EVENT_GUARD_BINDLESS_BURST"), 32u, 0u, 4096u);
	cfg.causes = detail::ParseBool(getenv_fn("KYTY_TEST_CAUSES"), false);
	const auto range_flag = getenv_fn("KYTY_TEST_VM_RANGE");
	cfg.registry = cfg.enabled && detail::ParseBool(getenv_fn("KYTY_TEST_REGIONS"), false) &&
	               range_flag && std::strcmp(range_flag,"1")==0;
	return cfg;
}

inline void FormatBanner(const Config& cfg, char* buf, size_t buf_size) noexcept {
	std::snprintf(buf, buf_size,
	              "ADOPT_EVENT_GUARD enabled=%d check=%d stats=%d settle=%u stream_settle=%u buf_burst=%u bindless_burst=%u",
	              cfg.enabled ? 1 : 0, cfg.check ? 1 : 0, cfg.stats ? 1 : 0,
	              cfg.settle_frames, cfg.stream_settle_frames, cfg.buf_burst, cfg.bindless_burst);
}

[[nodiscard]] inline const Config& GetConfig() noexcept {
	static const Config cfg = []() noexcept {
		const Config resolved = ResolveConfig([](const char* name) noexcept { return std::getenv(name); });
		if (resolved.enabled || resolved.check || resolved.stats) {
			char banner[192];
			FormatBanner(resolved, banner, sizeof(banner));
			std::fprintf(stderr, "%s\n", banner);
		}
		if (resolved.causes || resolved.registry)
			std::fprintf(stderr,"MOTION_CONFIG causes=%u registry=%u\n", unsigned(resolved.causes), unsigned(resolved.registry));
		return resolved;
	}();
	return cfg;
}

struct StatsSnapshot {
	uint64_t fast            = 0;
	uint64_t full            = 0;
	uint64_t changed_total   = 0;
	uint64_t changed_guarded = 0;
	uint64_t changed_missed  = 0;
	uint64_t why_phase       = 0;
	uint64_t why_epoch       = 0;
	std::array<uint64_t, static_cast<size_t>(TripReason::Count)> trips {};
};

struct ShadowDecision {
	bool        valid      = false;
	bool        allow_fast = false;
	bool        guarded    = false;
	BlockReason block      = BlockReason::None;
	uint64_t    log_epoch  = 0;
	uint64_t    hot_epoch  = 0;
};

#ifdef KYTY_ADOPT_EVENT_GUARD_TEST_HOOKS
using TestHookFn = void (*)(void* ctx) noexcept;
#endif

class EventGuard final {
public:
	static constexpr uint64_t kGuardedBit   = 1u;
	static constexpr uint32_t kMaxPhaseLogs = 256u;
	static constexpr uint32_t kMaxMissLogs  = 32u;

	[[nodiscard]] static bool CanFastAdopt(uint64_t hot, uint64_t log_epoch) noexcept {
		return (hot & kGuardedBit) == 0u && log_epoch != 0u && log_epoch == (hot >> 1u);
	}

	[[nodiscard]] static BlockReason ClassifyBlock(uint64_t hot, uint64_t log_epoch) noexcept {
		if ((hot & kGuardedBit) != 0u) return BlockReason::PhaseGuarded;
		if (log_epoch == 0u || log_epoch != (hot >> 1u)) return BlockReason::EpochMismatch;
		return BlockReason::None;
	}

	void Reset(uint32_t settle_frames = 30u) noexcept {
		{
			std::scoped_lock lock(m_transition_mutex);
			m_hot_state.store((uint64_t {1} << 1u) | kGuardedBit, std::memory_order_release);
			m_active_mutations = 0u;
			for(auto& x: m_deadline) x.store(0);
			for(auto& x: m_local_deadline) x.store(0);
			for(auto& g: m_groups) g = {};
			for (auto& slot: m_vm) slot.store(0u, std::memory_order_relaxed);
			m_vm_until.store(0u, std::memory_order_relaxed);
			m_settle_until_frame = settle_frames;
			m_current_frame.store(0u, std::memory_order_release);
		}
		m_buf_changes_frame.store(0u, std::memory_order_relaxed);
		m_bindless_unreg_frame.store(0u, std::memory_order_relaxed);
		m_fast.store(0u, std::memory_order_relaxed);
		m_full.store(0u, std::memory_order_relaxed);
		m_changed_total.store(0u, std::memory_order_relaxed);
		m_changed_guarded.store(0u, std::memory_order_relaxed);
		m_changed_missed.store(0u, std::memory_order_relaxed);
		m_why_phase.store(0u, std::memory_order_relaxed);
		m_why_epoch.store(0u, std::memory_order_relaxed);
		for (auto& c: m_trips) c.store(0u, std::memory_order_relaxed);
		m_phase_logs.store(0u, std::memory_order_relaxed);
		m_miss_logs.store(0u, std::memory_order_relaxed);
		m_last_report_ns.store(0, std::memory_order_relaxed);
#ifdef KYTY_ADOPT_EVENT_GUARD_TEST_HOOKS
		m_before_present_lock_hook = nullptr;
		m_before_present_lock_ctx  = nullptr;
#endif
	}

#ifdef KYTY_ADOPT_EVENT_GUARD_TEST_HOOKS
	void SetBeforePresentLockHook(TestHookFn fn, void* ctx) noexcept {
		m_before_present_lock_hook = fn;
		m_before_present_lock_ctx  = ctx;
	}

	[[nodiscard]] uint32_t DebugActiveMutations() const noexcept {
		std::scoped_lock lock(m_transition_mutex);
		return m_active_mutations;
	}

	[[nodiscard]] uint32_t DebugSettleUntilFrame() const noexcept {
		std::scoped_lock lock(m_transition_mutex);
		return m_settle_until_frame;
	}
#endif

	// Single acquire load on the hot path: bit 0 = GUARDED, bits [63:1] = phase epoch.
	[[nodiscard]] uint64_t HotState() const noexcept {
		return m_hot_state.load(std::memory_order_acquire);
	}

	[[nodiscard]] uint64_t BeginResolveEpoch() const noexcept {
		const uint64_t s = m_hot_state.load(std::memory_order_acquire);
		return (s & kGuardedBit) != 0u ? 0u : (s >> 1u);
	}

	[[nodiscard]] bool IsGuarded() const noexcept {
		return (m_hot_state.load(std::memory_order_acquire) & kGuardedBit) != 0u;
	}

	[[nodiscard]] uint32_t CurrentFrame() const noexcept {
		return m_current_frame.load(std::memory_order_relaxed);
	}

	void EnterMutation(TripReason reason, const Config& cfg) noexcept {
		TransitionLog log_ev {};
		{
			std::scoped_lock lock(m_transition_mutex);
			++m_active_mutations;
			log_ev = TripLocked(reason, cfg);
		}
		EmitEnterLog(log_ev);
	}

	[[nodiscard]] static uint32_t SettleForReason(TripReason reason, const Config& cfg) noexcept {
		if (reason == TripReason::VmMapChange || reason == TripReason::BufferBurst) {
			return cfg.stream_settle_frames != 0u ? cfg.stream_settle_frames : cfg.settle_frames;
		}
		return cfg.settle_frames;
	}

	void LeaveMutation(TripReason reason, const Config& cfg) noexcept {
		std::scoped_lock lock(m_transition_mutex);
		if (m_active_mutations > 0u) {
			--m_active_mutations;
			const uint32_t frame  = m_current_frame.load(std::memory_order_relaxed);
			const uint32_t target = ComputeSettleTarget(frame, SettleForReason(reason, cfg));
			if (target > m_settle_until_frame) m_settle_until_frame = target;
			if (cfg.causes) m_deadline[static_cast<size_t>(reason)].store(target,std::memory_order_relaxed);
			// Advance epoch while keeping GUARDED so any Resolve started inside the mutation
			// cannot satisfy CanFastAdopt even after the settle window later expires.
			const uint64_t prev = m_hot_state.load(std::memory_order_relaxed);
			const uint64_t next = AdvanceEpochLocked(prev) | kGuardedBit;
			m_hot_state.store(next, std::memory_order_release);
		}
	}

	void LeaveMutation(const Config& cfg) noexcept {
		LeaveMutation(TripReason::DirectRangeChanged, cfg);
	}

	void Trip(TripReason reason, const Config& cfg) noexcept {
		TransitionLog log_ev {};
		{
			std::scoped_lock lock(m_transition_mutex);
			log_ev = TripLocked(reason, cfg);
		}
		EmitEnterLog(log_ev);
	}

	// Отдельный срок для страниц VM. Любой сигнал помимо этой конкретной
	// записи оставляет глобальный запрет. Коллизии только расширяют проверку.
	struct VmToken { uint64_t hot = 0; uint32_t until = 0, frame = 0, vm = 0; };
	[[nodiscard]] VmToken CaptureVm() noexcept {
		std::scoped_lock lock(m_transition_mutex);
		const auto frame = CurrentFrame();
		if (m_active_mutations || !frame) return {};
		return {HotState(), m_settle_until_frame, frame, m_deadline[1].load(std::memory_order_relaxed)};
	}
	bool LocalizeVm(VmToken v, uint64_t addr, uint64_t size) noexcept {
		if (!v.hot || !addr || !size || size > (64ull << 20u) || size > UINT64_MAX - addr) return false;
		std::scoped_lock lock(m_transition_mutex);
		const auto now = HotState();
		if (m_active_mutations || CurrentFrame() != v.frame || !(now & kGuardedBit) ||
		    (now >> 1u) != (v.hot >> 1u) + 2u) return false;
		const auto until = m_settle_until_frame;
		for (auto page = addr >> 20u; page <= ((addr + size - 1u) >> 20u); ++page) {
			auto& slot = m_vm[page & 65535u];
			if (slot.load(std::memory_order_relaxed) < until) slot.store(until, std::memory_order_relaxed);
		}
		if (m_vm_until.load(std::memory_order_relaxed) < until) m_vm_until.store(until, std::memory_order_relaxed);
		m_settle_until_frame = v.until;
		m_deadline[1].store(v.vm, std::memory_order_relaxed);
		m_hot_state.store(AdvanceEpochLocked(now) | (v.hot & kGuardedBit), std::memory_order_release);
		return true;
	}
	template<class Entries> [[nodiscard]] bool OutsideVm(uint64_t hot, const Entries& entries) const noexcept {
		const auto f = CurrentFrame();
		if (f >= m_vm_until.load(std::memory_order_relaxed)) return true;
		for (const auto& e: entries) {
			if (!e.ok || !e.address || !e.size || e.size > 4096 || e.size > UINT64_MAX - e.address) return false;
			const auto p = e.address >> 20u, q = (e.address + e.size - 1u) >> 20u;
			if (m_vm[p & 65535u].load(std::memory_order_relaxed) > f ||
			    (p != q && m_vm[q & 65535u].load(std::memory_order_relaxed) > f)) return false;
		}
		return hot == HotState();
	}

	// Внутри кадра учитываем все диапазоны до порога и последующие события.
	// Неизвестный адрес либо активный переход возвращают обычный полный режим.
	void RegistryRange(const Config& cfg, bool image, uint64_t address, uint64_t size, bool known) noexcept {
		const auto threshold = image ? cfg.bindless_burst : cfg.buf_burst;
		if (!threshold) return;
		const auto reason = image ? TripReason::BindlessBurst : TripReason::BufferBurst;
		std::scoped_lock lock(m_transition_mutex);
		const auto frame = CurrentFrame();
		auto& group = m_groups[image ? 1 : 0];
		if (group.frame != frame) {
			group.frame = frame;
			group.n = 0;
			group.bad = false;
		}
		if (!known || !frame || !address || !size || size > (64ull << 20u) || size > UINT64_MAX - address ||
		    m_active_mutations || threshold > group.spans.size()) group.bad = true;
		if (!group.bad && group.n < threshold) group.spans[group.n] = {address, size};
		++group.n;
		if (group.n < threshold) return;
		if (group.bad) {
			(void)TripLocked(reason, cfg);
			return;
		}
		const auto target = ComputeSettleTarget(frame, SettleForReason(reason, cfg));
		auto mark = [&](uint64_t a, uint64_t bytes) {
			for (auto p = a >> 20u; p <= ((a + bytes - 1) >> 20u); ++p) {
				auto& page = m_vm[p & 65535u];
				if (page.load(std::memory_order_relaxed) < target) page.store(target, std::memory_order_relaxed);
			}
		};
		if (group.n == threshold) {
			for (uint32_t i = 0; i < threshold; ++i) mark(group.spans[i].address, group.spans[i].size);
		} else mark(address, size);
		if (m_vm_until.load(std::memory_order_relaxed) < target) m_vm_until.store(target, std::memory_order_relaxed);
		if (cfg.causes) m_local_deadline[image ? 1 : 0].store(target, std::memory_order_relaxed);
		const auto prev = m_hot_state.load(std::memory_order_relaxed);
		m_hot_state.store(AdvanceEpochLocked(prev) | (prev & kGuardedBit), std::memory_order_release);
	}
	uint32_t Why(uint32_t f) const noexcept {
		uint32_t mask = 0;
		for (unsigned i=0; i<m_deadline.size(); ++i)
			if (m_deadline[i].load(std::memory_order_relaxed) > f) mask |= 1u << i;
		for (unsigned i=0; i<2; ++i)
			if (m_local_deadline[i].load(std::memory_order_relaxed) > f) mask |= 256u << i;
		return mask;
	}
	void OnBufferRegistryChange(const Config& cfg) noexcept {
		if (cfg.buf_burst == 0u) return;
		const uint32_t count = m_buf_changes_frame.fetch_add(1u, std::memory_order_relaxed) + 1u;
		if ((count % cfg.buf_burst) == 0u) {
			Trip(TripReason::BufferBurst, cfg);
		}
	}

	void OnBindlessUnregistered(const Config& cfg) noexcept {
		if (cfg.bindless_burst == 0u) return;
		const uint32_t count = m_bindless_unreg_frame.fetch_add(1u, std::memory_order_relaxed) + 1u;
		if ((count % cfg.bindless_burst) == 0u) {
			Trip(TripReason::BindlessBurst, cfg);
		}
	}

	void OnFramePresented(uint32_t frame, const Config& cfg) noexcept {
		m_buf_changes_frame.store(0u, std::memory_order_relaxed);
		m_bindless_unreg_frame.store(0u, std::memory_order_relaxed);

#ifdef KYTY_ADOPT_EVENT_GUARD_TEST_HOOKS
		if (m_before_present_lock_hook != nullptr) {
			m_before_present_lock_hook(m_before_present_lock_ctx);
		}
#endif

		bool     left_guard = false;
		uint64_t left_epoch = 0;
		{
			std::scoped_lock lock(m_transition_mutex);
			m_current_frame.store(frame, std::memory_order_release);
			if (m_settle_until_frame == 0u) {
				m_settle_until_frame = cfg.settle_frames;
			}
			const uint64_t cur = m_hot_state.load(std::memory_order_relaxed);
			if (frame != 0u && (cur & kGuardedBit) != 0u && m_active_mutations == 0u && frame >= m_settle_until_frame) {
				const uint64_t next = cur & ~kGuardedBit;
				m_hot_state.store(next, std::memory_order_release);
				left_guard = true;
				left_epoch = next >> 1u;
			}
		}

		if (left_guard && m_phase_logs.fetch_add(1u, std::memory_order_relaxed) < kMaxPhaseLogs) {
			std::fprintf(stderr, "EVENT_GUARD LEAVE qpc=%llu frame=%u epoch=%llu\n",
			             static_cast<unsigned long long>(NowQpc()), frame,
			             static_cast<unsigned long long>(left_epoch));
		}
		if (cfg.stats) {
			MaybeReport(frame, cfg);
		}
	}

	void RecordNonShadowDecision(bool allow_fast, uint64_t hot, uint64_t log_epoch) noexcept {
		if (allow_fast) {
			m_fast.fetch_add(1u, std::memory_order_relaxed);
		} else {
			m_full.fetch_add(1u, std::memory_order_relaxed);
			const BlockReason b = ClassifyBlock(hot, log_epoch);
			if (b == BlockReason::PhaseGuarded) {
				m_why_phase.fetch_add(1u, std::memory_order_relaxed);
			} else {
				m_why_epoch.fetch_add(1u, std::memory_order_relaxed);
			}
		}
	}

	void NoteDecisionAndOutcome(bool allow_fast, BlockReason block, bool real_unchanged, size_t entries,
	                            size_t changed_idx, uint64_t changed_addr, uint32_t changed_size,
	                            uint32_t changed_kind, uint32_t frame, uint64_t cur_epoch, uint64_t log_epoch,
	                            const Config& cfg) noexcept {
		if (allow_fast) {
			m_fast.fetch_add(1u, std::memory_order_relaxed);
		} else {
			m_full.fetch_add(1u, std::memory_order_relaxed);
			if (block == BlockReason::PhaseGuarded) {
				m_why_phase.fetch_add(1u, std::memory_order_relaxed);
			} else if (block == BlockReason::EpochMismatch) {
				m_why_epoch.fetch_add(1u, std::memory_order_relaxed);
			}
		}
		if (!real_unchanged) {
			m_changed_total.fetch_add(1u, std::memory_order_relaxed);
			if (allow_fast) {
				m_changed_missed.fetch_add(1u, std::memory_order_relaxed);
				if (cfg.stats && m_miss_logs.fetch_add(1u, std::memory_order_relaxed) < kMaxMissLogs) {
					std::fprintf(stderr,
					             "EVENT_GUARD_MISSED_CHANGED qpc=%llu frame=%u epoch=%llu log_epoch=%llu "
					             "entries=%zu changed_idx=%zu addr=0x%llx size=%u kind=%u\n",
					             static_cast<unsigned long long>(NowQpc()), frame,
					             static_cast<unsigned long long>(cur_epoch),
					             static_cast<unsigned long long>(log_epoch), entries, changed_idx,
					             static_cast<unsigned long long>(changed_addr), changed_size, changed_kind);
				}
			} else {
				m_changed_guarded.fetch_add(1u, std::memory_order_relaxed);
			}
		}
	}

	[[nodiscard]] StatsSnapshot Snapshot() const noexcept {
		StatsSnapshot s {};
		s.fast            = m_fast.load(std::memory_order_relaxed);
		s.full            = m_full.load(std::memory_order_relaxed);
		s.changed_total   = m_changed_total.load(std::memory_order_relaxed);
		s.changed_guarded = m_changed_guarded.load(std::memory_order_relaxed);
		s.changed_missed  = m_changed_missed.load(std::memory_order_relaxed);
		s.why_phase       = m_why_phase.load(std::memory_order_relaxed);
		s.why_epoch       = m_why_epoch.load(std::memory_order_relaxed);
		for (size_t i = 0; i < s.trips.size(); ++i) s.trips[i] = m_trips[i].load(std::memory_order_relaxed);
		return s;
	}

	void MaybeReport(uint32_t frame, const Config& cfg) noexcept {
		if (!cfg.stats) return;
		const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
		                           std::chrono::steady_clock::now().time_since_epoch())
		                           .count();
		int64_t prev_ns = m_last_report_ns.load(std::memory_order_relaxed);
		if (prev_ns == 0) {
			m_last_report_ns.compare_exchange_strong(prev_ns, now_ns, std::memory_order_relaxed);
			return;
		}
		if (now_ns - prev_ns < 5'000'000'000LL) return;
		if (!m_last_report_ns.compare_exchange_strong(prev_ns, now_ns, std::memory_order_relaxed)) return;

		const uint64_t fast    = m_fast.exchange(0u, std::memory_order_relaxed);
		const uint64_t full    = m_full.exchange(0u, std::memory_order_relaxed);
		const uint64_t ch_tot  = m_changed_total.exchange(0u, std::memory_order_relaxed);
		const uint64_t ch_grd  = m_changed_guarded.exchange(0u, std::memory_order_relaxed);
		const uint64_t ch_miss = m_changed_missed.exchange(0u, std::memory_order_relaxed);
		const uint64_t w_ph    = m_why_phase.exchange(0u, std::memory_order_relaxed);
		const uint64_t w_ep    = m_why_epoch.exchange(0u, std::memory_order_relaxed);
		std::array<uint64_t, static_cast<size_t>(TripReason::Count)> trg {};
		for (size_t i = 0; i < trg.size(); ++i) trg[i] = m_trips[i].exchange(0u, std::memory_order_relaxed);
		const uint64_t total = fast + full;
		const double   pct   = total != 0u ? (100.0 * static_cast<double>(fast) / static_cast<double>(total)) : 0.0;
		const auto     u     = [](uint64_t x) { return static_cast<unsigned long long>(x); };
		std::fprintf(stderr,
		             "PERF event_guard qpc=%llu frame=%u check=%d guard=%d fast=%llu(%.1f%%) full=%llu "
		             "changed[tot=%llu guarded=%llu missed=%llu] "
		             "why[phase=%llu epoch=%llu] "
		             "trig[vm=%llu dir=%llu clamp=%llu ref=%llu buf=%llu bl=%llu flip=%llu]\n",
		             u(NowQpc()), frame, cfg.check ? 1 : 0, IsGuarded() ? 1 : 0,
		             u(fast), pct, u(full),
		             u(ch_tot), u(ch_grd), u(ch_miss),
		             u(w_ph), u(w_ep),
		             u(trg[static_cast<size_t>(TripReason::VmMapChange)]),
		             u(trg[static_cast<size_t>(TripReason::DirectRangeChanged)]),
		             u(trg[static_cast<size_t>(TripReason::StageFClamped)]),
		             u(trg[static_cast<size_t>(TripReason::AheadRefused)]),
		             u(trg[static_cast<size_t>(TripReason::BufferBurst)]),
		             u(trg[static_cast<size_t>(TripReason::BindlessBurst)]),
		             u(trg[static_cast<size_t>(TripReason::FlipRateChanged)]));
	}

private:
	struct TransitionLog {
		bool       entered      = false;
		TripReason reason       = TripReason::Startup;
		uint32_t   frame        = 0;
		uint32_t   settle_until = 0;
		uint64_t   epoch        = 0;
	};

	[[nodiscard]] static uint32_t ComputeSettleTarget(uint32_t frame, uint32_t settle_frames) noexcept {
		return static_cast<uint32_t>(
		    std::min<uint64_t>(uint64_t {frame} + settle_frames, UINT32_MAX - 1u));
	}

	[[nodiscard]] static uint64_t AdvanceEpochLocked(uint64_t prev) noexcept {
		uint64_t next_epoch = (prev >> 1u) + 1u;
		if (next_epoch == 0u) next_epoch = 1u; // avoid zero sentinel on hypothetical 63-bit wrap
		return next_epoch << 1u;
	}

	// Caller holds m_transition_mutex. No external calls, no clock reads, no I/O.
	[[nodiscard]] TransitionLog TripLocked(TripReason reason, const Config& cfg) noexcept {
		const uint64_t prev = m_hot_state.load(std::memory_order_relaxed);
		const uint64_t next = AdvanceEpochLocked(prev) | kGuardedBit;
		m_hot_state.store(next, std::memory_order_release);

		const uint32_t frame  = m_current_frame.load(std::memory_order_relaxed);
		const uint32_t target = ComputeSettleTarget(frame, SettleForReason(reason, cfg));
		if (target > m_settle_until_frame) m_settle_until_frame = target;

		if (cfg.causes) m_deadline[static_cast<size_t>(reason)].store(target, std::memory_order_relaxed);
		if (cfg.stats) {
			m_trips[static_cast<size_t>(reason)].fetch_add(1u, std::memory_order_relaxed);
		}

		TransitionLog ev {};
		if ((prev & kGuardedBit) == 0u) {
			ev.entered      = true;
			ev.reason       = reason;
			ev.frame        = frame;
			ev.settle_until = m_settle_until_frame;
			ev.epoch        = next >> 1u;
		}
		return ev;
	}

	void EmitEnterLog(const TransitionLog& ev) noexcept {
		if (!ev.entered) return;
		if (m_phase_logs.fetch_add(1u, std::memory_order_relaxed) < kMaxPhaseLogs) {
			std::fprintf(stderr, "EVENT_GUARD ENTER qpc=%llu frame=%u epoch=%llu reason=%s settle_until=%u\n",
			             static_cast<unsigned long long>(NowQpc()), ev.frame,
			             static_cast<unsigned long long>(ev.epoch), TripName(ev.reason), ev.settle_until);
		}
	}

	// Hot read-mostly cache line: single acquire load on AdoptReads fast path.
	alignas(64) std::atomic<uint64_t> m_hot_state {(uint64_t {1} << 1u) | kGuardedBit};

	// Cold transition control state protected by m_transition_mutex (never touched on FAST hot path).
	alignas(64) mutable std::mutex m_transition_mutex;
	uint32_t m_active_mutations   = 0;
	uint32_t m_settle_until_frame = 0;

	struct Group {
		struct Span { uint64_t address, size; };
		std::array<Span,64> spans {};
		uint32_t frame = 0, n = 0;
		bool bad = false;
	};
	Group m_groups[2] {};
	std::array<std::atomic<uint32_t>,static_cast<size_t>(TripReason::Count)> m_deadline {};
	std::array<std::atomic<uint32_t>,2> m_local_deadline {};
	alignas(64) std::array<std::atomic<uint32_t>, 65536> m_vm {};
	std::atomic<uint32_t> m_vm_until {0};
	std::atomic<uint32_t> m_current_frame {0};
	std::atomic<uint32_t> m_buf_changes_frame {0};
	std::atomic<uint32_t> m_bindless_unreg_frame {0};

#ifdef KYTY_ADOPT_EVENT_GUARD_TEST_HOOKS
	TestHookFn m_before_present_lock_hook = nullptr;
	void*      m_before_present_lock_ctx  = nullptr;
#endif

	std::atomic<uint64_t> m_fast {0};
	std::atomic<uint64_t> m_full {0};
	std::atomic<uint64_t> m_changed_total {0};
	std::atomic<uint64_t> m_changed_guarded {0};
	std::atomic<uint64_t> m_changed_missed {0};
	std::atomic<uint64_t> m_why_phase {0};
	std::atomic<uint64_t> m_why_epoch {0};
	std::array<std::atomic<uint64_t>, static_cast<size_t>(TripReason::Count)> m_trips {};
	std::atomic<uint32_t> m_phase_logs {0};
	std::atomic<uint32_t> m_miss_logs {0};
	std::atomic<int64_t>  m_last_report_ns {0};
};

[[nodiscard]] inline EventGuard& Global() noexcept {
	static EventGuard instance;
	return instance;
}

[[nodiscard]] inline ShadowDecision& ShadowSlot() noexcept {
	thread_local ShadowDecision slot;
	return slot;
}

[[nodiscard]] inline uint64_t BeginResolveEpoch() noexcept {
	const auto& cfg = GetConfig();
	if (!cfg.enabled) return 0u;
	return Global().BeginResolveEpoch();
}

inline void OnVmMutationEnter() noexcept {
	const auto& cfg = GetConfig();
	if (!cfg.enabled) return;
	Global().EnterMutation(TripReason::VmMapChange, cfg);
}

inline void OnVmMutationLeave() noexcept {
	const auto& cfg = GetConfig();
	if (!cfg.enabled) return;
	Global().LeaveMutation(TripReason::VmMapChange, cfg);
}

inline void OnDirectMutationEnter() noexcept {
	const auto& cfg = GetConfig();
	if (!cfg.enabled) return;
	Global().EnterMutation(TripReason::DirectRangeChanged, cfg);
}

inline void OnDirectMutationLeave() noexcept {
	const auto& cfg = GetConfig();
	if (!cfg.enabled) return;
	Global().LeaveMutation(TripReason::DirectRangeChanged, cfg);
}

inline void Trip(TripReason reason) noexcept {
	const auto& cfg = GetConfig();
	if (!cfg.enabled) return;
	Global().Trip(reason, cfg);
}

inline void OnBufferRegistryChange() noexcept {
	const auto& cfg = GetConfig();
	if (!cfg.enabled) return;
	Global().OnBufferRegistryChange(cfg);
}

inline void OnBindlessUnregistered() noexcept {
	const auto& cfg = GetConfig();
	if (!cfg.enabled) return;
	Global().OnBindlessUnregistered(cfg);
}

inline void OnFramePresented(uint32_t frame) noexcept {
	const auto& cfg = GetConfig();
	if (!cfg.enabled) return;
	Global().OnFramePresented(frame, cfg);
}

inline void NoteShadowResult(const ShadowDecision& decision, bool real_unchanged, size_t entries,
                             size_t changed_idx, uint64_t changed_addr, uint32_t changed_size,
                             uint32_t changed_kind, uint64_t log_epoch) noexcept {
	const auto& cfg = GetConfig();
	if (!cfg.enabled || !cfg.check || !decision.valid) return;
	const uint64_t ep = decision.log_epoch != 0u ? decision.log_epoch : log_epoch;
	Global().NoteDecisionAndOutcome(decision.allow_fast, decision.block, real_unchanged, entries, changed_idx,
	                                changed_addr, changed_size, changed_kind, Global().CurrentFrame(),
	                                decision.hot_epoch, ep, cfg);
}

inline void NoteShadowOutcome(bool real_unchanged, size_t entries, size_t changed_idx, uint64_t changed_addr,
                              uint32_t changed_size, uint32_t changed_kind, uint64_t log_epoch) noexcept {
	const auto& cfg = GetConfig();
	if (!cfg.enabled || !cfg.check) return;
	auto& slot = ShadowSlot();
	if (!slot.valid) return;
	const ShadowDecision decision = slot;
	slot                          = {};
	NoteShadowResult(decision, real_unchanged, entries, changed_idx, changed_addr, changed_size, changed_kind,
	                 log_epoch);
}

} // namespace Common::AdoptEventGuard

#endif // EMULATOR_SRC_COMMON_ADOPTEVENTGUARD_H_
