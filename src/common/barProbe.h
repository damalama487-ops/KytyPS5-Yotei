#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace BarProbe {
uint64_t Now() noexcept;
uint64_t Frequency() noexcept;
// 0 контроль, 1 один запрос, 2 общий фильтр, 3 свободная часть, 4 только края.
inline unsigned AcMode() noexcept {
	static const unsigned n=[] {
		const char* v=std::getenv("KYTY_BDA_AC");
		return v && v[0]>='0' && v[0]<='4' && !v[1] ? unsigned(v[0]-'0') : 0u;
	}();
	return n;
}
inline unsigned Minimum() noexcept {
	const char* s = std::getenv("KYTY_BAR_MIN_BLOCKS");
	unsigned n = 0;
	if (!s || !*s) return 1;
	for (; *s; ++s) {
		if (*s < '0' || *s > '9') return 1;
		n = n * 10 + unsigned(*s - '0');
		if (n > 32) return 1;
	}
	return n ? n : 1;
}
inline thread_local bool inPool = false;
struct Scope {
    bool saved = inPool;
    Scope() {inPool=true;}
    ~Scope() {inPool=saved;}
};
}
