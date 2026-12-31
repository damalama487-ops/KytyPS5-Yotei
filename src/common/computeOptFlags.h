#ifndef KYTY_COMMON_COMPUTE_OPT_FLAGS_H_
#define KYTY_COMMON_COMPUTE_OPT_FLAGS_H_

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace Common::ComputeOpt {

struct Flags {
	bool     cct               = false; // KYTY_PERF_COMPUTE_CCT=1 (Variant B)
	bool     run               = false; // KYTY_PERF_COMPUTE_RUN=1 (Variant C)
	bool     dwb               = false; // KYTY_PERF_COMPUTE_DWB=1 (Bounded DWB)
	int      veh_write_overlay = 0;     // KYTY_PERF_VEH_WRITE_OVERLAY=1 (C7 /0 only) / =2 (4/8/16/32B + burst cap)
	int      dead_pf           = 0;     // KYTY_PERF_DEAD_PF_ELISION=1 (dry-run) / =2 (live fail-closed) (Variant D)
	uint32_t dump_frame        = 0;     // KYTY_DIAG_COMPUTE_RUN_DUMP=<frame> (Diagnostics E)
};

[[nodiscard]] inline const Flags& Get() noexcept {
	static const Flags flags = [] {
		Flags f {};
		if (const char* v = std::getenv("KYTY_PERF_COMPUTE_CCT")) {
			f.cct = (v[0] == '1' && v[1] == '\0');
		}
		if (const char* v = std::getenv("KYTY_PERF_COMPUTE_RUN")) {
			f.run = (v[0] == '1' && v[1] == '\0');
		}
		if (const char* v = std::getenv("KYTY_PERF_COMPUTE_DWB")) {
			f.dwb = (v[0] == '1' && v[1] == '\0');
		}
		if (const char* v = std::getenv("KYTY_PERF_VEH_WRITE_OVERLAY")) {
			const int m = std::atoi(v);
			if (m == 1 || m == 2) f.veh_write_overlay = m;
		}
		if (const char* v = std::getenv("KYTY_PERF_DEAD_PF_ELISION")) {
			const int m = std::atoi(v);
			if (m == 1 || m == 2) f.dead_pf = m;
		}
		if (const char* v = std::getenv("KYTY_DIAG_COMPUTE_RUN_DUMP")) {
			const unsigned long fr = std::strtoul(v, nullptr, 10);
			f.dump_frame           = static_cast<uint32_t>(fr);
		}
		if (f.cct || f.run || f.dwb || f.veh_write_overlay != 0 || f.dead_pf != 0 || f.dump_frame != 0u) {
			std::fprintf(stderr, "COMPUTE_OPT cct=%u run=%u dwb=%u veh_wo=%d dead_pf=%d dump_frame=%u\n",
			             f.cct ? 1u : 0u, f.run ? 1u : 0u, f.dwb ? 1u : 0u, f.veh_write_overlay,
			             f.dead_pf, f.dump_frame);
		}
		return f;
	}();
	return flags;
}

[[nodiscard]] inline bool     ComputeCct() noexcept { return Get().cct; }
[[nodiscard]] inline bool     ComputeRun() noexcept { return Get().run; }
[[nodiscard]] inline bool     ComputeDwb() noexcept { return Get().dwb; }
[[nodiscard]] inline int      VehWriteOverlay() noexcept { return Get().veh_write_overlay; }
[[nodiscard]] inline int      DeadPfElision() noexcept { return Get().dead_pf; }
[[nodiscard]] inline uint32_t DumpFrame() noexcept { return Get().dump_frame; }

} // namespace Common::ComputeOpt

#endif /* KYTY_COMMON_COMPUTE_OPT_FLAGS_H_ */
