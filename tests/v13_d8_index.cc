// B.B23. One owner, same lengths, binary keys and a single routing hash.
// A key is the namespace and the full byte string. Check first positions,
// including nonadjacent duplicates in both halves of the merge.
#include "src/base/slice.h"
#include <bit>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <string>
#include <vector>
using tomo::Slice;
#ifdef D8_BASE
#include "d8-original.inc"
#else
#include "src/cmd/distinct_keys.h"
#endif

static bool check(bool exec, const std::vector<Slice>& input,
                  const std::vector<uint32_t>& first) {
    std::vector<uint32_t> storage;
    storage.reserve(input.size());
    uint64_t compared = 0;
#ifdef D8_BASE
    old_filter(exec, input, storage, compared);
#else
    std::vector<bool> duplicate(input.size());
    tomo::distinct_keys(input.size(),
        [&](uint32_t a, uint32_t b) {
            ++compared;
            return tomo::compare_keys(input[a], input[b]);
        },
        [&](uint32_t a, uint32_t b) {
            if (a >= b || duplicate[b] || !input[a].key_eq(input[b])) std::abort();
            duplicate[b] = true;
        });
    for (uint32_t i = 0; i < input.size(); ++i)
        if (!duplicate[i]) storage.push_back(i);
    // Exercise the public adapter too, with non-identity argv indices.
    std::vector<uint32_t> args(input.size());
    std::iota(args.begin(), args.end(), 1);
    args.resize(tomo::first_key_positions(args.data(), args.size(),
        [&](uint32_t arg) { return input.at(arg - 1); }));
    for (auto& arg : args) --arg;
    if (storage != args) std::abort();
#endif
    const uint64_t bound = input.empty() ? 0 : uint64_t(input.size() * std::log2(input.size()));
    const bool ok = storage == first && compared <= bound &&
                    (input.size() <= 1 || compared != 0);
    std::printf("%s %s n=%zu first=%zu positions=%s comparisons=%llu bound=%llu\n",
                ok ? "PASS" : "FAIL", exec ? "EXEC" : "DEL/UNLINK", input.size(), storage.size(),
                storage == first ? "exact" : "wrong", (unsigned long long)compared,
                (unsigned long long)bound);
    return ok;
}
int main() {
    constexpr uint32_t n = 50000;
    std::vector<uint32_t> bytes(n);
    std::vector<Slice> input;
    std::vector<uint32_t> first;
    for (uint32_t i = 0; i < n; ++i) {
        bytes[i] = i;
        first.push_back(input.size());
        input.emplace_back(reinterpret_cast<const char*>(&bytes[i]), sizeof(i));
        if (i % 4 == 0) input.push_back(input.front());
    }
    for (uint32_t i = n; i > 0; i -= 2) input.push_back(input[first[i-1]]);
#ifdef D8_BASE
    const bool del = check(false, input, first);
    const bool exec = check(true, input, first);
    return del && exec ? 0 : 1;
#else
    bool ok = check(false, input, first);
    ok &= check(true, input, first);
    // A command may name an empty key. Keep it distinct from other namespaces.
    ok &= check(true, {Slice("", 0, 1), Slice("", 0, 2), Slice("", 0, 1),
                       Slice("a\0", 2), Slice("a", 1), Slice("a", 1)}, {0, 1, 3, 4});
    ok &= check(true, {}, {});
    ok &= check(true, {Slice("one")}, {0});
    return ok ? 0 : 1;
#endif
}
