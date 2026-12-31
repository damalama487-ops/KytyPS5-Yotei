#include "common/cutsceneProfile.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

namespace CutsceneProfile {
namespace {
std::atomic<bool> active{false}, skips{false};
constexpr uintptr_t scene = 0x06b6e1e0;
constexpr uintptr_t row = 0x020382e0;
constexpr std::array<uintptr_t, 6> offsets{row, row+4, row+8, row+12, 0x0213d788, 0x02037d54};
using Words = std::array<uint32_t, offsets.size()>;

bool Writable(uintptr_t addr, size_t size) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<void*>(addr), &info, sizeof(info)) != sizeof(info) ||
        info.State != MEM_COMMIT || info.Protect != PAGE_READWRITE || info.RegionSize < size)
        return false;
    return addr - reinterpret_cast<uintptr_t>(info.BaseAddress) <= info.RegionSize - size;
#else
    (void)addr;
    (void)size;
    return false;
#endif
}

template<class T>
bool Field(const char* key, T lo, T hi, uint32_t& word) {
    const char* raw = std::getenv(key);
    if (!raw) return true;
    std::string_view s(raw);
    if (s.starts_with('+')) s.remove_prefix(1);
    T v{};
    const auto end = s.data()+s.size();
    const auto result = std::from_chars(s.data(), end, v);
    if (result.ec != std::errc{} || result.ptr != end || !(v >= lo && v <= hi)) return false;
    word = std::bit_cast<uint32_t>(v);
    return true;
}

struct CutsceneProfileController {
    uintptr_t base{};
    Query query{};
    Words snapshot{}, cut{};
    std::vector<uint64_t> hashes;
    uint64_t last{}, skipped{};
    uint32_t exit_frames{3}, zeros{};
    bool started{}, pending_restore{};

    bool Configure() {
        cut = snapshot;
        if (!Field("KYTY_CUTSCENE_OVERLOAD", 0, 1, cut[0]) ||
            !Field("KYTY_CUTSCENE_LOD_SCALE", 0.1f, 1.f, cut[1]) ||
            !Field("KYTY_CUTSCENE_CSM_DELTA", -1, 0, cut[2]) ||
            !Field("KYTY_CUTSCENE_SHADOW_CULL", 0.f, 0.2f, cut[3]) ||
            !Field("KYTY_CUTSCENE_CSM_DIST", 0.f, 1.f, cut[4]) ||
            !Field("KYTY_CUTSCENE_MIP_BIAS", -1.f, 1.f, cut[5]) ||
            !Field("KYTY_CUTSCENE_EXIT_FRAMES", 1u, 600u, exit_frames)) return false;
        const char* list = std::getenv("KYTY_CUTSCENE_SKIP_CS_HASHES");
        if (!list || !*list) return true;
        std::string_view rest(list);
        for (;;) {
            auto pos = rest.find(',');
            auto token = rest.substr(0, pos);
            if (token.starts_with("0x")) token.remove_prefix(2);
            if (token.size() != 16) return false;
            uint64_t hash{};
            const auto end = token.data()+token.size();
            auto res = std::from_chars(token.data(), end, hash, 16);
            if (res.ec != std::errc{} || res.ptr != end) return false;
            hashes.push_back(hash);
            if (pos == std::string_view::npos) return true;
            rest.remove_prefix(pos+1);
        }
    }

    bool Valid() const {
        if (!query(base+scene, 8)) return false;
        for (auto off : offsets) if (!query(base+off, 4)) return false;
        return true;
    }

    Words Read() const {
        Words values{};
        for (size_t i = 0; i < values.size(); ++i)
            values[i] = *reinterpret_cast<volatile const uint32_t*>(base+offsets[i]);
        return values;
    }

    // Один выровненный доступ к каждому слову. Индекс и пятое поле строки не трогаем.
    bool Write(const Words& values) const {
        for (size_t i = 0; i < values.size(); ++i) {
            auto* p = reinterpret_cast<volatile uint32_t*>(base+offsets[i]);
            if (*p != values[i]) *p = values[i];
        }
        return Read() == values;
    }
};

CutsceneProfileController state;
std::mutex guard;
std::atomic<bool> enabled{false};

void Disable(const char* reason) {
    skips.store(false);
    enabled.store(false);
    active.store(false);
    if (reason) std::fprintf(stderr, "CUTSCENE_PROFILE disabled reason=%s\n", reason);
    state = {};
}

