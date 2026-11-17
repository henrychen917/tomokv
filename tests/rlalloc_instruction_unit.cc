// Optional single-SET instruction witness; run with Callgrind instrumentation initially off.
// No server or timing loop. Seed one post-grace block so all revisions exercise a cache hit.
#define main store_regression_original_main
#include "store_regression.cc"
#undef main
#include <valgrind/callgrind.h>

__attribute__((noinline)) static void embedded_set(FlatStore& store, Slice key, Slice value) {
    auto* object = store.make_set_string(key, value);
    require(object, "instruction witness allocation");
    require(store.insert(FlatStore::hash_key(key), object) == FlatStore::InsertResult::Inserted,
            "instruction witness replacement");
}
int main() {
    KvBlockCache cache;
    struct Retired {
        void* owner = nullptr;
        void* payload = nullptr;
        size_t capacity = 0;
        ReadLocalRetireSink::ReclaimFn reclaim = nullptr;
    };
    struct Retirements { Retired entries[8]; unsigned count = 0; } retired;
    FlatStore store(64);
    require(store.prepare_read_local(), "instruction witness prepare");
    store.configure_read_local(true, {&retired,
        [](void* ctx, void* owner, void* payload, size_t capacity,
           ReadLocalRetireSink::ReclaimFn reclaim) {
            auto& q = *static_cast<Retirements*>(ctx);
            require(q.count < 8, "instruction witness retirement bound");
            q.entries[q.count++] = {owner, payload, capacity, reclaim};
        }, &cache});
    Slice key("key", 3), value("01234567890123456789012345678901", 32);
    embedded_set(store, key, value);
    const size_t allocation = good_size(kvobj_alloc_size(key.identity(), 32, false, Enc::Raw));
    require(cache.put(alloc_raw(allocation), allocation, KvBlockCache::kMaxBytes),
            "instruction witness seed cache");
    CALLGRIND_START_INSTRUMENTATION;
    CALLGRIND_ZERO_STATS;
    embedded_set(store, key, value);
    CALLGRIND_DUMP_STATS;
    CALLGRIND_STOP_INSTRUMENTATION;
    require(retired.count == 1, "instruction witness displaced object");
    // No readers in this fixture; cleanup is outside the counted region.
    store.clear();
    for (unsigned i = 0; i < retired.count; ++i) {
        auto& entry = retired.entries[i];
        entry.reclaim(entry.owner, entry.payload, entry.capacity);
    }
    cache.release_all();
    std::puts("PASS embedded SET instruction witness");
}
