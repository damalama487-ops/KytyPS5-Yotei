#ifndef KYTY_COMMON_CUTSCENE_VISUAL_FLAGS_H_
#define KYTY_COMMON_CUTSCENE_VISUAL_FLAGS_H_

#include <cstdio>
#include <cstdlib>
#include <string>

namespace Common::CutsceneVisual {

struct Flags {
	bool fix_streamed_softnull          = false; // KYTY_FIX_STREAMED_SOFTNULL
	bool fix_depth_r32_alias            = false; // KYTY_FIX_DEPTH_R32_ALIAS
	bool trace_softnull                 = false; // KYTY_TRACE_SOFTNULL
	bool trace_depth_overlap            = false; // KYTY_TRACE_DEPTH_OVERLAP
	bool fix_stencil_dirty_and_indirect = false; // KYTY_FIX_STENCIL_DIRTY_AND_INDIRECT
	bool fix_no_skip_draw_pso           = false; // KYTY_FIX_NO_SKIP_DRAW_PSO
};

[[nodiscard]] inline bool ParseBoolFlag(const char* value) noexcept {
	return value != nullptr && value[0] == '1' && value[1] == '\0';
}

[[nodiscard]] inline Flags ParseFlags(const char* streamed_softnull_val, const char* depth_r32_alias_val,
                                      const char* trace_softnull_val, const char* trace_depth_overlap_val,
                                      const char* stencil_dirty_and_indirect_val = nullptr,
                                      const char* no_skip_draw_pso_val           = nullptr) noexcept {
	return Flags {
	    ParseBoolFlag(streamed_softnull_val),
	    ParseBoolFlag(depth_r32_alias_val),
	    ParseBoolFlag(trace_softnull_val),
	    ParseBoolFlag(trace_depth_overlap_val),
	    ParseBoolFlag(stencil_dirty_and_indirect_val),
	    ParseBoolFlag(no_skip_draw_pso_val),
	};
}

[[nodiscard]] inline bool AnyEnabled(const Flags& f) noexcept {
	return f.fix_streamed_softnull || f.fix_depth_r32_alias || f.trace_softnull || f.trace_depth_overlap ||
	       f.fix_stencil_dirty_and_indirect || f.fix_no_skip_draw_pso;
}

[[nodiscard]] inline std::string FormatBanner(const Flags& f) {
	char buf[256];
	std::snprintf(buf, sizeof(buf),
	              "CUTSCENE_VISFIX streamed_softnull=%u depth_r32_alias=%u trace_softnull=%u trace_depth_overlap=%u "
	              "stencil_dirty_and_indirect=%u no_skip_draw_pso=%u",
	              f.fix_streamed_softnull ? 1u : 0u, f.fix_depth_r32_alias ? 1u : 0u,
	              f.trace_softnull ? 1u : 0u, f.trace_depth_overlap ? 1u : 0u,
	              f.fix_stencil_dirty_and_indirect ? 1u : 0u, f.fix_no_skip_draw_pso ? 1u : 0u);
	return std::string(buf);
}

[[nodiscard]] inline const Flags& Get() noexcept {
	static const Flags flags = [] {
		const Flags f = ParseFlags(std::getenv("KYTY_FIX_STREAMED_SOFTNULL"),
		                           std::getenv("KYTY_FIX_DEPTH_R32_ALIAS"),
		                           std::getenv("KYTY_TRACE_SOFTNULL"),
		                           std::getenv("KYTY_TRACE_DEPTH_OVERLAP"),
		                           std::getenv("KYTY_FIX_STENCIL_DIRTY_AND_INDIRECT"),
		                           std::getenv("KYTY_FIX_NO_SKIP_DRAW_PSO"));
		if (AnyEnabled(f)) {
			const std::string banner = FormatBanner(f);
			std::fprintf(stderr, "%s\n", banner.c_str());
		}
		return f;
	}();
	return flags;
}

[[nodiscard]] inline bool FixStreamedSoftNull() noexcept { return Get().fix_streamed_softnull; }
[[nodiscard]] inline bool FixDepthR32Alias() noexcept { return Get().fix_depth_r32_alias; }
[[nodiscard]] inline bool TraceSoftNull() noexcept { return Get().trace_softnull; }
[[nodiscard]] inline bool TraceDepthOverlap() noexcept { return Get().trace_depth_overlap; }
[[nodiscard]] inline bool FixStencilDirtyAndIndirect() noexcept { return Get().fix_stencil_dirty_and_indirect; }
[[nodiscard]] inline bool FixNoSkipDrawPso() noexcept { return Get().fix_no_skip_draw_pso; }

} // namespace Common::CutsceneVisual

#endif /* KYTY_COMMON_CUTSCENE_VISUAL_FLAGS_H_ */
