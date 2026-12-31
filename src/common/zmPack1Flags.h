#ifndef KYTY_COMMON_ZM_PACK1_FLAGS_H_
#define KYTY_COMMON_ZM_PACK1_FLAGS_H_

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Common::ZmPack1 {

struct Config {
	uint64_t vma_block_mb     = 0;
	bool     vma_buffer_pool  = false;
	bool     cpu_umbrella     = false;
	bool     m3a_srt_addrs    = true;
	bool     m3b_region_proof = false;
	bool     m3c_ow_fast      = false;
	bool     m3d_bda_filter   = true;
	bool     m3e_target_fast  = true;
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

[[nodiscard]] inline uint64_t ParseU64(const char* text, uint64_t fallback) noexcept {
	if (text == nullptr || text[0] == '\0') return fallback;
	char*          end = nullptr;
	const uint64_t val = std::strtoull(text, &end, 10);
	if (end == text || *end != '\0') return fallback;
	return val;
}

} // namespace detail

template <typename GetEnvFn>
[[nodiscard]] inline Config ResolveConfig(GetEnvFn&& getenv_fn) noexcept {
	Config cfg {};
	cfg.vma_block_mb     = detail::ParseU64(getenv_fn("KYTY_VMA_BLOCK_MB"), 0ull);
	cfg.vma_buffer_pool  = detail::ParseBool(getenv_fn("KYTY_VMA_BUFFER_POOL"), false);
	cfg.cpu_umbrella     = detail::ParseBool(getenv_fn("KYTY_PERF_ZM_CPU"), false);
	cfg.m3a_srt_addrs    = detail::ParseBool(getenv_fn("KYTY_PERF_ZM_SRT_ADDRS"), true);
	cfg.m3b_region_proof = detail::ParseBool(getenv_fn("KYTY_PERF_ZM_REGION_PROOF"), cfg.cpu_umbrella);
	cfg.m3c_ow_fast      = detail::ParseBool(getenv_fn("KYTY_PERF_ZM_OW_FAST"), cfg.cpu_umbrella);
	cfg.m3d_bda_filter   = detail::ParseBool(getenv_fn("KYTY_PERF_ZM_BDA_FILTER"), true);
	cfg.m3e_target_fast  = detail::ParseBool(getenv_fn("KYTY_PERF_ZM_TARGET_FAST"), true);
	return cfg;
}

inline void FormatBanner(const Config& cfg, char* buf, size_t buf_size) noexcept {
	std::snprintf(buf, buf_size,
	              "ZM_PACK1 m2_vma=%lluMiB/pool=%d m3a_srt=%d m3b_region=%d m3c_ow=%d m3d_bda=%d m3e_target=%d",
	              static_cast<unsigned long long>(cfg.vma_block_mb),
	              cfg.vma_buffer_pool ? 1 : 0,
	              cfg.m3a_srt_addrs ? 1 : 0,
	              cfg.m3b_region_proof ? 1 : 0,
	              cfg.m3c_ow_fast ? 1 : 0,
	              cfg.m3d_bda_filter ? 1 : 0,
	              cfg.m3e_target_fast ? 1 : 0);
}

[[nodiscard]] inline const Config& Get() noexcept {
	static const Config cfg = []() noexcept {
		const Config resolved = ResolveConfig([](const char* name) noexcept { return std::getenv(name); });
		char         banner[256];
		FormatBanner(resolved, banner, sizeof(banner));
		std::fprintf(stderr, "%s\n", banner);
		return resolved;
	}();
	return cfg;
}

[[nodiscard]] inline uint64_t VmaBlockMb() noexcept { return Get().vma_block_mb; }
[[nodiscard]] inline bool     VmaBufferPool() noexcept { return Get().vma_buffer_pool; }
[[nodiscard]] inline bool     SrtAddrs() noexcept { return Get().m3a_srt_addrs; }
[[nodiscard]] inline bool     RegionProof() noexcept { return Get().m3b_region_proof; }
[[nodiscard]] inline bool     OwFast() noexcept { return Get().m3c_ow_fast; }
[[nodiscard]] inline bool     BdaFilter() noexcept { return Get().m3d_bda_filter; }
[[nodiscard]] inline bool     TargetFast() noexcept { return Get().m3e_target_fast; }

} // namespace Common::ZmPack1

#endif // KYTY_COMMON_ZM_PACK1_FLAGS_H_
