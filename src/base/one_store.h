// Neighbouring fields that are read back as one word right after they were written.
#pragma once
#include <cstdint>
#include <cstring>

namespace tomo {

// Writes them with one store. A load that covers several earlier stores cannot be served from the
// store queue: it waits until all of them, and every store before them, have reached the cache. Where
// one of those goes to a line that another core wrote last, that takes several hundred cycles.
[[gnu::always_inline]] inline void store_word(void* fields, uint64_t word) {
    // The compiler would otherwise store only the part that it does not know to be there already.
    asm("" : "+r"(word));
    std::memcpy(fields, &word, sizeof(word));
}

}  // namespace tomo
