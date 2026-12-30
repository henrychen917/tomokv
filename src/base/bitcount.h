// The number of bits that are set in a run of bytes, for BITCOUNT, short or in slices.
//
// Written one word per round it is a loop of 17 bytes, and where the linker puts that across a cache line it
// runs at half the speed: 47 or 85 microseconds a megabyte here, by chance, with every build. Eight words per
// round are as fast at every place, and faster than that. A processor that counts in vectors does it in a
// quarter of the time, a short string included: the last vector is masked, there is no tail.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__AVX512VPOPCNTDQ__) && defined(__AVX512BW__)
#include <immintrin.h>
#endif

namespace tomo {

inline uint64_t count_bits(const uint8_t* bytes, size_t length) {
#if defined(__AVX512VPOPCNTDQ__) && defined(__AVX512BW__)
    __m512i sum = _mm512_setzero_si512();
    for (; length >= 64; bytes += 64, length -= 64)
        sum = _mm512_add_epi64(sum, _mm512_popcnt_epi64(_mm512_loadu_si512(bytes)));
    if (length)
        sum = _mm512_add_epi64(
            sum, _mm512_popcnt_epi64(_mm512_maskz_loadu_epi8((uint64_t{1} << length) - 1, bytes)));
    return static_cast<uint64_t>(_mm512_reduce_add_epi64(sum));
#else
    uint64_t count = 0;
    for (; length >= 64; bytes += 64, length -= 64) {
        uint64_t word[8];
        std::memcpy(word, bytes, sizeof(word));
        count += __builtin_popcountll(word[0]) + __builtin_popcountll(word[1]) +
                 __builtin_popcountll(word[2]) + __builtin_popcountll(word[3]) +
                 __builtin_popcountll(word[4]) + __builtin_popcountll(word[5]) +
                 __builtin_popcountll(word[6]) + __builtin_popcountll(word[7]);
    }
    while (length) {
        uint64_t word = 0;
        const size_t n = length < sizeof(word) ? length : sizeof(word);
        std::memcpy(&word, bytes, n);
        count += __builtin_popcountll(word);
        bytes += n;
        length -= n;
    }
    return count;
#endif
}

}  // namespace tomo