void Reset() {
    if ((IsActive() || state.pending_restore) && (!state.Valid() || !state.Write(state.snapshot)))
        std::fprintf(stderr, "CUTSCENE_PROFILE teardown restored_ok=0\n");
    Disable(nullptr);
}

void Start(std::string_view title, std::string_view version, uintptr_t base, size_t mapped, Query query) {
    std::lock_guard lock(guard);
    Reset();
    const auto* flag = std::getenv("KYTY_CUTSCENE_PROFILE");
    if (!flag || std::string_view(flag) != "1") return;
    if (title != "PPSA26344" || version != "02.002.000") return Disable("identity");
    if (!base || base%8 || mapped < scene+8 || base > UINTPTR_MAX-mapped) return Disable("mapping");
    state.base = base;
    state.query = query;
    if (!query || !state.Valid()) return Disable("permissions");
    state.snapshot = state.Read();
    if (!state.Configure()) return Disable("env");
    auto& w = state.snapshot;
    std::fprintf(stderr, "CUTSCENE_PROFILE init snapshot=%08x,%08x,%08x,%08x,%08x,%08x exit_frames=%u hashes=%zu\n",
                 w[0], w[1], w[2], w[3], w[4], w[5], state.exit_frames, state.hashes.size());
    enabled.store(true);
}
} // namespace

bool IsActive() { return active.load(std::memory_order_acquire); }
bool HasSkips() { return skips.load(std::memory_order_acquire); }

void Init(std::string_view title, std::string_view version, uintptr_t base, size_t mapped) {
    Start(title,version,base,mapped,Writable);
}
#ifdef CUTSCENE_PROFILE_TEST
void InitForTest(std::string_view title, std::string_view version, uintptr_t base, size_t mapped, Query query) {
    Start(title,version,base,mapped,query);
}
#endif
void Clear() {
    std::lock_guard lock(guard);
    Reset();
}

void OnFrame(uint64_t frame) {
    if (!enabled.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(guard);
    if (!state.base || (state.started && frame <= state.last)) return;
    if (!state.Valid()) {
        if (state.pending_restore) return;
        if (!IsActive()) return Disable("permissions_changed");
        skips.store(false);
        active.store(false);
        state.pending_restore = true;
        std::fprintf(stderr,"CUTSCENE_PROFILE error=permissions_changed restore_pending=1\n");
        return;
    }
    if (state.pending_restore) {
        if (state.Write(state.snapshot)) Disable("restored_after_fault");
        return;
    }
    const bool present = *reinterpret_cast<volatile const uint64_t*>(state.base+scene) != 0;
    if (state.started && frame-state.last != 1) state.zeros = 0;
    state.last = frame;
    state.started = true;
    if (present) {
        state.zeros = 0;
        if (IsActive()) return;
        if (!state.Write(state.cut)) {
            const bool restored = state.Write(state.snapshot);
            if (restored) return Disable("apply");
            state.pending_restore = true;
            std::fprintf(stderr,"CUTSCENE_PROFILE error=apply restore_pending=1\n");
            return;
        }
        state.skipped = 0;
        active.store(true);
        skips.store(!state.hashes.empty());
        std::fprintf(stderr,"CUTSCENE_PROFILE state=CUTSCENE frame=%llu applied_ok=1\n",
                     static_cast<unsigned long long>(frame));
    } else if (IsActive() && ++state.zeros >= state.exit_frames) {
        skips.store(false);
        active.store(false);
        const bool changed = state.Read() != state.cut;
        const bool ok = state.Write(state.snapshot);
        std::fprintf(stderr,"CUTSCENE_PROFILE state=GAMEPLAY frame=%llu restored_ok=%d drift=%d skipped=%llu\n",
                     static_cast<unsigned long long>(frame), int(ok), int(changed),
                     static_cast<unsigned long long>(state.skipped));
        if (!ok) state.pending_restore = true;
    }
}

bool ShouldSkip(uint64_t hash) {
    if (!IsActive()) return false;
    std::lock_guard lock(guard);
    if (!IsActive() || std::find(state.hashes.begin(),state.hashes.end(),hash) == state.hashes.end()) return false;
    ++state.skipped;
    return true;
}
} // namespace CutsceneProfile
