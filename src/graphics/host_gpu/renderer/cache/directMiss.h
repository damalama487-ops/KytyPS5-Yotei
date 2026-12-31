#pragma once
#include <cstdint>
#include <cstdio>

namespace YoteiDirectMiss {
using U = unsigned long long;
constexpr U base[2] = {0x502ea70000ull, 0x502ef5c000ull};
constexpr U width = 992ull << 10;
constexpr bool hits(U a, U n, U b) {
	return n && a < b + width && (a >= b || n > b - a);
}
constexpr bool target(U a, U n) {
	return hits(a,n,base[0]) || hits(a,n,base[1]);
}
struct Event {
	const char* step;
	U tick, start, size, x, y, z, w, leap;
};
struct Side {
	U first{}, last{}, ticks{}, bytes{}, end{}, count{};
	const char* reason = "pending";
	Event history[48]{};
	void reset() { first = last = ticks = bytes = end = 0; reason = "pending"; }
	void record(Event e) {
		// Сохраняем начало загрузки и последние решения, даже при долгом отказе.
		history[count < 16 ? count : 16 + (count-16)%32] = e;
		++count;
	}
};
struct Output {
	std::FILE* file;
	char name[128];
	bool ok;
	template<class... A> void detail(const char* fmt, A... args) {
		std::fprintf(stderr,fmt,args...);
		if (file && std::fprintf(file,fmt,args...) < 0) ok = false;
	}
	void open();
	void finish(U frame,U tick,U i,const Side& s,unsigned mode,unsigned slots,U used);
};
struct Watch {
	Side sides[2]{};
	bool done{}, armed{}, pairChecked{};
	U waitingSince{};
	unsigned waitingFor{2};
	void note(const char* step,U t,U a,U n,U x=0,U y=0,U z=0,U w=0,U leap=0) {
		if (done || !target(a,n)) return;
		for (unsigned i=0;i<2;++i)
			if (hits(a,n,base[i])) sides[i].record({step,t,a,n,x,y,z,w,leap});
	}
	void reject(const char* step,U t,U a,U n,U hot=0,U gpu=0,U x=0,U y=0) {
		if (done || !target(a,n)) return;
		note(step,t,a,n,hot,gpu,x,y);
		for (unsigned i=0;i<2;++i)
			if (hits(a,n,base[i]) && a+n == sides[i].end) sides[i].reason = step;
	}
	void unmap(U t,U a,U n) {
		if (done || !target(a,n)) return;
		note("unmap",t,a,n);
		for (unsigned i=0;i<2;++i) if (hits(a,n,base[i])) sides[i].reset();
	}
	template<class Copies> void upload(U t,U a,U n,const Copies& copies,U minSize,U maxSize,U minCopy) {
		if (done || !target(a,n)) return;
		for (unsigned i=0;i<2;++i) {
			auto& s=sides[i];
			const U b=base[i];
			if (!hits(a,n,b)) continue;
			U total=0,bytes=0,low=n,high=0;
			for (const auto& c: copies) {
				total+=c.size;
				const U p=a+c.dstOffset, q=p+c.size;
				if (!hits(p,c.size,b)) continue;
				bytes+=(q<b+width?q:b+width)-(p>b?p:b);
				if (c.dstOffset<low) low=c.dstOffset;
				if (q-a>high) high=q-a;
			}
			if (!bytes) continue;
			if (s.ticks && t>s.last+8) s.reset();
			if (!s.ticks) s.first=t;
			if (!s.ticks || s.last!=t) ++s.ticks;
			s.last=t;
			s.bytes+=bytes;
			s.end=a+n;
			s.reason=n<minSize?"too_small":n>maxSize?"oversize":total<minCopy?"tiny_copy":"pending";
			s.record({s.reason,t,a,n,bytes,low,high,copies.size(),0});
		}
	}
	template<class Ranges> void poll(U t,U frame,unsigned mode,const Ranges& ranges,unsigned slots,U used) {
		if (done || !mode) return;
		if (pairChecked && !sides[0].ticks && !sides[1].ticks) {
			waitingFor=2;
			return;
		}
		if (!armed) {
			armed=true;
			std::fprintf(stderr,"DIRECT_AUTO_WATCH version=1 mode=%u a=0x%llx b=0x%llx grace_gc=48 min_ticks=18 min_bytes=2097152 grace_from=unpaired\n",
			             mode,base[0],base[1]);
		}
		bool active[2]{};
		for (const auto& r: ranges) {
			if (!r.active || r.refused || r.slot_free) continue;
			for (unsigned i=0;i<2;++i) if (r.start<=base[i] && base[i]<r.end) active[i]=true;
		}
		// В архивах иногда видно лишь отсутствие второго перевода. Это повод
		// проверить прогон, но без копирований тревожить игрока рано.
		// Время до появления первого Direct не относится к задержке его пары.
		// Отсчёт нужен и при повторной потере после первого pair=active.
		const unsigned missing=active[0]==active[1] ? 2u : (active[0]?1u:0u);
		if (missing!=waitingFor) { waitingFor=missing; waitingSince=t; }
		if (!pairChecked) {
			if (active[0] && active[1]) {
				std::fprintf(stderr,"DIRECT_AUTO_WATCH pair=active frame=%llu gc=%llu\n",frame,t);
				pairChecked=true;
			} else if (active[0] || active[1]) {
				if (t>=waitingSince+120) {
					const auto& h=sides[missing];
					std::fprintf(stderr,"DIRECT_AUTO_SUSPECT frame=%llu gc=%llu addr=0x%llx peer=0x%llx reason=unpaired last_decision=%s copy_ticks=%llu bytes=%llu events=%llu\n",
					             frame,t,base[missing],base[1-missing],h.reason,h.ticks,h.bytes,h.count);
					std::fflush(stderr);
					pairChecked=true;
				}
			}
		}
		for (unsigned i=0;i<2;++i) {
			auto& s=sides[i];
			if (active[i] || t>s.last+8) { s.reset(); continue; }
			// Пропуск пары подтверждаем по продолжающейся работе обычного пути.
			if (missing!=i || t<waitingSince+48 || s.ticks<18 || t<s.first+48 || s.bytes<(2ull<<20) || t>s.last+3) continue;
			done=true;
			Output out{};
			out.open();
			for (unsigned j=0;j<2;++j) {
				const auto& h=sides[j];
				for (U k=0;k<h.count;++k) {
					if (k==16 && h.count>48) k=h.count-32;
					const auto& e=h.history[k<16?k:16+(k-16)%32];
					out.detail("DIRECT_AUTO_DETAIL base=0x%llx seq=%llu gc=%llu step=%s addr=0x%llx size=%llu x=%llu y=%llu z=%llu w=%llu leap=%llu\n",
					           base[j],k,e.tick,e.step,e.start,e.size,e.x,e.y,e.z,e.w,e.leap);
				}
			}
			for (const auto& r: ranges) if (!r.slot_free)
				out.detail("DIRECT_AUTO_DETAIL range=0x%llx-0x%llx active=%u refused=%u auto=%u last=%llu\n",
				           U(r.start),U(r.end),unsigned(r.active),unsigned(r.refused),unsigned(r.auto_promoted),U(r.last_use_tick));
			out.finish(frame,t,i,s,mode,slots,used);
			return;
		}
	}
};
} // namespace YoteiDirectMiss
