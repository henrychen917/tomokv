// Owner-only receipts. The allocation oracle uses the change in live jemalloc
// bytes on erase, compensating only for the store's independently sized table.
#include "v13_local_fixture.h"
#include "src/cmd/cmdmeta.h"
using namespace data_test;
namespace {
const Slice key("k", 1);
const auto hash = FlatStore::hash_key(key);
const std::string big(4096, 'v');
using Policy = MaxmemoryPolicy;
using Insert = FlatStore::InsertResult;
void limit(FlatStore& s, size_t bytes, Policy p = Policy::NoEviction) {
    require(s.configure_maxmemory(true, bytes, p, 1), "enable quota");
}
struct Cache {
    KvBlockCache blocks;
    void arm(FlatStore& s) {
        require(s.prepare_read_local(), "RL sidecar");
        s.configure_read_local(true, {nullptr,
            [](void*, void* owner, void* p, size_t n, ReadLocalRetireSink::ReclaimFn reclaim) {
                reclaim(owner, p, n);
            }, &blocks});
        require(s.read_local_enabled(), "RL armed");
    }
    ~Cache() { blocks.release_all(); }
};
void loans(Results& out, bool armed, bool replace) {
    Cache cache;
    FlatStore s(FlatStore::kMinCap);
    if (armed) cache.arm(s);
    auto* o = kvobj_new_string(key, Slice(big));
    require(o && s.insert(hash, o) == Insert::Inserted, "loan seed");
    const size_t charge = kvobj_size(o);
    const char* p = o->str_data();
    s.borrow(p);
    s.borrow(p);
    if (replace) {
        auto* updated = kvobj_new_string(key, Slice("new"));
        require(updated && s.insert(hash, updated) == Insert::Inserted, "replace borrowed");
    } else {
        require(s.erase(hash, key), "erase borrowed");
    }
    const auto current = s.object_bytes() + s.size() * FlatStore::kSlotOverheadPerKey;
    const auto held = s.accounted_bytes();
    const auto resident = s.resident_estimate();
    s.unborrow(p);
    const auto partial = s.accounted_bytes();
    const bool readable = std::memcmp(p, big.data(), big.size()) == 0;
    s.unborrow(p);
    std::printf("  loan=%zu held=%zu partial=%zu final=%zu\n", charge, held, partial,
                s.accounted_bytes());
    out.check(readable && held == current + charge && partial == held &&
                  s.accounted_bytes() == current && !s.outstanding_borrows() &&
                  resident == s.resident_estimate() + charge,
              std::string("B.B26 ") + (armed ? "RL " : "owner ") + (replace ? "overwrite" : "erase"));
}
void spare_debt(Results& out) {
    FlatStore s;
    void* batches[2][17]{};  // One more per turn than the former trim limit.
    size_t live = 0;
    for (auto& batch : batches)
        for (auto& entry : batch) {
            require(s.atomic_prepare_plain(key, hash, 1, entry), "same-class spare");
            live += static_cast<AtomicEntry*>(entry)->allocation;
        }
    bool paid = true;
    for (auto& batch : batches) {
        limit(s, SIZE_MAX);
        (void)s.limit_spares(SIZE_MAX);
        const auto before = s.accounted_bytes();
        for (auto& entry : batch) {
            live -= static_cast<AtomicEntry*>(entry)->allocation;
            s.atomic_discard_plain(entry);
        }
        require(s.accounted_bytes() == before, "entire batch retained");
        limit(s, live);
        const bool admitted = s.budget_admit(key);
        while (s.limit_spares(0)) {}  // a block of each class per turn of a full server
        std::printf("  spare residual=%zu\n", s.accounted_bytes() - live);
        paid &= admitted && s.accounted_bytes() == live;
    }
    out.check(paid, "E7 spares hold no admission up, and a full server releases them all");
}
void external_pool() {
    // Keep both allocations external to the payload's inline range.
    const std::string name(1536, 'k');
    const Slice k(name);
    for (size_t n : {size_t{1025}, size_t{1280}, size_t{1281}, size_t{2049},
                     good_size(kvobj_alloc_size(k.identity(), 0, true, Enc::Extern))}) {
        FlatStore store;
        const std::string before(n, 'a'), after(n, 'b');
        auto* first = store.make_set_string(k, Slice(before), 123, false, true);
        require(first && first->encoding() == Enc::Extern, "external atomic candidate");
        auto* payload = first->external_ptr();
        const auto bytes = kvobj_size(first);
        store.atomic_discard_value(first);
        require(store.accounted_bytes() == bytes, "both spare blocks charged");
        auto* next = store.make_set_string(k, Slice(after), 456, false, true);
        require(next == first && next->external_ptr() == payload && next->key().key_eq(k) &&
                    next->str_value() == Slice(after) && next->expire_at_ms() == 456 &&
                    !store.accounted_bytes(), "both exact classes reused, including equal classes");
        store.atomic_discard_value(next);
        store.atomic_trim_spares(0);
        if (store.accounted_bytes()) store.atomic_trim_spares(0);  // one block per class per call
        require(!store.accounted_bytes(), "pressure releases both blocks");
    }
}
void pools(Results& out) {
    FlatStore s;
    void* entry = nullptr;
    require(s.atomic_prepare_plain(key, hash, 1, entry), "entry");
    const auto entry_size = static_cast<AtomicEntry*>(entry)->allocation;
    require(s.accounted_bytes() == entry_size, "active entry charged");
    s.atomic_discard_plain(entry);
    const auto cached = s.accounted_bytes();
    // Spares follow demand for this size in the atomic pool. A direct
    // allocation did not ask the pool, even if malloc reuses its address.
    auto* unused = kvobj_new_int(key, 1);
    require(unused != nullptr, "direct allocation");
    s.atomic_discard_value(unused);
    require(s.accounted_bytes() == cached, "no value spare without demand");
    auto* value = s.make_set_string(key, Slice("1"), -1, false, true);
    require(value != nullptr, "value block");
    auto* original = value;
    const auto value_size = kvobj_capacity(value);
    s.atomic_discard_value(value);
    const auto both = s.accounted_bytes();
    require(both == cached + value_size, "value is cached before reuse");
    s.atomic_trim_spares(std::max(entry_size, value_size));
    require(s.accounted_bytes() == both && !s.charged_bytes(), "pools within their room stay, and are not charged");
    void* block = s.atomic_acquire_value_block(value_size);
    require(block == original, "reused pooled value");
    free_sized(block, value_size);
    const auto remaining = s.accounted_bytes();
    require(s.atomic_prepare_plain(key, hash, 1, entry), "reuse entry");
    s.publish_retained_bytes();
    const auto& stats = s.embed_fit_stats();
    out.check(cached == entry_size && both == cached + value_size && remaining == cached &&
                  s.accounted_bytes() == entry_size && !stats.published_cached.load() &&
                  stats.published_retained.load() == entry_size,
              "E7 reuse transfers the entry from cache to active metadata once");
    s.atomic_discard_plain(entry);
    s.publish_retained_bytes();
    require(stats.published_cached.load() == entry_size && !stats.published_retained.load(),
            "discard transfers the charge back to the pool");
}
// The last field unlinks the hash immediately. Its external storage stays
// charged until the owner runs the deferred destruction queue.
void finish_hash_release(FlatStore& store) {
    require(!store.size() && !store.object_bytes() && !store.calendar_bytes(),
            "no live hash or appointment");
    auto steps = store.accounted_bytes();
    while (store.reclaim_due())
        require(steps-- && store.reclaim_step(), "unpinned hash destruction made progress");
}
void expiry(Results& out, bool active, bool notify) {
    Fixture f;
    bool balanced = true;
    for (unsigned i = 1; i <= 2; ++i) {
        f.sh.set_cached_now_ms(1000 * i);
        require(f.call({"HSET", "k", "f", big}) == ":1\r\n", "field");
        require(f.call({"HPEXPIRE", "k", "1", "FIELDS", "1", "f"}) == "*1\r\n:1\r\n",
                "deadline");
        f.sh.set_cached_now_ms(1000 * i + 2);
        if (active) {
            f.store.active_expire_fields(f.store.capacity());
        } else {
            const Args read{"HGET", "k", "f"};
            Request req(read);
            if (notify) {
                f.sh.set_notify_mask(NOTIFY_SAVE);
                req.op.spec = command_notify_variant(req.op.spec);
            }
            req.run(f.sh);
            require(req.reply() == "$-1\r\n", "expired read");
        }
        require(!f.store.size() && f.store.field_expired() == i, "reaped once");
        while (f.store.reclaim_due()) require(f.store.reclaim_step(), "reclaim expired hash");
        std::printf("  cycle=%u residual=%zu\n", i, f.store.object_bytes());
        finish_hash_release(f.store);
        balanced &= !f.store.object_bytes() && !f.store.accounted_bytes();
    }
    out.check(balanced, active ? "M.M13 active" : notify ? "M.M13 lazy notify" : "M.M13 lazy");
}
void field_calendar(Results& out) {
    Fixture f;
    require(f.call({"HSET", "k", "f", "x"}) == ":1\r\n", "staged seed");
    require(f.call({"HPEXPIRE", "k", "10", "FIELDS", "1", "f"}) == "*1\r\n:1\r\n",
            "staged deadline");
    const auto before = f.store.accounted_bytes();
    limit(f.store, before);
    const auto reply = f.call({"HSET", "k", "f", std::string(32768, 'v')});
    require(reply.starts_with("-OOM") && f.store.accounted_bytes() == before &&
                f.store.field_expire_count() == 1 && f.call({"HGET", "k", "f"}) == "$1\r\nx\r\n",
            "refusal preserves field, appointment and charge");
    f.sh.set_cached_now_ms(1010);
    f.store.active_expire_fields(8);
    finish_hash_release(f.store);
    out.check(!f.store.size() && !f.store.accounted_bytes() && f.store.field_expired() == 1,
              "E3 rejected staged HSET keeps the original calendar");
}

void held_fields(Results& out) {
    Fixture f;
    f.sh.set_cached_now_ms(3000);
    require(f.call({"HSET", "k", "a", "old", "b", "old", "c", "old", "d", "old", "e", "old"})
                == ":5\r\n", "held seed");
    require(f.call({"HPEXPIRE", "k", "1", "FIELDS", "5", "a", "b", "c", "d", "e"})
                == "*5\r\n:1\r\n:1\r\n:1\r\n:1\r\n:1\r\n", "held deadlines");
    uint16_t ticket = 0;
    ExpiryCuts::enter(0, ticket, [] { return 3000; });
    f.sh.set_cached_now_ms(3001);
    require(f.store.reap_bound() == 3000 && !f.store.active_expire_fields(8), "open field cut");
    require(f.call({"HDEL", "k", "e"}) == ":0\r\n" &&
                f.call({"HSETNX", "k", "a", "new"}) == ":1\r\n" &&
                f.call({"HINCRBY", "k", "b", "5"}) == ":5\r\n" &&
                f.call({"HINCRBYFLOAT", "k", "c", "2.5"}) == "$3\r\n2.5\r\n" &&
                f.call({"HSET", "k", "d", "one", "d", "two"}) == ":1\r\n" &&
                !f.store.field_expired(), "writes see absence without reaping held fields");
    f.sh.set_cached_now_ms(3000);
    require(f.call({"HGET", "k", "e"}) == "$3\r\nold\r\n", "older instant still sees e");
    ExpiryCuts::leave(ticket);
    ExpiryCuts::settle(0);
    f.sh.set_cached_now_ms(3002);
    f.store.active_expire_fields(8);
    while (f.store.reclaim_due()) require(f.store.reclaim_step(), "reclaim calendar owner");
    out.check(f.store.field_expired() == 1 && !f.store.field_expire_count() &&
                  f.call({"HMGET", "k", "a", "b", "c", "d", "e"}) ==
                      "*5\r\n$3\r\nnew\r\n$1\r\n5\r\n$3\r\n2.5\r\n$3\r\ntwo\r\n$-1\r\n",
              "E3 field recreation across an open cut");
}
void hash_growth(Results& out) {
    for (bool capture : {false, true}) {
        Fixture f;
        require(f.call({"HSET", "k", "f", "x"}) == ":1\r\n", "initial field");
        if (capture) {
            f.capture();
            f.preimage(key);
        }
        require(f.call({"HSET", "k", "f", big}) == ":0\r\n", "grow");
        const bool settled = f.store.object_bytes() == kvobj_size(f.lookup(key));
        require(f.call({"DEL", "k"}) == ":1\r\n", "remove");
        out.check(settled && !f.store.object_bytes(), capture ? "E7 HSET capture" : "E7 HSET");
    }
}
void insert_cut(Results& out, bool armed) {
    Cache cache;
    Fixture f;
    auto& s = f.store;
    if (armed) cache.arm(s);
    require(f.call({"SET", "old", "live"}) == "+OK\r\n", "frozen key");
    limit(s, 1, Policy::NoEviction);
    require(!s.budget_admit(key), "closed before capture");
    f.capture();
    limit(s, 1, Policy::AllKeysRandom);
    const auto before = s.accounted_bytes();
    const auto reply = f.call({"SET", "k", big});
    const bool rejected = reply.starts_with("-OOM") && !f.lookup(key) &&
                          before == s.accounted_bytes() && s.snapshot_active();
    s.snapshot_cancel();
    limit(s, 1);
    out.check(rejected && f.call({"GET", "old"}) == "$4\r\nlive\r\n" &&
                  !s.budget_admit(key), armed ? "M.M03 RL capture insert" : "M.M03 capture insert");
}
void fit_loan(Results& out, bool capture) {
    Fixture f;
    auto& s = f.store;
    require(f.call({"SET", "k", big}) == "+OK\r\n", "original");
    limit(s, SIZE_MAX);
    if (capture) {
        f.capture();
        f.preimage(key);
    }
    auto* old = f.lookup(key);
    const char* p = old->str_data();
    s.borrow(p);
    auto* incoming = kvobj_new_string(key, Slice("z"));
    require(incoming, "replacement");
    // Fits only if the predecessor is released immediately.
    const auto exact = s.accounted_bytes() + kvobj_size(incoming);
    limit(s, exact - 1);
    const auto result = s.insert(hash, incoming);
    const bool refused = result == Insert::MaxmemoryOom && f.lookup(key) == old;
    if (result != Insert::Inserted) kvobj_free(incoming);
    s.unborrow(p);
    out.check(refused, capture ? "B.B26 borrowed capture fit" : "B.B26 borrowed fit");
}
void cut_gate(Results& out) {
    Fixture f;
    auto& s = f.store;
    // A limit alone no longer allocates an idle index. Cross the actual
    // resident charge by one byte before freezing the table.
    require(f.call({"SET", "resident", "v"}) == "+OK\r\n", "quota seed");
    const auto before = s.accounted_bytes();
    require(before > 1, "resident charge");
    limit(s, before);
    require(s.budget_admit(key), "open at equality");
    limit(s, before - 1);
    require(!s.budget_admit(key), "closed at start");
    f.capture();
    out.check(!s.budget_admit(key), "C.C24 capture DENYOOM gate");
    auto* value = kvobj_new_string(key, Slice(big));
    require(value, "atomic image");
    bool over_budget = false;
    const bool accepted = s.atomic_admit(key, value, nullptr, &over_budget);
    if (accepted) s.atomic_unadmit(value);
    kvobj_free(value);
    out.check(!accepted && over_budget && s.snapshot_active() && before == s.accounted_bytes(),
              "C.C24 atomic reservation");
    s.snapshot_cancel();
    require(!s.budget_admit(key), "closed at end");
}
void aggregate(Results& out, const Args& seed, const Args& growth, bool capture) {
    Fixture f;
    require(!f.call(seed).starts_with('-'), "seed aggregate");
    auto& s = f.store;
    limit(s, SIZE_MAX);
    if (capture) {
        f.capture();
        f.preimage(key);
    }
    const auto exact = s.accounted_bytes();
    limit(s, exact);
    require(s.budget_admit(key), "admit at equality");
    auto got = f.call(growth);
    out.check(got.starts_with("-OOM") && s.accounted_bytes() == exact,
              "M.M33 " + seed[0] + (capture ? " capture" : ""));
}
void idle(Results& out) {
    Fixture f;
    limit(f.store, SIZE_MAX);
    const auto empty = f.store.accounted_bytes();
    require(empty == 0, "no charge on enable");
    for (size_t i = 0; i < FlatStore::kMinCap; ++i)
        require(f.call({"SET", std::to_string(i), std::string(128, 'x')}) == "+OK\r\n", "clock");
    f.store.clear();
    out.check(f.store.accounted_bytes() == empty, "M.M02 no idle charge after clear");
}
void pause(Results& out) {
    Fixture f;
    // Force a victim inside the very first bounded fallback, even on a sample miss.
    std::string victim;
    const auto mask = f.store.capacity() - 1;
    for (unsigned i = 0; i < 65536; ++i) {
        auto name = std::to_string(i);
        if (!(mix64(FlatStore::hash_key(Slice(name))) & mask)) { victim = name; break; }
    }
    require(!victim.empty() && f.call({"SET", victim, "v"}) == "+OK\r\n", "pause key in slot zero");
    std::atomic<uint64_t> until{UINT64_MAX};
    client_pause_expiry_clock.store(&until);
    limit(f.store, 1, Policy::AllKeysRandom);
    const auto evicted = f.store.evict_over_limit();
    client_pause_expiry_clock.store(nullptr);
    out.check(!evicted && f.lookup(Slice(victim)) && !f.store.calendar_stats().victim_slots.load() &&
                  f.store.evict_over_limit() == 1 && !f.store.size(), "L.L05 paused eviction");
}
#ifdef TOMO_JEMALLOC
int64_t live() {
    auto get = [](const char* name) {
        uint64_t bytes = 0;
        size_t n = sizeof(bytes);
        require(mallctl(name, &bytes, &n, nullptr, 0) == 0 && n == sizeof bytes, "jemalloc stats");
        return static_cast<int64_t>(bytes);
    };
    return get("thread.allocated") - get("thread.deallocated");
}
void sample(Results& out, const Args& args) {
    Fixture f;
    require(f.call({"SET", "warm", "x"}) == "+OK\r\n" &&
            f.call({"DEL", "warm"}) == ":1\r\n", "initialize reclaim storage");
    while (f.store.reclaim_due()) require(f.store.reclaim_step(), "drain warmup");
    require(!f.call(args).starts_with('-'), "allocator sample");
    auto& s = f.store;
    const int64_t capacity = s.capacity();
    const int64_t charge = s.object_bytes();
    const int64_t before = live();
    require(s.erase(hash, key), "physical release");
    while (s.reclaim_due()) require(s.reclaim_step(), "finish physical release");
    const int64_t freed = before - live() +
        (static_cast<int64_t>(s.capacity()) - capacity) * sizeof(uint64_t);
    std::printf("  charged=%ld freed=%ld\n", long(charge), long(freed));
    out.check(!s.object_bytes() && charge == freed, "allocated " + args[0]);
}
#endif
}  // namespace
int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Results out;
    const bool open = argc == 2 && std::string_view(argv[1]) == "open";
    cut_gate(out);
    if (!open) {
        for (bool armed : {false, true}) {
            for (bool replace : {false, true}) loans(out, armed, replace);
            insert_cut(out, armed);
        }
        for (bool cut : {false, true}) fit_loan(out, cut);
        pools(out);
        spare_debt(out);
        external_pool();
        expiry(out, false, false);
        expiry(out, false, true);
        expiry(out, true, false);
        hash_growth(out);
        field_calendar(out);
        held_fields(out);
    } else {
        idle(out);
        pause(out);
        for (bool cut : {false, true}) {
            aggregate(out, {"HSET", "k", "f", big}, {"HSET", "k", "f", big + big}, cut);
            aggregate(out, {"RPUSH", "k", big}, {"RPUSH", "k", big, big}, cut);
            aggregate(out, {"SADD", "k", big}, {"SADD", "k", big + big}, cut);
            aggregate(out, {"ZADD", "k", "1", big}, {"ZADD", "k", "2", big + big}, cut);
            aggregate(out, {"XADD", "k", "1-0", "f", big}, {"XADD", "k", "2-0", "f", big}, cut);
        }
#ifdef TOMO_JEMALLOC
        Args hash{"HSET", "k"}, set{"SADD", "k"}, zset{"ZADD", "k"}, list{"RPUSH", "k"};
        for (unsigned i = 0; i <= TypeLimits{}.set.max_entries; ++i) {
            const auto n = std::to_string(i);
            if (i < 10) hash.insert(hash.end(), {"f" + n, std::string(100, 'x')});
            set.push_back("m" + n);
            zset.insert(zset.end(), {n, "m" + n});
            list.push_back(std::string(64, 'x'));
        }
        for (auto& args : {hash, set, zset, list, Args{"XADD", "k", "1-0", "f", big},
                           Args{"SET", "k", big}}) sample(out, args);
#endif
    }
    return out.finish();
}
