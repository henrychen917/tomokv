#pragma once
#include "../base/slice.h"
#include <algorithm>
#include <memory>

namespace tomo {

// Equality is exactly Slice::key_mem_eq, even when all routing hashes collide.
inline int compare_keys(Slice a, Slice b) {
    if (a.identity() != b.identity()) return a.identity() < b.identity() ? -1 : 1;
    return a.n ? std::memcmp(a.p, b.p, a.n) : 0;
}

// Merge disjoint runs of original positions. Collapse ties during the merge,
// so no second pass comparing neighbouring keys is needed. Each half is
// already distinct and the left representative always has the earlier index.
// At most n - 1 comparisons per merge and two uint32_t arrays of scratch.
template<class Compare, class Duplicate>
void distinct_keys(uint32_t count, Compare compare, Duplicate duplicate) {
    if (count < 2) return;
    if (count == 2) {
        if (compare(0, 1) == 0) duplicate(0, 1);
        return;
    }
    auto scratch = std::make_unique_for_overwrite<uint32_t[]>(size_t(count) * 2);
    auto* order = scratch.get();
    auto* tmp = order + count;
    auto merge = [&](auto& self, uint32_t begin, uint32_t end) -> uint32_t {
        if (end - begin == 1) {
            order[begin] = begin;
            return end;
        }
        const uint32_t mid = begin + (end - begin) / 2;
        const uint32_t left = self(self, begin, mid);
        const uint32_t right = self(self, mid, end);
        uint32_t i = begin, j = mid, out = begin;
        while (i < left && j < right) {
            const int cmp = compare(order[i], order[j]);
            if (!cmp) duplicate(order[i], order[j]);
            tmp[out++] = cmp <= 0 ? order[i] : order[j];
            i += cmp <= 0;
            j += cmp >= 0;
        }
        while (i < left) tmp[out++] = order[i++];
        while (j < right) tmp[out++] = order[j++];
        std::copy(tmp + begin, tmp + out, order + begin);
        return out;
    };
    merge(merge, 0, count);
}

// Positions are argument or scatter indices. UINT32_MAX cannot index a
// uint32_t-sized argument list. The surviving positions stay in input order.
template<class KeyAt>
uint32_t first_key_positions(uint32_t* positions, uint32_t count, KeyAt key_at) {
    if (count < 2) return count;
    distinct_keys(count, [&](uint32_t a, uint32_t b) {
        return compare_keys(key_at(positions[a]), key_at(positions[b]));
    }, [&](uint32_t, uint32_t b) { positions[b] = UINT32_MAX; });
    return std::remove(positions, positions + count, UINT32_MAX) - positions;
}

}  // namespace tomo
