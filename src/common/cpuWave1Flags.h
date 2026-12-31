#ifndef KYTY_COMMON_CPU_WAVE1_FLAGS_H_
#define KYTY_COMMON_CPU_WAVE1_FLAGS_H_

#include <cstdio>
#include <cstdlib>

namespace Common::CpuWave1 {

struct Flags {
	bool c1 = false; // KYTY_PERF_LOCKFREE_QUEUES
	bool c2 = false; // KYTY_PERF_SRW_PRECHECK
	bool c3 = false; // KYTY_PERF_FLAT_WRITE_TICKS
	bool c4 = false; // KYTY_PERF_FAST_READ_CHECKS
	bool c5 = true;  // KYTY_PERF_COALESCE_AND_KEY
};

[[nodiscard]] inline bool ResolveFlag(const char* individual_val, bool umbrella) noexcept {
	if (individual_val != nullptr) {
		if (individual_val[0] == '0' && individual_val[1] == '\0') return false;
		if (individual_val[0] == '1' && individual_val[1] == '\0') return true;
	}
	return umbrella;
}

[[nodiscard]] inline Flags ParseFlags(const char* umbrella_val, const char* c1_val, const char* c2_val,
                                      const char* c3_val, const char* c4_val, const char* c5_val) noexcept {
	const bool umbrella = umbrella_val != nullptr && umbrella_val[0] == '1' && umbrella_val[1] == '\0';
	return Flags {
	    ResolveFlag(c1_val, umbrella),
	    ResolveFlag(c2_val, umbrella),
	    ResolveFlag(c3_val, umbrella),
	    ResolveFlag(c4_val, umbrella),
	    ResolveFlag(c5_val, true),
	};
}

[[nodiscard]] inline const Flags& Get() noexcept {
	static const Flags flags = [] {
		const Flags f = ParseFlags(std::getenv("KYTY_PERF_CPU_WAVE1"), std::getenv("KYTY_PERF_LOCKFREE_QUEUES"),
		                           std::getenv("KYTY_PERF_SRW_PRECHECK"), std::getenv("KYTY_PERF_FLAT_WRITE_TICKS"),
		                           std::getenv("KYTY_PERF_FAST_READ_CHECKS"),
		                           std::getenv("KYTY_PERF_COALESCE_AND_KEY"));
		if (f.c1 || f.c2 || f.c3 || f.c4 || f.c5) {
			std::fprintf(stderr, "CPU_WAVE1 c1=%u c2=%u c3=%u c4=%u c5=%u\n", f.c1 ? 1u : 0u, f.c2 ? 1u : 0u,
			             f.c3 ? 1u : 0u, f.c4 ? 1u : 0u, f.c5 ? 1u : 0u);
		}
		return f;
	}();
	return flags;
}

[[nodiscard]] inline bool LockfreeQueues() noexcept { return Get().c1; }
[[nodiscard]] inline bool SrwPrecheck() noexcept { return Get().c2; }
[[nodiscard]] inline bool FlatWriteTicks() noexcept { return Get().c3; }
[[nodiscard]] inline bool FastReadChecks() noexcept { return Get().c4; }
[[nodiscard]] inline bool CoalesceAndKey() noexcept { return Get().c5; }

} // namespace Common::CpuWave1

#endif /* KYTY_COMMON_CPU_WAVE1_FLAGS_H_ */
