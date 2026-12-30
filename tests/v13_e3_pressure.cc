// An exact occupied prefix makes a missed sample distinguishable from an
// empty victim set. Exercise the same admission and periodic APIs on PRE.
#define main store_regression_main
#include "store_regression.cc"
#undef main

template <class Store>
constexpr bool counted = requires(const Store& s) { s.calendar_stats(); };

template <class Store>
static uint64_t visits(const Store& s) {
    if constexpr (counted<Store>)
        return s.calendar_stats().victim_slots.load(std::memory_order_relaxed);
    return 0;  // PRE has no visit counter
}

// What counts against the limit: not the pins' own records.
template <class Store>
static size_t charged(const Store& s) {
    if constexpr (requires { s.charged_bytes(); }) return s.charged_bytes();
    else return s.accounted_bytes();
}

static bool pressure(bool armed, bool periodic, bool all_pinned, uint64_t& exhausted) {
    constexpr uint32_t samples = 16;  // K.D3 regression window
    constexpr uint32_t prefix = kGenthreadExBatchOps;
    constexpr uint32_t cap = FlatStore::kMinCap;
    static_assert(prefix >= samples && (prefix + 1) * 100 < cap * FlatStore::kLoadPct);
    const auto keys = keys_at_slots(cap, 0, prefix + 1, "pin-");
    FlatStore s(cap);
    arm(s, armed);
    s.set_cached_now_ms(100);
    s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::AllKeysRandom, samples);
    for (const auto& key : keys) put(s, key);
    require(!s.rehashing() && s.capacity() == cap, "fixed primary slots");
    const uint32_t pins = prefix + all_pinned;
    for (uint32_t i = 0; i < pins; ++i)
        require(s.atomic_script_pin(hash(keys[i]), slice(keys[i])), "pressure pin");
    // Rewind after observing a real draw. Seed 1 misses the sole free
    // resident in both periodic visits. The visit limits below require
    // the fallback to consume exactly one full prefix and then one slot.
    auto* first = FlatStoreRegressionTest::first_lru_candidates(s, 1).first;
    require(!first->key().key_eq(slice(keys.back())), "first sample was pinned");
    s.configure_maxmemory(true, charged(s) - 1, MaxmemoryPolicy::AllKeysRandom, samples);
    deletes.clear();
    bool found;
    const auto probe = visits(s);
    if (periodic) {
        require(!s.evict_over_limit() && deletes.empty() && s.size() == keys.size(),
                "first periodic visit leaves pins undisturbed");
        const auto cut = visits(s);
        if constexpr (counted<FlatStore>)
            require(cut - probe >= samples + prefix &&
                    cut - probe <= samples * FlatStore::kSampleProbeAttempts + prefix,
                    "failed sample and bounded prefix");
        found = s.evict_over_limit() == 1;
        if constexpr (counted<FlatStore>)
            require(visits(s) - cut >= samples + (all_pinned ? prefix : 1) &&
                    visits(s) - cut <= samples * FlatStore::kSampleProbeAttempts + prefix,
                    "second visit resumes the tour");
    } else {
        found = s.budget_admit(Slice("new"));
    }
    for (uint32_t i = 0; i < pins; ++i) {
        require(s.find_resident(hash(keys[i]), slice(keys[i])), "pinned identity retained");
        s.atomic_script_unpin(hash(keys[i]), slice(keys[i]));
    }
    const auto examined = visits(s) - probe;
    if constexpr (counted<FlatStore>) {
        // Identical sample traces must differ only in the unvisited suffix
        // of the fallback tour. A lucky sample cannot pass this check.
        if (all_pinned) exhausted = examined;
        else require(examined + (cap - prefix - 1) == exhausted, "exact suffix saved");
    }
    const auto expected = all_pinned ? std::vector<std::string>{}
                                     : std::vector<std::string>{keys.back()};
    const bool ok = found == !all_pinned && deletes == expected && s.size() == pins;
    std::printf("%s %s %s pins=%u free=%u slots=%lu deletes=%zu\n",
                ok ? "PASS" : "FAIL", armed ? "armed" : "owner",
                periodic ? "periodic" : "admission", pins, !all_pinned, examined, deletes.size());
    return ok;
}

int main() {
    bool ok = true;
    for (bool armed : {false, true})
        for (bool periodic : {false, true})
        {
            uint64_t exhausted = 0;
            for (bool all_pinned : {true, false})
                ok &= pressure(armed, periodic, all_pinned, exhausted);
        }
    return !ok;
}
