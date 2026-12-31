// Modified 2026-12-20: M01/M06 EnvBool strict parsing, bounded reuse/clock buffers, write checks, qpc_enqueue (GPL-2.0-only).
#ifndef KYTY_COMMON_R3_DIAGNOSTICS_H
#define KYTY_COMMON_R3_DIAGNOSTICS_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef MemoryBarrier
#define KYTY_R3_UNDEF_MEMORY_BARRIER 1
#endif
#include <windows.h>
#ifdef KYTY_R3_UNDEF_MEMORY_BARRIER
#undef MemoryBarrier
#undef KYTY_R3_UNDEF_MEMORY_BARRIER
#endif
#endif

namespace Loader::GamePatch { void Pf28ReportFinal(unsigned); }
namespace Libs::Graphics::WgR8 { void DumpSummary(); }
namespace VillageWriter {
inline thread_local uint64_t imageWriter=0;
inline thread_local uint32_t imageStage=0;
struct ImageTag {
    uint64_t saved=imageWriter;
    uint32_t prev=imageStage;
    ImageTag(uint64_t hash,uint32_t kind) { imageWriter=hash;imageStage=kind; }
    ~ImageTag(){imageWriter=saved;imageStage=prev;}
};
inline std::atomic_uint events[137]{}, suspends[16384]{};
inline std::atomic_uint64_t qpc[16384]{};
inline void hit(unsigned code) { events[code].fetch_add(1,std::memory_order_relaxed); }
}
namespace Common::R3Diag {

// Shared QPC clock matching PresentMon / Windows WPR / ETW.
inline uint64_t NowQpc() noexcept {
#if defined(_WIN32)
	LARGE_INTEGER li {};
	QueryPerformanceCounter(&li);
	return li.QuadPart > 0 ? static_cast<uint64_t>(li.QuadPart) : 0ull;
#else
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	        .count());
#endif
}

inline uint64_t QpcFrequency() noexcept {
	static const uint64_t freq = []() -> uint64_t {
#if defined(_WIN32)
		LARGE_INTEGER li {};
		QueryPerformanceFrequency(&li);
		return li.QuadPart > 0 ? static_cast<uint64_t>(li.QuadPart) : 10000000ull;
#else
		return 1000000000ull;
#endif
	}();
	return freq;
}

inline bool EnvBool(const char* name) noexcept {
	const char* v = std::getenv(name);
	if (v == nullptr || v[0] == '\0') return false;
	if (std::strcmp(v, "1") == 0) return true;
	auto eq_ci = [](const char* a, const char* b) {
		while (*a != '\0' && *b != '\0') {
			char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a - 'A' + 'a') : *a;
			char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b - 'A' + 'a') : *b;
			if (ca != cb) return false;
			++a;
			++b;
		}
		return *a == '\0' && *b == '\0';
	};
	return eq_ci(v, "true") || eq_ci(v, "yes") || eq_ci(v, "on");
}

inline bool FrameEnabled() noexcept {
	static const bool on = EnvBool("KYTY_R3_FRAME");
	return on;
}

inline bool ReuseEnabled() noexcept {
	static const bool on = EnvBool("KYTY_R3_REUSE");
	return on;
}

inline bool PadEnabled() noexcept {
	static const bool on = EnvBool("KYTY_R3_PAD");
	return on;
}

inline bool FlowEnabled() noexcept {
	static const bool on = EnvBool("KYTY_R3_FLOW");
	return on;
}

inline bool PassEnabled() noexcept {
	static const bool on = EnvBool("KYTY_R3_PASS");
	return on;
}

inline std::string OutDir() {
	static const std::string dir = [] {
		const char* v = std::getenv("KYTY_R3_OUT_DIR");
		return (v != nullptr && v[0] != '\0') ? std::string(v) : std::string(".");
	}();
	return dir;
}

