// Bounded construction and reuse checks; real FlatStore and both database images.
#define main store_regression_original_main
#include "store_regression.cc"
#undef main
#include "src/cmd/command.h"

static size_t oracle_size(size_t bytes) {
    if (!bytes) return 0;
#ifdef TOMO_JEMALLOC
    // Ask the allocator, independently of production good_size arithmetic.
    return nallocx(bytes, 0);
#else
    if (bytes <= 8) return 8;
    size_t step = 16, top = 128;
    for (size_t candidate = 16; candidate <= 8192; candidate += step) {
        if (bytes <= candidate) return candidate;
        if (candidate == top) { step = top / 4; top *= 2; }
    }
    require(false, "oracle table bound");
    return 0;
#endif
}

static void put(FlatStore& store, Slice key, uint32_t n) {
    std::string bytes(n, 'v');
    const auto h = FlatStore::hash_key(key);
    const auto result = store.try_overwrite(h, key, Slice(bytes));
    if (result == FlatStore::OverwriteResult::Updated) return;
    require(result == FlatStore::OverwriteResult::NotPossible, "overwrite admission");
    auto* object = store.make_set_string(key, Slice(bytes));
    require(object != nullptr, "build");
    require(store.insert(h, object) == FlatStore::InsertResult::Inserted, "install");
}
int main(int argc, char** argv) {
    const unsigned only = argc > 1 ? std::strtoul(argv[1], nullptr, 10) : 101;
    for (unsigned percent : {0u, 10u, 25u, 50u, 100u}) {
        if (only != 101 && percent != only) continue;
        for (uint32_t ns : {0u, 1u}) {
            if (kSingleDatabase && ns) continue;
            for (uint32_t k : {16u, 255u}) {
                std::string name(k, 'k');
                const Slice key(name.data(), k, ns);
                for (bool ttl : {false, true}) {
                    for (uint32_t edge : {193u, 224u, 256u, 320u, 384u, 448u, 512u,
                                          640u, 768u, 896u, 1024u, 1025u}) {
                        for (uint32_t n : {edge - 1, edge, edge + 1}) {
                            // 0: no limit; 1: ample headroom; 2: over the limit. Under any limit
                            // nothing above 192 bytes is embedded, whatever the budget.
                            for (int limit : {0, 1, 2}) {
                                const bool maxmemory = limit != 0;
                                FlatStore store(16);
                                store.set_embed_budget(percent);
                                if (maxmemory) store.configure_maxmemory(true, limit == 1 ? 1u << 30 : 0, MaxmemoryPolicy::NoEviction, 5);
                                const size_t header = 8 + (key.identity() >= 255 ? 4 : 0) + (ttl ? 8 : 0) + k;
                                const size_t one = oracle_size(header + n);
                                const size_t two = oracle_size(header + sizeof(void*)) + oracle_size(n);
                                const bool expected = n <= 192 || (!maxmemory && n <= 1024 &&
                                    (one <= two || 100 * (one - two) <= two * percent));
                                std::string bytes(n, 'v');
                                auto* object = store.make_set_string(key, Slice(bytes), ttl ? 123456 : -1);
                                require(object && (object->encoding() == Enc::Raw) == expected, "budget encoding oracle");
                                require(object->str_value() == Slice(bytes), "budget value bytes");
                                if (!percent && n > kEmbedThreshold && kvobj_size(object) > two) {
                                    std::fprintf(stderr, "footprint ns=%u key=%u ttl=%u n=%u encoding=%u actual=%zu two=%zu one=%zu\n", ns, k, ttl, n, unsigned(object->encoding()), kvobj_size(object), two, one);
                                    require(false, "zero budget accounted footprint");
                                }
                                store.discard_set_value(object);
                            }
                        }
                    }
                }
            }
        }
        FlatStore published(16);
        published.set_embed_budget(percent);
        require(published.embed_fit_stats().embed_budget_published.load() == percent,
                "effective budget publication");
    }
    // Simulate owner publication to several independent shard stores. Published objects
    // retain their encoding, while the next allocation sees the new setting immediately.
    for (unsigned sid = 0; sid < 4; ++sid) {
        FlatStore store(16);
        const Slice key("0123456789abcdef", 16);
        const auto h = FlatStore::hash_key(key);
        store.set_embed_budget(0);
        put(store, key, 512);
        auto* existing = store.find(h, key);
        require(existing->encoding() == Enc::Extern, "zero budget installed");
        store.set_embed_budget(50);
        require(existing == store.find(h, key) && existing->encoding() == Enc::Extern,
                "live change retains existing object");
        auto* next = store.make_set_string(key, Slice(std::string(512, 'x')));
        require(next && next->encoding() == Enc::Raw, "live change next construction");
        require(store.insert(h, next) == FlatStore::InsertResult::Inserted, "live replacement");
        require(store.embed_fit_stats().embed_budget_published.load() == 50, "observer budget");
        require(store.embed_fit_stats().embed_budget.load() > 0, "budget mechanism counter");
    }
    {
        // No budget overrides a memory limit: every percentage builds the v1.0 layout.
        FlatStore store(16);
        const Slice key("0123456789abcdef", 16);
        store.configure_maxmemory(true, 1u << 30, MaxmemoryPolicy::AllKeysLru, 5);
        for (unsigned percent : {0u, 25u, 50u, 100u}) {
            store.set_embed_budget(percent);
            for (uint32_t n : {193u, 512u, 1024u}) {
                auto* next = store.make_set_string(key, Slice(std::string(n, 'x')));
                require(next && next->encoding() == Enc::Extern, "maxmemory overrides every budget");
                store.discard_set_value(next);
            }
        }
    }
    std::puts("embedbudget: PASS");
}
