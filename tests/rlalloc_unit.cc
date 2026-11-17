// Real storage and retire-ring bookkeeping, deterministic reader epoch progression.
#define main store_regression_original_main
#include "store_regression.cc"
#undef main
#include "src/core/read_local.h"

struct RetiredBlock {
    void* owner;
    void* payload;
    size_t capacity;
    ReadLocalRetireSink::ReclaimFn reclaim;
};
struct Owner {
    KvBlockCache cache;
    ReadLocalRetireRing ring;
    RetiredBlock entries[ReadLocalRetireRing::kCapacity];
    uint64_t epoch = 1;
    uint64_t reader = 1;
    ReadLocalRetireSink sink() {
        return {this, [](void* ctx, void* owner, void* payload, size_t capacity,
                        ReadLocalRetireSink::ReclaimFn reclaim) {
            auto& q = *static_cast<Owner*>(ctx);
            require(!q.ring.full(), "bounded test retirement");
            q.entries[q.ring.push()] = {owner, payload, capacity, reclaim};
        }, &cache};
    }
    void seal() { if (ring.unsealed) ring.seal(epoch++); }
    void drain() {
        ring.drain_below(reader, [this](uint32_t slot) {
            auto& e = entries[slot];
            e.reclaim(e.owner, e.payload, e.capacity);
        });
    }
    void grace() { seal(); reader = epoch; drain(); }
    uint64_t allocations() {
        cache.publish_counters();
        return cache.counters[KvBlockCache::AllocObject].load() +
               cache.counters[KvBlockCache::AllocExternal].load();
    }
    ~Owner() { cache.release_all(); }
};
static void rlalloc_put(FlatStore& store, const std::string& value) {
    Slice key("key", 3);
    auto* object = store.make_set_string(key, slice(value));
    require(object, "SET allocation");
    require(store.insert(FlatStore::hash_key(key), object) == FlatStore::InsertResult::Inserted,
            "SET publication");
}
int main() {
    bool allocator_free = true;
    for (unsigned size : {64u, 256u, 1024u, 1536u}) {
        Owner owner;
        FlatStore store(64);
        require(store.prepare_read_local(), "prepare armed storage");
        store.configure_read_local(true, owner.sink());
        std::string value(size, 'a');
        rlalloc_put(store, value);
        // Full ring-sized waves reproduce burst reclamation, including external buffers.
        for (unsigned wave = 0; wave < 4; ++wave) {
            const auto before = owner.allocations();
            for (unsigned i = 0; i < ReadLocalRetireRing::kCapacity; ++i) {
                value.resize(size - (i & 1), 'a');  // same class, different logical length
                rlalloc_put(store, value);
            }
            owner.grace();
            if (wave >= 2 && owner.allocations() != before) {
                std::fprintf(stderr, "size=%u wave=%u allocator_calls=%llu\n", size, wave,
                    (unsigned long long)(owner.allocations() - before));
                allocator_free = false;
            }
        }
        owner.cache.publish_counters();
        std::printf("size=%u object_alloc=%llu external_alloc=%llu takes=%llu puts=%llu rejects=%llu\n",
            size, (unsigned long long)owner.cache.counters[KvBlockCache::AllocObject].load(),
            (unsigned long long)owner.cache.counters[KvBlockCache::AllocExternal].load(),
            (unsigned long long)owner.cache.counters[KvBlockCache::Takes].load(),
            (unsigned long long)owner.cache.counters[KvBlockCache::Puts].load(),
            (unsigned long long)owner.cache.counters[KvBlockCache::RejectBound].load());
        auto* pinned = store.find(FlatStore::hash_key(Slice("key", 3)), Slice("key", 3));
        const std::string pinned_bytes(pinned->str_value().p, pinned->str_value().n);
        std::barrier pinned_phase(2);
        std::thread reader([&] {
            pinned_phase.arrive_and_wait();
            pinned_phase.arrive_and_wait();
            require(pinned->str_value() == slice(pinned_bytes),
                    "foreign pinned reader retains complete value");
        });
        pinned_phase.arrive_and_wait();
        for (unsigned i = 0; i < 128; ++i) {
            value[0] = 'b';
            rlalloc_put(store, value);
            owner.seal();
            owner.drain();  // reader remains at the old epoch
            require(pinned->str_value().p[0] == 'a', "pinned reader retains old bytes");
        }
        pinned_phase.arrive_and_wait();
        reader.join();
        owner.grace();  // reader quiescence now permits the pinned object's return
        auto* current = store.find(FlatStore::hash_key(Slice("key", 3)), Slice("key", 3));
        const uint32_t old_class = kv_block_class(current->encoding() == Enc::Extern
            ? good_size(current->vlen) : kvobj_capacity(current));
        std::string changed(2048, 'c');
        rlalloc_put(store, changed);
        owner.grace();
        for (unsigned i = 0; i < 3072; ++i) {
            rlalloc_put(store, changed);
            owner.grace();
            owner.cache.maintain();
        }
        require(owner.cache.class_nodes[old_class] == 0, "unused old class reserve drains");
        allocator_free &= owner.cache.bytes.load() > 0;  // active new class must retain reserve
        for (unsigned i = 0; i < 3072; ++i) owner.cache.maintain();
        require(owner.cache.bytes.load() == 0, "idle reserve drains completely");
        auto* borrowed = store.find(FlatStore::hash_key(Slice("key", 3)), Slice("key", 3));
        const char* borrowed_bytes = borrowed->str_data();
        store.borrow(borrowed_bytes);
        owner.cache.publish_counters();
        const auto puts = owner.cache.counters[KvBlockCache::Puts].load();
        rlalloc_put(store, std::string(2048, 'd'));
        owner.grace();
        owner.cache.publish_counters();
        require(owner.cache.counters[KvBlockCache::Puts].load() == puts,
                "wire-borrowed header and external buffer bypass cache after grace");
        require(borrowed->str_value() == slice(changed), "wire borrow retains external bytes");
        store.unborrow(borrowed_bytes);
        store.clear();
        owner.grace();
    }
    // One reuse in ten maintenance passes, spanning four aging windows.
    // No releases or allocator refills are allowed while this reserve is in use.
    {
        KvBlockCache cache;
        void* block = alloc_raw(64);
        require(cache.put(block, 64, KvBlockCache::kMaxBytes), "seed sparse reserve");
        for (unsigned pass = 0; pass < 4096; ++pass) {
            if (pass % 10 == 0) {
                block = cache.take(64);
                require(block, "sparse SET retains reserve");
                require(cache.put(block, 64, KvBlockCache::kMaxBytes), "return sparse reserve");
            }
            cache.maintain();
        }
        cache.publish_counters();
        require(cache.counters[KvBlockCache::Frees].load() == 0,
                "90/10 reserve has no aging releases");
        for (unsigned pass = 0; pass < 3072; ++pass) cache.maintain();
        require(cache.bytes.load() == 0, "sparse reserve expires when unused");
    }
    // Extended/namespaced key and TTL positional layout is identical to ordinary allocation.
    {
        Owner owner;
        FlatStore store(64);
        require(store.prepare_read_local(), "prepare positional layout test");
        store.configure_read_local(true, owner.sink());
        store.set_cached_now_ms(1);
        std::string key_bytes(260, 'k');
        Slice key(key_bytes.data(), key_bytes.size(), kSingleDatabase ? 0 : 7);
        for (unsigned n : {64u, 256u, 1024u, 1536u}) {
            std::string value(n, 't');
            auto* object = store.make_set_string(key, slice(value), 9000, true);
            require(object && object->key().key_eq(key) && object->expire_at_ms() == 9000 &&
                    object->str_value() == slice(value), "key/TTL/value initialization");
            require(store.insert(FlatStore::hash_key(key), object) == FlatStore::InsertResult::Inserted,
                    "positional layout insertion");
            owner.grace();
        }
        store.clear();
        owner.grace();
    }
    // Bound refusals remain observable and leave freeing to the caller.
    Owner owner;
    void* block = alloc_raw(32);
    require(!owner.cache.put(block, 32, 0), "zero ceiling rejects cache put");
    owner.cache.publish_counters();
    require(owner.cache.counters[KvBlockCache::RejectBound].load() == 1, "bound witness");
    tomo::free_sized(block, 32);
    FlatStore unarmed;
    require(unarmed.prepare_read_local(), "unarmed sidecar prepared");
    unarmed.configure_read_local(false, owner.sink());
    rlalloc_put(unarmed, std::string(1024, 'u'));
    require(owner.allocations() == 0, "unarmed SET bypasses cache counters");
    require(allocator_free, "steady SET allocator calls stop");
    std::puts("PASS rlalloc");
}
