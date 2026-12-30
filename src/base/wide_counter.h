// Wide arithmetic is private to the writer or the reporting thread. There
// are no 16-byte shared atomics or conversions through a floating-point
// representation when printing cumulative counts.
#pragma once
#include <cstdint>
#include <string>

namespace tomo {
using WideCount = __uint128_t;
inline std::string count_string(WideCount value) {
    if (value <= UINT64_MAX) return std::to_string(uint64_t(value));
    char digits[sizeof(WideCount) * 3];
    auto* end = digits + sizeof(digits);
    auto* p = end;
    do {
        *--p = char('0' + value % 10);
        value /= 10;
    } while (value);
    return {p, end};
}
}  // namespace tomo
