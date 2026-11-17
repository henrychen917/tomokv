// Deterministic hints and poisoned retirement, using the real store and sink contract.
#include <cstddef>
#include <cstdint>
#include <vector>
static std::vector<void*> block_hints;
static uint64_t key_hints;
#define TOMO_RLWRITE_BLOCK_WITNESS(p) block_hints.push_back(p)
#define TOMO_RLWRITE_KEY_WITNESS(p) (++key_hints)
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
// Intrusive return may STORE its node after grace. Permit those stores only at
// that boundary, after every metadata/borrow decision, leaving the rest poisoned.
#define TOMO_RLWRITE_RECLAIM_STORE_WITNESS(p, n) __asan_unpoison_memory_region(p, 16)
#endif
#define main store_regression_original_main
#include "store_regression.cc"
#undef main

struct Pending {
    void* owner; void* payload; size_t auxiliary; ReadLocalRetireSink::ReclaimFn reclaim;
};
int main() {
    KvBlockCache cache;
    std::vector<Pending> pending;
    FlatStore store(64);
    require(store.prepare_read_local(), "prepare local writes");
    store.configure_read_local(true, {&pending,
        [](void* ctx, void* owner, void* payload, size_t auxiliary,
           ReadLocalRetireSink::ReclaimFn reclaim) {
            static_cast<std::vector<Pending>*>(ctx)->push_back({owner, payload, auxiliary, reclaim});
        }, &cache});
    // Pop-time lookahead announces exactly the next LIFO block; accounting and
    // eligibility are unchanged. There is no reservation or change of reuse order.
    void* blocks[3];
    for (auto& p : blocks) {
        p = alloc_raw(64);
        require(cache.put(p, 64, KvBlockCache::kMaxBytes), "seed lookahead");
    }
    for (unsigned i = 3; i; --i) {
        require(cache.take(64) == blocks[i - 1], "unchanged LIFO takes");
        if (i > 1) require(!block_hints.empty() && block_hints.back() == blocks[i - 2],
                           "announced block is next take");
    }
    require(cache.bytes.load() == 0 && cache.class_nodes[kv_block_class(64)] == 0 &&
            cache.class_takes[kv_block_class(64)] == 3, "lookahead accounting");
    for (auto p : blocks) tomo::free_sized(p, 64);
    std::string key(260, 'k'), value(1536, 'v');
    auto put = [&](const std::string& v) {
        auto* object = store.make_set_string(slice(key), slice(v));
        require(object && store.insert(hash(key), object) == FlatStore::InsertResult::Inserted,
                "publish immutable string");
        return object;
    };
    auto* old = put(value);
    uint64_t lines = 0, writes = 0;
    store.prefetch_weave_value(old, slice(key), true, value.size(), lines, writes);
    require(lines == 0 && writes == 0 && key_hints >= 4,
            "armed SET hints key lines and no old value");
    // Unarmed uses exactly the existing value-line cap and intent test.
    FlatStore unarmed;
    auto* ordinary = unarmed.make_set_string(slice(key), slice(value));
    require(unarmed.insert(hash(key), ordinary) == FlatStore::InsertResult::Inserted, "unarmed fixture");
    lines = writes = 0;
    unarmed.prefetch_weave_value(ordinary, slice(key), true, value.size(), lines, writes);
    require(lines == 17 && writes == 17, "unarmed hint cap and write intent unchanged");
    const size_t capacity = kvobj_capacity(old);
    void* external = old->external_ptr();
    put(std::string(1536, 'w'));
    require(pending.size() == 1 && pending[0].payload == old, "original payload retired once");
#if defined(__SANITIZE_ADDRESS__)
    __asan_poison_memory_region(old, capacity);
#endif
    auto e = pending.front(); pending.clear();
    e.reclaim(e.owner, e.payload, e.auxiliary);
    cache.publish_counters();
    require(cache.counters[KvBlockCache::StringReclaims].load() == 1, "metadata reclaim fired");
#if defined(__SANITIZE_ADDRESS__)
    __asan_unpoison_memory_region(old, capacity);
#endif
    require(cache.take(capacity) == old, "poisoned object returned after grace");
    require(cache.take(good_size(value.size())) == external, "external ownership captured");
    tomo::free_sized(old, capacity); tomo::free_sized(external, good_size(value.size()));
    // Repeat the poisoned-header proof for embedded strings and integers, with
    // extended namespaced keys and reserved TTL positioning.
    for (unsigned length : {0u, 64u, 128u}) {
        std::string other = key + std::to_string(length);
        Slice k(other.data(), other.size(), kSingleDatabase ? 0 : 7);
        auto* retired = length ? store.make_set_string(k, slice(std::string(length, 'a')), -1, true)
                               : store.make_set_int(k, 123, -1, true);
        const size_t bytes = kvobj_capacity(retired);
        require(store.insert(FlatStore::hash_key(k), retired) == FlatStore::InsertResult::Inserted,
                "raw/int poison fixture");
        auto* replacement = store.make_set_string(k, Slice("next"));
        require(store.insert(FlatStore::hash_key(k), replacement) == FlatStore::InsertResult::Inserted,
                "raw/int immutable replacement");
        require(pending.size() == 1, "one raw/int retirement");
#if defined(__SANITIZE_ADDRESS__)
        __asan_poison_memory_region(retired, bytes);
#endif
        auto r = pending.front(); pending.clear();
        r.reclaim(r.owner, r.payload, r.auxiliary);
#if defined(__SANITIZE_ADDRESS__)
        __asan_unpoison_memory_region(retired, bytes);
#endif
        require(cache.take(bytes) == retired, "raw/int reclaimed without header decode");
        tomo::free_sized(retired, bytes);
    }
    store.clear();
    for (auto e : pending) e.reclaim(e.owner, e.payload, e.auxiliary);
    cache.release_all();
    std::puts("PASS rlwrite hints, allocation order, poisoned string reclamation");
}
