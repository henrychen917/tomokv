// Independent oracle for the layout of a string at the default embed-max, and for what a block takes.
#pragma once
#include "src/store/kvobj.h"

namespace tomo::fit_fixture {
inline size_t usable(size_t n) {
#ifdef TOMO_JEMALLOC
    return n ? nallocx(n, 0) : 0;
#else
    if (!n) return 0;
    if (n <= 8) return 8;
    size_t step = 16, top = 128;
    // A 4096-byte key plus a 4096-byte value and header crosses 8 KiB,
    // as does the first SET eligible for the initial prebuild route.
    for (size_t candidate = 16; candidate <= 16384; candidate += step) {
        if (n <= candidate) return candidate;
        if (candidate == top) { step = top / 4; top *= 2; }
    }
    std::abort();
#endif
}

inline uint32_t longest = 1024;
inline bool fits(size_t n) { return n <= longest; }
inline void set_embed_max(uint32_t bytes) {
    longest = bytes;
    g_embed_max.bytes.store(bytes, std::memory_order_relaxed);
}
}  // namespace tomo::fit_fixture