// Always-active lightweight monotonic work counters (M01) — zero hot-path locks or I/O.
struct Counters {
	std::atomic<uint64_t> guest_draws_in {0};
	std::atomic<uint64_t> host_draws_issued {0};
	std::atomic<uint64_t> host_draws_skipped_pso {0};
	std::atomic<uint64_t> guest_dispatches_in {0};
	std::atomic<uint64_t> host_dispatches_issued {0};
	std::atomic<uint64_t> dispatch_base_expanded {0};
	std::atomic<uint64_t> host_dispatches_skipped_zero {0};
	std::atomic<uint64_t> unique_flips {0};
	std::atomic<uint64_t> blank_presents {0};
	std::atomic<uint64_t> repeat_presents {0};
	std::atomic<uint64_t> active_flip_id {0};
	std::atomic<uint64_t> last_presented_flip_id {0};
	std::atomic<uint64_t> present_seq {0};
};

inline Counters& GetCounters() noexcept {
	static Counters c;
	return c;
}

// M01 per-present row
struct FrameRow {
	uint64_t present_id             = 0;
	uint64_t qpc_present            = 0;
	uint64_t active_flip_id         = 0;
	uint32_t swapchain_img          = 0;
	uint8_t  is_blank               = 0;
	uint8_t  is_repeat              = 0;
	uint64_t guest_draws_in         = 0;
	uint64_t host_draws_issued      = 0;
	uint64_t host_draws_skipped_pso = 0;
	uint64_t guest_dispatches_in    = 0;
	uint64_t host_dispatches_issued = 0;
	uint64_t dispatch_base_expanded = 0;
	uint64_t host_dispatches_zero   = 0;
	uint64_t unique_flips           = 0;
	uint64_t blank_presents         = 0;
	uint64_t repeat_presents        = 0;
};

// M02 reuse mismatch / load failure row
struct ReuseRow {
	std::string stage;
	uint64_t    shader_hash         = 0;
	std::string key_hex;
	uint64_t    program_key         = 0;
	uint8_t     revision_match      = 0;
	uint64_t    recorded_spirv_hash = 0;
	uint64_t    disk_spirv_hash     = 0;
	uint64_t    fresh_spirv_hash    = 0;
	std::string reason;
	uint64_t    shader_env_fp       = 0;
};

// M03 pad delivery row
struct PadRow {
	uint64_t sample_id   = 0;
	uint64_t qpc         = 0;
	uint32_t frame_id    = 0;
	uint8_t  source      = 0; // 0=hw, 1=replay, 2=script, 3=hold
	uint8_t  connected   = 0;
	uint32_t buttons     = 0;
	uint8_t  l1_pressed  = 0;
};

// M05 flow timeline row (submit / present)
struct FlowRow {
	uint64_t seq            = 0;
	uint8_t  kind           = 0; // 0=submit, 1=present
	uint8_t  queue          = 0; // 0=render, 1=present
	uint64_t submit_id      = 0;
	uint64_t tick           = 0;
	uint64_t active_flip_id = 0;
	uint64_t present_id     = 0;
	uint32_t reason         = 0;
	uint32_t cmd_count      = 0;
	uint32_t draws_delta    = 0;
	uint32_t disp_delta     = 0;
	uint8_t  gpu_idle       = 0;
	uint64_t qpc_begin      = 0;
	uint64_t qpc_enqueue    = 0;
	uint64_t qpc_end        = 0;
};

// M06 GPU timestamp pass row
struct GpuPassRow {
	uint8_t  queue          = 0; // 0=render, 1=present
	uint64_t submit_id      = 0;
	uint64_t tick           = 0;
	uint64_t active_flip_id = 0;
	uint32_t reason         = 0;
	uint32_t cmd_count      = 0;
	uint32_t draws_delta    = 0;
	uint32_t disp_delta     = 0;
	uint64_t host_qpc_begin = 0;
	uint64_t host_qpc_sub   = 0;
	uint64_t gpu_q0         = 0;
	uint64_t gpu_q1         = 0;
	uint64_t gpu_q2         = 0;
	double   work_ms        = 0.0;
	double   tail_ms        = 0.0;
	double   total_ms       = 0.0;
	uint8_t  valid          = 0;
};

// M06 calibrated clock anchor row
struct ClockRow {
	uint64_t host_qpc            = 0;
	uint64_t qpc_freq            = 0;
	uint64_t device_ticks        = 0;
	uint64_t max_deviation_ns    = 0;
	double   timestamp_period_ns = 0.0;
	uint32_t valid_bits          = 0;
	uint8_t  calibrated          = 0; // 1=KHR/EXT calibrated, 0=fallback_uncalibrated
};

