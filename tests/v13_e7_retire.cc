// Hold real retirement callbacks between owner operations. The same receipts
// cover a final wire release on either side of grace and a second view built
// while the first is unreachable but still in use.
#define main store_regression_main
#include "tests/store_regression.cc"
#undef main

namespace {
unsigned failures, total;
void check(bool ok, const char* name) {
    ++total;
    failures += !ok;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
}
struct Held {
    struct Item {
        void *owner, *payload;
        size_t aux;
        ReadLocalRetireSink::ReclaimFn reclaim;
    };
    std::vector<Item> pending;
    KvBlockCache blocks;
    FlatStore store;
    Held() {
        require(store.prepare_read_local(), "sidecar");
        store.configure_read_local(true, {this, [](void* ctx, void* owner, void* p,
                                           size_t n, ReadLocalRetireSink::ReclaimFn fn) {
            static_cast<Held*>(ctx)->pending.push_back({owner, p, n, fn});
        }, &blocks});
        require(store.read_local_enabled(), "armed");
    }
    void drain() {
        require(!pending.empty(), "grace was held");
        for (auto& item : pending) item.reclaim(item.owner, item.payload, item.aux);
        pending.clear();
    }
    ~Held() {
        if (!pending.empty()) drain();
        store.configure_read_local(false, {});
        blocks.release_all();
    }
};

void loan(bool early, bool replace) {
    Held f;
    auto& s = f.store;
    const std::string payload(4096, 'a');
    auto* old = put(s, "k", payload);
    const auto bytes = kvobj_size(old);
    const char* p = old->str_data();
    s.borrow(p);
    s.borrow(p);
    if (replace) put(s, "k", "new");
    else require(s.erase(hash("k"), Slice("k")), "erase");
    const auto current = s.object_bytes() + s.size() * FlatStore::kSlotOverheadPerKey;
    const auto resident = s.resident_estimate();
    bool ok = s.accounted_bytes() == current + bytes;
    s.unborrow(p);
    ok &= s.accounted_bytes() == current + bytes;
    if (early) s.unborrow(p);
    f.drain();
    if (!early) {
        ok &= s.accounted_bytes() == current + bytes &&
              !std::memcmp(p, payload.data(), payload.size());
        s.unborrow(p);
    }
    ok &= !s.outstanding_borrows() && s.accounted_bytes() == current &&
          resident == s.resident_estimate() + bytes;
    check(ok, early ? (replace ? "replace release before grace" : "erase release before grace")
                    : (replace ? "replace release after grace" : "erase release after grace"));
}

void idle_bucket(bool capture) {
    Held f;
    auto& s = f.store;
    require(s.configure_maxmemory(true, SIZE_MAX, MaxmemoryPolicy::NoEviction, 1), "clock");
    const auto empty = s.accounted_bytes();
    constexpr int64_t start = 31 * 256000;
    s.set_cached_now_ms(start);
    auto* last = put(s, "last");
    const auto one = empty + kvobj_size(last) + FlatStore::kSlotOverheadPerKey;
    require(s.accounted_bytes() == one, "one charge");
    for (size_t i = 0; i < FlatStore::kMinCap; ++i)
        put(s, std::to_string(i), std::string(128, 'a'));
    if (capture)
        require(s.snapshot_prepare(1, start) == FlatStore::SnapshotWriteResult::Ready &&
                s.snapshot_mark(0, start), "freeze");
    for (size_t i = 0; i < FlatStore::kMinCap; ++i) {
        const auto key = std::to_string(i);
        require(s.erase(hash(key), slice(key)), "erase neighbour");
    }
    // Grace still protects the retired objects, which stay charged under a limit. No separate clock
    // allocation may remain charged on either side of that grace period.
    s.set_cached_now_ms(start + 256000);
    // Other workers read here, and need not report a use in the first second.
    const auto idle = [&] { return s.object_idle_seconds(last) == 255; };
    bool ok = s.memory_use().data() == one && idle();
    f.drain();
    ok &= s.accounted_bytes() == one && idle();
    require(s.erase(hash("last"), Slice("last")), "last");
    ok &= s.memory_use().data() == empty;
    f.drain();
    ok &= s.accounted_bytes() == empty;
    if (capture) s.snapshot_cancel();
    require(s.configure_maxmemory(true, one, MaxmemoryPolicy::NoEviction, 1), "lower");
    auto* value = string_object("last");
    const auto result = s.insert(hash("last"), value);
    if (result != FlatStore::InsertResult::Inserted) kvobj_free(value);
    ok &= result == FlatStore::InsertResult::Inserted && s.accounted_bytes() == one;
    check(ok, capture ? "idle bucket and grace during capture" : "idle bucket and grace");
}

void views() {
    Held f;
    auto& s = f.store;
    const auto base = s.accounted_bytes();
    require(s.prepare_read_local_hash_views(16), "directory");
    auto& cache = *s.hash_view_cache_owner();
    const auto directory = good_size(sizeof(cache)) + HashViewCache::directory_bytes(16) +
                           HashViewCache::candidate_bytes(16);
    const auto charge = s.accounted_bytes();
    check(charge == base + directory, "view directory and candidate scores");
    const auto bytes = good_size(sizeof(HashReadView));
    auto publish = [&] {
        HashViewCache::Grant grant{cache, hash("hash"), 0};
        const auto before = s.accounted_bytes();
        require(s.hash_view_reserve(grant, bytes) && cache.usage().reserved == bytes &&
                s.accounted_bytes() == before + bytes, "reserved before allocation");
        auto* data = alloc_raw(bytes);
        require(data, "view");
        auto* v = new (data) HashReadView{};
        v->key_hash = hash("hash");
        v->allocation = bytes;
        s.hash_view_publish(grant, v);
        require(!cache.usage().reserved && s.accounted_bytes() == before + bytes,
                "grant transferred once");
    };
    publish();
    bool ok = s.accounted_bytes() == charge + bytes;
    s.hash_view_drop(hash("hash"), HashViewDrop::Write);
    ok &= !cache.live.load() && s.accounted_bytes() == charge + bytes;
    publish();
    ok &= s.accounted_bytes() == charge + 2 * bytes;
    f.drain();
    ok &= s.accounted_bytes() == charge + bytes && cache.live.load() == 1;
    s.hash_view_clear_all();
    f.drain();
    check(ok && s.accounted_bytes() == charge, "coexisting generations until grace");
}
}  // namespace

int main() {
    for (bool replace : {false, true})
        for (bool early : {false, true}) loan(early, replace);
    for (bool capture : {false, true}) idle_bucket(capture);
    views();
    std::printf("%u/%u passed\n", total - failures, total);
    return failures != 0;
}
