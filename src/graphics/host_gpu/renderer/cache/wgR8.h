#pragma once
#include "graphics/host_gpu/renderer/image/imageInfo.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace Libs::Graphics::WgR8 {
// Только комплект WG. 0 — исходное поведение, 1 — наблюдение, 2 — разделение.
inline unsigned Mode() {
    static const unsigned mode = [] {
        const auto* v = std::getenv("KYTY_WG_R8_LAYOUT");
        return v && (v[0]=='1' || v[0]=='2') && v[1]=='\0' ? unsigned(v[0]-'0') : 0u;
    }();
    return mode;
}

inline bool Log() {
    static const bool log = [] {
        const auto* v = std::getenv("KYTY_WG_R8_LOG");
        return v && v[0]=='1' && v[1]=='\0';
    }();
    return log;
}

inline bool Watched(const ImageInfo& a) {
    return a.type == Prospero::ImageType::kColor2D && a.extent.width != 0 &&
           a.extent.height != 0 && a.extent.depth == 1 &&
           a.bytes_per_block >= 1 && a.bytes_per_block <= 16 &&
           a.samples == 1 && a.resources.layers == 1 && a.resources.levels >= 1 &&
           a.data.address != 0 && a.data.size != 0 &&
           !a.IsDepth() && !a.HasStencil() && !a.IsBlock() &&
           a.tile_mode != Prospero::TileMode::kLinear &&
           a.metadata.compression == VideoOutCompression::Uncompressed;
}

inline bool Conflict(const ImageInfo& a, const ImageInfo& b) {
    if (a.mip_layout[0].offset == b.mip_layout[0].offset || a.data.address != b.data.address ||
        a.extent != b.extent || a.bytes_per_block != b.bytes_per_block ||
        a.tile_mode != b.tile_mode || !Watched(a) || !Watched(b)) return false;
    const auto& singleMip = a.data.size < b.data.size ? a : b;
    const auto& big = a.data.size < b.data.size ? b : a;
    return singleMip.resources.levels == 1 && big.resources.levels > 1 &&
           singleMip.mip_layout[0].offset == 0 && big.mip_layout[0].offset != 0 &&
           big.data.size > singleMip.data.size &&
           singleMip.mip_layout[0].size == singleMip.data.size &&
           big.mip_layout[0].size == singleMip.data.size;
}

enum Event : unsigned { Candidate, Split, Find, Mismatch, Upload, Merge, Refused, Stale, BufferWrite, Count };
inline std::atomic_uint64_t counts[Count]{};
inline std::atomic_bool pending{};
inline std::atomic_uint64_t expanded[Count]{};

#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__clang__) || defined(__GNUC__)
__attribute__((noinline))
#endif
inline void EmitLogLine(unsigned frame, unsigned mode, const char* ev_name, unsigned long long n, unsigned bind,
                        const ImageInfo& a, const ImageInfo& b, unsigned long long bytes, unsigned long long src,
                        unsigned long long c_cand, unsigned long long c_split, unsigned long long c_mis,
                        unsigned long long c_merge, unsigned long long c_ref, unsigned long long c_stale) {
    if (!Log()) return;
    using U = unsigned long long;
    std::fprintf(stderr,
        "WG_R8 frame=%u mode=%u event=%s n=%llu bind=%u addr=%llx req=%llu/%u/%u/%u/%llx got=%llu/%u/%u/%u/%llx "
        "origin=%llx bytes=%llu src0=%llx candidates=%llu splits=%llu mismatches=%llu merges=%llu refused=%llu stale=%llu\n",
        frame,mode,ev_name,n,bind,U(a.data.address),
        U(a.data.size),unsigned(a.resources.levels),unsigned(a.resources.layers),unsigned(a.tile_mode),U(a.mip_layout[0].offset),
        U(b.data.size),unsigned(b.resources.levels),unsigned(b.resources.layers),unsigned(b.tile_mode),U(b.mip_layout[0].offset),
        U(b.data.address+b.mip_layout[0].offset),bytes,src,c_cand,c_split,c_mis,c_merge,c_ref,c_stale);
}

inline void Note(Event event, unsigned frame, unsigned bind, const ImageInfo& a, const ImageInfo& b,
                 unsigned long long bytes = 0, unsigned long long src = 0) {
    static constexpr const char* names[] = {"candidate","split","find","mismatch","detile","merge","refused","stale","buffer"};
    const auto n = counts[event].fetch_add(1, std::memory_order_relaxed) + 1;
    if (event==Candidate || event==Mismatch) pending.store(true,std::memory_order_relaxed);
    if (!Log()) return;
    const bool first_big = b.mip_layout[0].offset && expanded[event].fetch_add(1,std::memory_order_relaxed)<4;
    if (!first_big && n > 8 && (n & (n-1)) && n % 512 != 0) return;
    const auto total = [](Event e) { return static_cast<unsigned long long>(counts[e].load(std::memory_order_relaxed)); };
    EmitLogLine(frame,Mode(),names[event],static_cast<unsigned long long>(n),bind,a,b,bytes,src,
                total(Candidate),total(Split),total(Mismatch),total(Merge),total(Refused),total(Stale));
}

inline bool Separate(const ImageInfo& request, const ImageInfo& cached, unsigned frame, unsigned bind) {
    if (!Mode() || !Conflict(request,cached)) return false;
    Note(Candidate,frame,bind,request,cached);
    if (Mode()!=2) return false;
    Note(Split,frame,bind,request,cached);
    return true;
}

inline void Selected(const ImageInfo& request, const ImageInfo& found, unsigned frame, unsigned bind) {
    if (!Mode()) return;
    if (request.mip_layout[0].offset != found.mip_layout[0].offset && Conflict(request,found)) {
        Note(Mismatch,frame,bind,request,found);
    } else if (Log() && Watched(request)) {
        Note(Find,frame,bind,request,found);
    }
}

inline void DumpSummary() {
    if (!Mode()) return;
    static std::atomic_bool dumped{false};
    if (dumped.exchange(true, std::memory_order_acq_rel)) return;
    const auto total = [](Event e) { return static_cast<unsigned long long>(counts[e].load(std::memory_order_relaxed)); };
    std::fprintf(stderr,
        "WG_R8_SUMMARY mode=%u log=%u candidates=%llu splits=%llu mismatches=%llu merges=%llu refused=%llu stale=%llu\n",
        Mode(), Log() ? 1u : 0u, total(Candidate), total(Split), total(Mismatch),
        total(Merge), total(Refused), total(Stale));
}

// Не использовать copyImage для пары с разными адресами начала mip 0.
// Возвращаем true и при отказе переноса, чтобы не запомнить отсутствие пересечений.
template<class Transfer>
inline bool Route(const ImageInfo& target, const ImageInfo& source, bool source_valid,
                  unsigned frame, Transfer transfer) {
    if (Mode()!=2 || !Conflict(target,source)) return false;
    const auto event = !source_valid ? Stale : (transfer() ? Merge : Refused);
    Note(event,frame,3,target,source);
    return true;
}
} // namespace Libs::Graphics::WgR8
