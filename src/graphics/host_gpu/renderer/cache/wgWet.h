// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstdint>
#include <cstdlib>

namespace Libs::Graphics::WgWet {
using U = uint64_t;
constexpr U shader = 0x84f5a0d3f1b8fe6aull;
constexpr U rewrite = 0xb25b01ff1361e795ull;
constexpr U size = 0x400000, meta_size = 0x10000;
inline unsigned Mode() {
    static const unsigned mode=[] {
        const auto* v=std::getenv("KYTY_WG_WET_CLEAR");
        return v && (v[0]=='1'||v[0]=='2') && !v[1] ? unsigned(v[0]-'0') : 0u;
    }();
    return mode;
}
constexpr bool Target(U hash, unsigned slot, bool compare, bool written) {
    return hash==shader && slot==6 && compare && !written;
}
enum Reason : unsigned { Off, Shape, NoClear, Unproven, Changed, UnknownZ, Dirty, Observe, Apply, Count };
struct State {
    // Состояние принадлежит записи HTILE. Image::serial уникален даже при повторном
    // использовании адреса и слота. content_serial отдельно проверяет версию данных.
    U owner=0, base=0;
    U serial=0;
    unsigned stamp=0;
    bool zero=false;
    constexpr void Bind(U image,U address) {
        if (!image || !address || owner!=image || base!=address) *this={};
        if (image && address) { owner=image; base=address; }
        // Новая привязка цели отменяет предыдущее решение о записи.
        serial=0;
    }
    constexpr void Draw(U address,unsigned depthBits) {
        serial=0;
        zero=owner && base==address && depthBits==0;
    }
    constexpr void Arm(U bytes,U hash,unsigned frame,U version) {
        serial=owner && bytes==meta_size && hash==rewrite ? version : 0;
        stamp=frame;
    }
    constexpr Reason Check(unsigned mode, U address, U image, unsigned frame, U version,
                 bool shape, bool pending, bool dirty) const {
        if (!mode) return Off;
        if (!owner || owner!=image || base!=address || !shape) return Shape;
        if (!pending) return NoClear;
        if (!serial || stamp!=frame) return Unproven;
        if (serial!=version) return Changed;
        if (!zero) return UnknownZ;
        if (dirty) return Dirty;
        return mode==2 ? Apply : Observe;
    }
    template<class Meta, class Clear, class Notify>
    constexpr void Consume(Reason why, Meta& m, Clear clear, Notify notify) {
        if (why!=Apply || !serial || !m.SliceCleared(0)) return;
        clear();
        // То же состояние среза 0, что после TouchMeta(...,0,false). Блокировка уже взята.
        m.SetSlice(0,false);
        m.clear_mask &= ~U{1};
        m.diverged &= ~U{1};
        serial=0;
        notify();
    }
};
} // namespace Libs::Graphics::WgWet
