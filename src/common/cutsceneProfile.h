#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace CutsceneProfile {
using Query = bool (*)(uintptr_t, size_t);
void Init(std::string_view title, std::string_view version, uintptr_t base, size_t mapped);
void Clear();
void OnFrame(uint64_t frame);
bool ShouldSkip(uint64_t hash);
bool IsActive();
bool HasSkips();
#ifdef CUTSCENE_PROFILE_TEST
void InitForTest(std::string_view title, std::string_view version, uintptr_t base, size_t mapped, Query query);
#endif
} // namespace CutsceneProfile