class Store {
public:
	static constexpr size_t MaxFrameRows = 65536;
	static constexpr size_t MaxReuseRows = 65536;
	static constexpr size_t MaxPadRows   = 131072;
	static constexpr size_t MaxFlowRows  = 262144;
	static constexpr size_t MaxPassRows  = 262144;
	static constexpr size_t MaxClockRows = 4096;

	static Store& Instance() {
		static Store s;
		return s;
	}

	void RecordFrame(const FrameRow& row) {
		if (!FrameEnabled()) return;
		std::lock_guard lock(m_mutex);
		if (m_frame_rows.capacity() == 0) m_frame_rows.reserve(8192);
		if (m_frame_rows.size() < MaxFrameRows) {
			m_frame_rows.push_back(row);
		} else {
			m_frame_dropped++;
		}
	}

	void RecordReuse(ReuseRow row) {
		if (!ReuseEnabled()) return;
		std::lock_guard lock(m_mutex);
		if (m_reuse_rows.size() < MaxReuseRows) {
			m_reuse_rows.push_back(std::move(row));
		} else {
			m_reuse_dropped++;
		}
	}

	void RecordPad(const PadRow& row) {
		if (!PadEnabled()) return;
		std::lock_guard lock(m_mutex);
		if (m_pad_rows.capacity() == 0) m_pad_rows.reserve(16384);
		if (m_pad_rows.size() < MaxPadRows) {
			m_pad_rows.push_back(row);
		} else {
			m_pad_dropped++;
		}
	}

	void RecordFlow(const FlowRow& row) {
		if (!FlowEnabled()) return;
		std::lock_guard lock(m_mutex);
		if (m_flow_rows.capacity() == 0) m_flow_rows.reserve(32768);
		if (m_flow_rows.size() < MaxFlowRows) {
			m_flow_rows.push_back(row);
		} else {
			m_flow_dropped++;
		}
	}

	void RecordPassQueryDrop() {
		if (!PassEnabled()) return;
		std::lock_guard lock(m_mutex);
		m_pass_dropped++;
	}

	void RecordGpuPass(const GpuPassRow& row) {
		if (!PassEnabled()) return;
		std::lock_guard lock(m_mutex);
		if (m_pass_rows.capacity() == 0) m_pass_rows.reserve(32768);
		if (m_pass_rows.size() < MaxPassRows) {
			m_pass_rows.push_back(row);
		} else {
			m_pass_dropped++;
		}
	}

	void RecordClock(const ClockRow& row) {
		if (!PassEnabled()) return;
		std::lock_guard lock(m_mutex);
		if (m_clock_rows.size() < MaxClockRows) {
			m_clock_rows.push_back(row);
		} else {
			m_clock_dropped++;
		}
	}

	void RegisterPreFlushHook(void (*fn)()) {
		if (fn == nullptr) return;
		std::lock_guard lock(m_hook_mutex);
		for (auto* existing: m_pre_flush_hooks) {
			if (existing == fn) return;
		}
		m_pre_flush_hooks.push_back(fn);
	}

