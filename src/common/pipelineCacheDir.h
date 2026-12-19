#ifndef EMULATOR_SRC_COMMON_PIPELINECACHEDIR_H_
#define EMULATOR_SRC_COMMON_PIPELINECACHEDIR_H_

#include <cstdlib>
#include <filesystem>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Common {

// Returns KYTY_PIPELINE_CACHE_DIR if set and non-empty, else "_PipelineCache".
[[nodiscard]] inline std::filesystem::path PipelineCacheDirectory() {
	const char* env_dir = std::getenv("KYTY_PIPELINE_CACHE_DIR");
	if (env_dir != nullptr && env_dir[0] != '\0') {
		return std::filesystem::path(env_dir);
	}
	return std::filesystem::path("_PipelineCache");
}

// Atomically replaces target with temp (handles existing target on Windows).
inline bool AtomicReplaceFile(const std::filesystem::path& temp_path,
                              const std::filesystem::path& target_path) {
#ifdef _WIN32
	const auto src = temp_path.wstring();
	const auto dst = target_path.wstring();
	if (MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
		return true;
	}
	return false;
#else
	std::error_code ec;
	std::filesystem::rename(temp_path, target_path, ec);
	return !ec;
#endif
}

} // namespace Common

#endif /* EMULATOR_SRC_COMMON_PIPELINECACHEDIR_H_ */
