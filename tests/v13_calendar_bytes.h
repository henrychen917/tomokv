// Independent D9 price model for dense ids 1..size, including the holes
// refilled after deleting the highest ids first. Every name is eight bytes
// so even a supplied hash equal to the canonical one has an external copy.
#pragma once
#include "src/store/flatstore.h"

namespace tomo {
struct CalendarBytes {
    static size_t filings(size_t n) {
#ifdef TOMO_D9_BASE
        return n * good_size(sizeof(ExpireIndex::Entry) + 8);
#else
        struct Name { uint64_t hash; uint32_t length; };
        struct Page { uint64_t mask[4]; void* entries; unsigned used; };
        struct Directory { uint64_t mask[4]; void* child[256]; unsigned used; };
        static_assert(sizeof(ExpireIndex::Entry) == 24);
        const size_t names = n * good_size(sizeof(Name) + 8);
        const size_t pages = (1 + n / 256) * (good_size(256 * 24) + good_size(sizeof(Page)));
        const size_t directories = (2 + n / 65536 + n / 16777216) * good_size(sizeof(Directory));
        return names + pages + directories;
#endif
    }
#ifdef TOMO_D9_BASE
    static constexpr size_t word = sizeof(void*);
#else
    static constexpr size_t word = sizeof(uint32_t);
#endif
    const ExpireIndex& index;
    const size_t wheel;
    CalendarBytes(const ExpireIndex& e, size_t floor)
        : index(e), wheel(e.memory_bytes() - floor * word - filings(1)) {}
    size_t operator()() const {
        return (index.memory_bytes() - wheel - filings(index.size())) / word;
    }
};
} // namespace tomo