	void FlushAll() {
		if (m_flushed.exchange(true, std::memory_order_acq_rel)) {
			return;
		}
		{
			std::vector<void (*)()> hooks;
			{
				std::lock_guard lock(m_hook_mutex);
				hooks = m_pre_flush_hooks;
			}
			for (auto* fn: hooks) {
				fn();
			}
		}
		const auto& c = GetCounters();
		std::fprintf(stderr,
		             "R3_COUNTERS_TOTAL draws_in=%llu draws_issued=%llu draws_skipped_pso=%llu "
		             "disp_in=%llu disp_issued=%llu disp_base_exp=%llu disp_zero=%llu "
		             "unique_flips=%llu blank_presents=%llu repeat_presents=%llu qpc_freq=%llu\n",
		             static_cast<unsigned long long>(c.guest_draws_in.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(c.host_draws_issued.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(c.host_draws_skipped_pso.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(c.guest_dispatches_in.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(c.host_dispatches_issued.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(c.dispatch_base_expanded.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(c.host_dispatches_skipped_zero.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(c.unique_flips.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(c.blank_presents.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(c.repeat_presents.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(QpcFrequency()));
		std::fflush(stderr);

		const std::filesystem::path dir(OutDir());
		std::error_code ec;
		if (FrameEnabled() || ReuseEnabled() || PadEnabled() || FlowEnabled() || PassEnabled()) {
			std::filesystem::create_directories(dir, ec);
		}

		std::lock_guard lock(m_mutex);
		const uint64_t freq = QpcFrequency();

        {
            using namespace VillageWriter;
            ::Loader::GamePatch::Pf28ReportFinal(static_cast<unsigned>(c.active_flip_id.load(std::memory_order_relaxed)));
            ::Libs::Graphics::WgR8::DumpSummary();
            for (unsigned i:{81u,87u,88u,89u,134u,135u,136u})
                std::fprintf(stderr,"VILLAGE_TOTAL code=%u n=%u\n",i,events[i].load());
            if (EnvBool("KYTY_DETAIL_RESOURCES") || FrameEnabled()) for(unsigned i=1;i<16384;++i) {
                unsigned n=suspends[i].load();
                if (n>1 && !suspends[i-1].load())
                    std::fprintf(stderr,"VILLAGE_PAIR flip=%u n=%u qpc=%llu freq=%llu\n",i,n,(unsigned long long)qpc[i].load(),(unsigned long long)freq);
            }
        }
        if (FrameEnabled()) {
			const auto p  = dir / "r3_frame.csv";
			bool       ok = false;
			if (std::FILE* f = std::fopen(p.string().c_str(), "wb")) {
				std::fprintf(f,
				             "present_id,qpc_present,qpc_freq,active_flip_id,swapchain_img,is_blank,is_repeat,"
				             "guest_draws_in,host_draws_issued,host_draws_skipped_pso,guest_dispatches_in,"
				             "host_dispatches_issued,dispatch_base_expanded,host_dispatches_zero,unique_flips,"
				             "blank_presents,repeat_presents\n");
				for (const auto& r: m_frame_rows) {
					std::fprintf(f, "%llu,%llu,%llu,%llu,%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
					             static_cast<unsigned long long>(r.present_id),
					             static_cast<unsigned long long>(r.qpc_present),
					             static_cast<unsigned long long>(freq),
					             static_cast<unsigned long long>(r.active_flip_id), r.swapchain_img,
					             static_cast<unsigned>(r.is_blank), static_cast<unsigned>(r.is_repeat),
					             static_cast<unsigned long long>(r.guest_draws_in),
					             static_cast<unsigned long long>(r.host_draws_issued),
					             static_cast<unsigned long long>(r.host_draws_skipped_pso),
					             static_cast<unsigned long long>(r.guest_dispatches_in),
					             static_cast<unsigned long long>(r.host_dispatches_issued),
					             static_cast<unsigned long long>(r.dispatch_base_expanded),
					             static_cast<unsigned long long>(r.host_dispatches_zero),
					             static_cast<unsigned long long>(r.unique_flips),
					             static_cast<unsigned long long>(r.blank_presents),
					             static_cast<unsigned long long>(r.repeat_presents));
				}
				const bool flushed = (std::fflush(f) == 0 && std::ferror(f) == 0);
				ok                 = (std::fclose(f) == 0) && flushed;
			}
			std::fprintf(stderr, "R3_FRAME_WRITTEN status=%s path=%s rows=%zu dropped=%llu\n", ok ? "ok" : "fail",
			             p.string().c_str(), m_frame_rows.size(), static_cast<unsigned long long>(m_frame_dropped));
		}

		if (ReuseEnabled()) {
			const auto p  = dir / "r3_reuse.csv";
			bool       ok = false;
			if (std::FILE* f = std::fopen(p.string().c_str(), "wb")) {
				std::fprintf(f,
				             "stage,shader_hash,key_hex,program_key,revision_match,recorded_spirv_hash,"
				             "disk_spirv_hash,fresh_spirv_hash,reason,shader_env_fp\n");
				for (const auto& r: m_reuse_rows) {
					std::fprintf(f, "%s,0x%016llx,%s,0x%016llx,%u,0x%016llx,0x%016llx,0x%016llx,%s,0x%016llx\n",
					             r.stage.c_str(), static_cast<unsigned long long>(r.shader_hash), r.key_hex.c_str(),
					             static_cast<unsigned long long>(r.program_key), static_cast<unsigned>(r.revision_match),
					             static_cast<unsigned long long>(r.recorded_spirv_hash),
					             static_cast<unsigned long long>(r.disk_spirv_hash),
					             static_cast<unsigned long long>(r.fresh_spirv_hash), r.reason.c_str(),
					             static_cast<unsigned long long>(r.shader_env_fp));
				}
				const bool flushed = (std::fflush(f) == 0 && std::ferror(f) == 0);
				ok                 = (std::fclose(f) == 0) && flushed;
			}
			std::fprintf(stderr, "R3_REUSE_WRITTEN status=%s path=%s rows=%zu dropped=%llu\n", ok ? "ok" : "fail",
			             p.string().c_str(), m_reuse_rows.size(), static_cast<unsigned long long>(m_reuse_dropped));
		}

		if (PadEnabled()) {
			const auto p  = dir / "r3_pad.csv";
			bool       ok = false;
			if (std::FILE* f = std::fopen(p.string().c_str(), "wb")) {
				std::fprintf(f, "sample_id,qpc,qpc_freq,frame_id,source,connected,buttons_hex,l1_pressed\n");
				for (const auto& r: m_pad_rows) {
					std::fprintf(f, "%llu,%llu,%llu,%u,%u,%u,0x%08x,%u\n",
					             static_cast<unsigned long long>(r.sample_id),
					             static_cast<unsigned long long>(r.qpc),
					             static_cast<unsigned long long>(freq), r.frame_id,
					             static_cast<unsigned>(r.source), static_cast<unsigned>(r.connected), r.buttons,
					             static_cast<unsigned>(r.l1_pressed));
				}
				const bool flushed = (std::fflush(f) == 0 && std::ferror(f) == 0);
				ok                 = (std::fclose(f) == 0) && flushed;
			}
			std::fprintf(stderr, "R3_PAD_WRITTEN status=%s path=%s rows=%zu dropped=%llu\n", ok ? "ok" : "fail",
			             p.string().c_str(), m_pad_rows.size(), static_cast<unsigned long long>(m_pad_dropped));
		}

		if (FlowEnabled()) {
			const auto p  = dir / "r3_flow.csv";
			bool       ok = false;
			if (std::FILE* f = std::fopen(p.string().c_str(), "wb")) {
				std::fprintf(f,
				             "seq,kind,queue,submit_id,tick,active_flip_id,present_id,reason,cmd_count,"
				             "draws_delta,disp_delta,gpu_idle,qpc_begin,qpc_enqueue,qpc_end,qpc_freq\n");
				for (const auto& r: m_flow_rows) {
					std::fprintf(f, "%llu,%u,%u,%llu,%llu,%llu,%llu,%u,%u,%u,%u,%u,%llu,%llu,%llu,%llu\n",
					             static_cast<unsigned long long>(r.seq), static_cast<unsigned>(r.kind),
					             static_cast<unsigned>(r.queue), static_cast<unsigned long long>(r.submit_id),
					             static_cast<unsigned long long>(r.tick),
					             static_cast<unsigned long long>(r.active_flip_id),
					             static_cast<unsigned long long>(r.present_id), r.reason, r.cmd_count, r.draws_delta,
					             r.disp_delta, static_cast<unsigned>(r.gpu_idle),
					             static_cast<unsigned long long>(r.qpc_begin),
					             static_cast<unsigned long long>(r.qpc_enqueue),
					             static_cast<unsigned long long>(r.qpc_end), static_cast<unsigned long long>(freq));
				}
				const bool flushed = (std::fflush(f) == 0 && std::ferror(f) == 0);
				ok                 = (std::fclose(f) == 0) && flushed;
			}
			std::fprintf(stderr, "R3_FLOW_WRITTEN status=%s path=%s rows=%zu dropped=%llu\n", ok ? "ok" : "fail",
			             p.string().c_str(), m_flow_rows.size(), static_cast<unsigned long long>(m_flow_dropped));
		}

		if (PassEnabled()) {
			const auto p_pass  = dir / "r3_gpu_pass.csv";
			bool       ok_pass = false;
			if (std::FILE* f = std::fopen(p_pass.string().c_str(), "wb")) {
				std::fprintf(f,
				             "queue,submit_id,tick,active_flip_id,reason,cmd_count,draws_delta,disp_delta,"
				             "host_qpc_begin,host_qpc_sub,qpc_freq,gpu_q0,gpu_q1,gpu_q2,work_ms,tail_ms,total_ms,valid\n");
				for (const auto& r: m_pass_rows) {
					std::fprintf(f, "%u,%llu,%llu,%llu,%u,%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%.6f,%.6f,%.6f,%u\n",
					             static_cast<unsigned>(r.queue), static_cast<unsigned long long>(r.submit_id),
					             static_cast<unsigned long long>(r.tick),
					             static_cast<unsigned long long>(r.active_flip_id), r.reason, r.cmd_count,
					             r.draws_delta, r.disp_delta, static_cast<unsigned long long>(r.host_qpc_begin),
					             static_cast<unsigned long long>(r.host_qpc_sub), static_cast<unsigned long long>(freq),
					             static_cast<unsigned long long>(r.gpu_q0), static_cast<unsigned long long>(r.gpu_q1),
					             static_cast<unsigned long long>(r.gpu_q2), r.work_ms, r.tail_ms, r.total_ms,
					             static_cast<unsigned>(r.valid));
				}
				const bool flushed = (std::fflush(f) == 0 && std::ferror(f) == 0);
				ok_pass            = (std::fclose(f) == 0) && flushed;
			}
			const auto p_clk  = dir / "r3_clock.csv";
			bool       ok_clk = false;
			if (std::FILE* f = std::fopen(p_clk.string().c_str(), "wb")) {
				std::fprintf(f, "host_qpc,qpc_freq,device_ticks,max_deviation_ns,timestamp_period_ns,valid_bits,calibrated\n");
				for (const auto& r: m_clock_rows) {
					std::fprintf(f, "%llu,%llu,%llu,%llu,%.6f,%u,%u\n",
					             static_cast<unsigned long long>(r.host_qpc),
					             static_cast<unsigned long long>(r.qpc_freq),
					             static_cast<unsigned long long>(r.device_ticks),
					             static_cast<unsigned long long>(r.max_deviation_ns), r.timestamp_period_ns,
					             r.valid_bits, static_cast<unsigned>(r.calibrated));
				}
				const bool flushed = (std::fflush(f) == 0 && std::ferror(f) == 0);
				ok_clk             = (std::fclose(f) == 0) && flushed;
			}
			std::fprintf(stderr, "R3_PASS_WRITTEN status=%s pass=%s rows=%zu dropped=%llu clock=%s anchors=%zu clock_dropped=%llu\n",
			             (ok_pass && ok_clk) ? "ok" : "fail", p_pass.string().c_str(), m_pass_rows.size(),
			             static_cast<unsigned long long>(m_pass_dropped), p_clk.string().c_str(), m_clock_rows.size(),
			             static_cast<unsigned long long>(m_clock_dropped));
		}
		std::fflush(stderr);
	}

private:
	Store() {
		std::atexit([] { Store::Instance().FlushAll(); });
	}

	std::mutex              m_mutex;
	std::mutex              m_hook_mutex;
	std::vector<void (*)()> m_pre_flush_hooks;
	std::atomic<bool>       m_flushed {false};
	std::vector<FrameRow>   m_frame_rows;
	std::vector<ReuseRow>   m_reuse_rows;
	std::vector<PadRow>     m_pad_rows;
	std::vector<FlowRow>    m_flow_rows;
	std::vector<GpuPassRow> m_pass_rows;
	std::vector<ClockRow>   m_clock_rows;
	uint64_t                m_frame_dropped = 0;
	uint64_t                m_reuse_dropped = 0;
	uint64_t                m_pad_dropped   = 0;
	uint64_t                m_flow_dropped  = 0;
	uint64_t                m_pass_dropped  = 0;
	uint64_t                m_clock_dropped = 0;
};

} // namespace Common::R3Diag

#endif // KYTY_COMMON_R3_DIAGNOSTICS_H
