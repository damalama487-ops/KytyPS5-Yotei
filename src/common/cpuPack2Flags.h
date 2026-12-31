#ifndef KYTY_COMMON_CPU_PACK2_FLAGS_H_
#define KYTY_COMMON_CPU_PACK2_FLAGS_H_

#include <cstdio>
#include <cstdlib>

namespace Common::CpuPack2 {

struct Flags {
	bool p2a = false; // KYTY_PERF_ZM_ASYNC_DL
	bool p2b = false; // KYTY_PERF_ZM_BINDLESS_DIFF
	bool p2c = false; // KYTY_PERF_T5_PROTECT_BATCH
	bool p2d = true;  // KYTY_PERF_T6_COPY_FAST
};

[[nodiscard]] inline bool ResolveFlag(const char* individual_val, bool umbrella) noexcept {
	if (individual_val != nullptr) {
		if (individual_val[0] == '0' && individual_val[1] == '\0') return false;
		if (individual_val[0] == '1' && individual_val[1] == '\0') return true;
	}
	return umbrella;
}

[[nodiscard]] inline Flags ParseFlags(const char* umbrella_val, const char* p2a_val, const char* p2b_val,
                                      const char* p2c_val, const char* p2d_val) noexcept {
	const bool umbrella = umbrella_val != nullptr && umbrella_val[0] == '1' && umbrella_val[1] == '\0';
	return Flags {
	    ResolveFlag(p2a_val, umbrella),
	    ResolveFlag(p2b_val, umbrella),
	    ResolveFlag(p2c_val, umbrella),
	    ResolveFlag(p2d_val, true),
	};
}

[[nodiscard]] inline const Flags& Get() noexcept {
	static const Flags flags = [] {
		const Flags f = ParseFlags(std::getenv("KYTY_PERF_CPU_PACK2"), std::getenv("KYTY_PERF_ZM_ASYNC_DL"),
		                           std::getenv("KYTY_PERF_ZM_BINDLESS_DIFF"),
		                           std::getenv("KYTY_PERF_T5_PROTECT_BATCH"),
		                           std::getenv("KYTY_PERF_T6_COPY_FAST"));
		if (f.p2a || f.p2b || f.p2c || f.p2d) {
			std::fprintf(stderr, "CPU_PACK2 p2a=%u p2b=%u p2c=%u p2d=%u\n", f.p2a ? 1u : 0u, f.p2b ? 1u : 0u,
			             f.p2c ? 1u : 0u, f.p2d ? 1u : 0u);
		}
		return f;
	}();
	return flags;
}

[[nodiscard]] inline bool ZmAsyncDl() noexcept { return Get().p2a; }
[[nodiscard]] inline bool ZmBindlessDiff() noexcept { return Get().p2b; }
[[nodiscard]] inline bool T5ProtectBatch() noexcept { return Get().p2c; }
[[nodiscard]] inline bool T6CopyFast() noexcept { return Get().p2d; }

} // namespace Common::CpuPack2

#endif /* KYTY_COMMON_CPU_PACK2_FLAGS_H_ */
