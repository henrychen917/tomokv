// Deterministic storage regressions. No server, sockets, clock sleeps, or scheduler lottery.
// The real FlatStore, hash representation, and hash reaper are linked below. AOF/notification
// spies observe the store boundary; the scatter adapter supplies the owner span's key identity.
// Snapshot hooks retain and incrementally read the same KvObj pointer as production hooks.
// Each case asserts its vulnerable state. See FIXES.md for independent negative controls.
#include <algorithm>
#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "src/store/flatstore.h"
#include "src/cmd/t_hash_ttl.h"

using namespace tomo;

static void require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}
static Slice slice(const std::string& s) { return {s.data(), static_cast<uint32_t>(s.size())}; }
static uint64_t hash(const std::string& s) { return FlatStore::hash_key(slice(s)); }
static std::vector<std::string> deletes;
static uint32_t notifications = 0;

namespace tomo {
struct ScatterState {
    std::vector<std::string> keys;
};
uint64_t xshard_atomic_key_hash(const ScatterState* s, uint32_t i) { return hash(s->keys.at(i)); }
Slice xshard_atomic_key_slice(const ScatterState* s, uint32_t i) { return slice(s->keys.at(i)); }
// This fixture creates only blind groups; unit decisions are tested by
// atomic-survivors-unit, which includes the actual scatter/transaction engine.
void atomic_cancel_unit_record(AtomicEntry&) {}
void atomic_cancel_unit_intent(AtomicScriptIntent&) { std::abort(); }
void atomic_shutdown_unit_intent(AtomicScriptIntent&) { std::abort(); }
bool AofProducer::record_delete(Slice key, uint64_t group) {
    require(group == 0, "eviction/expiry must emit an independent AOF delete");
    deletes.emplace_back(key.p, key.n);
    return true;
}
bool AofProducer::record_post_image_buffered(FlatStore&, uint64_t, Slice, uint64_t) { return true; }
void notify_flat_store_emit(const FlatStore*, uint32_t, NotifyEventId, Slice) { notifications++; }
void notify_flat_emit(void*, uint32_t, NotifyEventId, Slice) { notifications++; }
bool notify_flat_enabled(void*, uint32_t) { return false; }
// Hash command tables retain their handlers at link time; these command-only dependencies are
// outside this store test. Reaching any of them is a fixture error, never a silent stub success.
void notify_execute_handler(Shard&, Op&, void (*)(Shard&, Op&)) { std::abort(); }
bool notify_record_slow(Shard&, Op&, uint32_t, uint32_t, NotifyEventId, Slice) { std::abort(); }
bool watch_notification_mutates(NotifyEventId) { std::abort(); }
void watch_record_notification(Shard&, NotifyEventId, Slice) { std::abort(); }
void reply_maxmemory_oom(Op&) { std::abort(); }
void cmd_xshard_only(Shard&, Op&) { std::abort(); }
void cmd_xshard_only_notify(Shard&, Op&) { std::abort(); }
bool command_glob_match(Slice, Slice, bool) { std::abort(); }
bool command_parse_scan_cursor(Slice, uint64_t&) { std::abort(); }
// No case creates these types. Fail loudly if a fixture accidentally reaches their destructors.
StreamVal::~StreamVal() { std::abort(); }
ZsetVal::~ZsetVal() { std::abort(); }
uint64_t stream_groups_allocation_bytes(const void*) { std::abort(); }

const SnapshotTypeHooks& snapshot_type_hooks(Type type) {
    require(type == Type::String, "snapshot fixture type");
    static const SnapshotTypeHooks hooks{
        [](const KvObj& o, SnapshotSaveCursor& c, uint8_t& encoding) {
            require(!o.is_int(), "snapshot fixture uses raw/external string");
            c.object = &o;
            c.total = o.str_value().n;
            encoding = 0;
            return SnapshotHookStatus::Ok;
        },
        [](SnapshotSaveCursor& c, uint8_t* out, size_t capacity, size_t& written) {
            written = std::min<uint64_t>(capacity, c.total - c.offset);
            std::memcpy(out, c.object->str_data() + c.offset, written);
            c.offset += written;
            return SnapshotHookStatus::Ok;
        },
        nullptr};
    return hooks;
}

struct FlatStoreRegressionTest {
    static uint32_t cap(const FlatStore& s) { return s.cap_[0]; }
    static void step(FlatStore& s) { s.rehash_step(); }
    static void raw_insert(FlatStore& s, KvObj* o) {
        require(s.read_local_enabled_
                    ? s.insert_into_read_local(0, FlatStore::hash_key(o->key()), o, true)
                    : s.insert_into(0, FlatStore::hash_key(o->key()), o, true),
                "fixture physical insertion");
    }
    static void raw_erase(FlatStore& s, const std::string& key) {
        require(s.erase_in(0, hash(key), slice(key)), "fixture physical erase");
    }
    static KvObj* candidate(FlatStore& s, const std::string& protected_key = "") {
        return s.choose_victim(slice(protected_key));
    }
    static std::pair<KvObj*, KvObj*> first_lru_candidates(FlatStore& s, uint64_t seed) {
        // Observe the REAL random sampler, then rewind. The first eligible candidate consumes
        // one tie-break draw before the second sample. No victim scoring is reproduced here.
        s.random_state_ = seed;
        s.sample_cursor_ = 0;
        KvObj* first = s.random_allkeys_candidate();
        require(first != nullptr, "first LRU sample exists");
        s.next_random();
        KvObj* second = s.random_allkeys_candidate();
        s.random_state_ = seed;
        s.sample_cursor_ = 0;
        return {first, second};
    }
    static bool capturing_record(const FlatStore& s, const KvObj* o) {
        return s.snapshot_record_.active && s.snapshot_record_.value.object == o;
    }
    static ReadLocalRetireSink retire_sink(const FlatStore& s) {
        return s.read_local_store_state_required().retire_sink;
    }
    static uint32_t first_random_slot(FlatStore& s) {
        s.random_state_ = 1;
        const uint32_t slot = s.next_random() % s.capacity();
        s.random_state_ = 1;
        return slot;
    }
    static uint32_t field_index_size(const FlatStore& s) { return s.field_expires_.size(); }
};
}  // namespace tomo

// The test executes no foreign reader during store mutation, so reclamation may happen immediately.
// The dedicated flags case below overlaps only immutable-object metadata touches.
static void arm(FlatStore& s, bool armed) {
    if (!armed) return;
    // The production lane always supplies its owner's cache. This fixture has one owner,
    // and its immediate grace periods leave no deferred references at process teardown.
    struct OwnerCache {
        KvBlockCache blocks;
        ~OwnerCache() { blocks.release_all(); }
    };
    static OwnerCache cache;
    require(s.prepare_read_local(), "read-local allocation");
    s.configure_read_local(
        true, {nullptr,
               [](void*, void* owner, void* p, size_t n, ReadLocalRetireSink::ReclaimFn reclaim) {
                   reclaim(owner, p, n);
               },
               &cache.blocks});
    require(s.read_local_enabled(), "read-local lane armed");
}
static KvObj* string_object(const std::string& key, const std::string& value = "value",
                            int64_t deadline = -1) {
    KvObj* o = kvobj_new_string(slice(key), slice(value), deadline);
    require(o != nullptr, "fixture string allocation");
    return o;
}
static KvObj* put(FlatStore& s, const std::string& key, const std::string& value = "value",
                  int64_t deadline = -1) {
    KvObj* o = string_object(key, value, deadline);
    require(s.insert(hash(key), o) == FlatStore::InsertResult::Inserted, "fixture insertion");
    return o;
}
static std::vector<std::string> keys_at_slots(uint32_t cap, uint32_t first, uint32_t count,
                                              const std::string& prefix) {
    std::vector<std::string> keys(count);
    uint32_t found = 0;
    for (uint32_t i = 0; i < 10000000 && found < count; i++) {
        const std::string key = prefix + std::to_string(i);
        const uint32_t home = mix64(hash(key)) & (cap - 1);
        if (home >= first && home - first < count && keys[home - first].empty()) {
            keys[home - first] = key;
            found++;
        }
    }
    require(found == count, "bounded exact-slot geometry construction");
    return keys;
}

struct Group {
    ScatterState state;
    std::atomic<uint64_t> epoch{0};
    std::atomic<uint32_t> refs{0};
    std::atomic<bool> aborted{false};
    void* entry = nullptr;
    size_t parked = 0, installed = 0;
    explicit Group(std::vector<std::string> keys) { state.keys = std::move(keys); }
    void prepare(FlatStore& s) {
        uint64_t bytes = 0, membership = 0;
        for (const auto& key : state.keys) {
            bytes += key.size();
            membership |= atomic_membership_bit(hash(key));
        }
        entry = s.atomic_prepare_group(&state, 0, state.keys.size(), &epoch, &refs, &aborted, 42,
                                       nullptr, membership, true, bytes);
        require(entry != nullptr, "group preparation");
    }
    void install(FlatStore& s, uint32_t i, KvObj* value) {
        const auto& key = state.keys.at(i);
        if (KvObj* old = s.atomic_install_group(entry, hash(key), slice(key), value))
            parked += kvobj_size(old);
        if (value) installed += kvobj_size(value);
    }
    void publish(FlatStore& s) {
        s.atomic_finish_group_install(parked, installed);
        s.atomic_publish_group(entry);
        refs.fetch_add(1);  // The scatter caller pins its arena after the owner installs a record.
        require(s.atomic_pending_entries() != 0, "published held group");
    }
    void finish(FlatStore& s, bool abort = false) {
        aborted.store(abort);
        epoch.store(1);
        for (uint32_t i = 0; i < 10000 && s.atomic_pending_entries(); i++)
            s.atomic_sweep(UINT64_MAX, UINT64_MAX, 1);
        require(s.atomic_pending_entries() == 0, "bounded group cleanup completed");
        require(refs.load() == 0, "group arena reference released exactly once");
        entry = nullptr;
    }
};

static void unlinked() {
    for (bool armed : {false, true}) {
        Group g({"candidate-a", "candidate-b"});
        FlatStore s(64);
        arm(s, armed);
        KvObj* a = string_object(g.state.keys[0]);
        KvObj* b = string_object(g.state.keys[1]);
        s.configure_maxmemory(true, 1 << 20, MaxmemoryPolicy::AllKeysRandom, 64);
        require(s.object_idle_install(hash(g.state.keys[0]), a) &&
                    s.object_idle_install(hash(g.state.keys[1]), b),
                "precharge candidate clock paths");
        s.configure_maxmemory(true, s.object_bytes() + kvobj_size(a) + 12,
                              MaxmemoryPolicy::AllKeysRandom, 64);
        require(s.atomic_prepare_capacity(2), "candidate pass capacity");
        g.prepare(s);
        require(s.atomic_admit(slice(g.state.keys[0]), a), "first candidate admitted");
        g.install(s, 0, a);
        require(!s.atomic_has_record(hash(g.state.keys[0]), slice(g.state.keys[0])) &&
                    s.find_resident(hash(g.state.keys[0]), slice(g.state.keys[0])) == a,
                "installed candidate is unlinked and resident");
        // Establish the sampler can select a, independently of the admission guard.
        require(FlatStoreRegressionTest::candidate(s, g.state.keys[1]) == a,
                "candidate is sampleable");
        const size_t before = s.object_bytes();
        require(!s.atomic_admit(slice(g.state.keys[1]), b),
                "refuse eviction during an unlinked span");
        require(s.object_bytes() == before &&
                    s.find_resident(hash(g.state.keys[0]), slice(g.state.keys[0])) == a,
                "unlinked candidate survives pressure");
        kvobj_free(b);
        g.publish(s);
        g.finish(s, true);
        require(s.size() == 0, "aborted fresh candidate removed");
    }
}

// The same resumable sampler called by the production scatter Kind::RandomKey.
static KvObj* randomkey_result(FlatStore& store, bool census = false) {
    FlatStore::RandomKeyCursor sample;
    for (unsigned turn = 0; turn < 10000; ++turn) {
        if (!store.random_live(sample, 0, census)) continue;
        if (!sample.seen) return nullptr;
        Slice key(sample.key);
        auto* object = store.find(FlatStore::hash_key(key), key);
        require(object != nullptr, "RANDOMKEY must not return a logically invisible key");
        return object;
    }
    require(false, "RANDOMKEY exhausted bounded owner turns");
    return nullptr;
}

// Declares the SCAN command's opt-in (src/cmd/t_server.cc ScanCommandVisitor).
struct ScanCommandWalker {
    static constexpr bool kExpiresVisited = true;
    unsigned& seen;
    void operator()(KvObj*) const { ++seen; }
};

static void randomkey() {
    for (bool census : {false, true}) {
        struct FullRing {
            bool full = true;
            unsigned checks = 0;
        } ring;
        FlatStore s;
        arm(s, true);
        s.set_cached_now_ms(100);
        const auto key =
            keys_at_slots(FlatStoreRegressionTest::cap(s),
                          FlatStoreRegressionTest::first_random_slot(s), 1, "full-ring-")
                .front();
        KvObj* old = put(s, key, "expired", 200);
        auto sink = FlatStoreRegressionTest::retire_sink(s);
        sink.context = &ring;
        sink.available = [](void* context) {
            auto& ring = *static_cast<FullRing*>(context);
            ++ring.checks;
            return !ring.full;
        };
        sink.defer = [](void* context, void* owner, void* payload, size_t bytes,
                        ReadLocalRetireSink::ReclaimFn reclaim) {
            require(!static_cast<FullRing*>(context)->full,
                    "RANDOMKEY entered a full retirement sink");
            reclaim(owner, payload, bytes);
        };
        s.rebind_read_local_retire_sink(sink);
        const auto before = s.object_bytes();
        const auto notices = notifications;
        const auto records = deletes.size();
        s.set_cached_now_ms(201);
        require(randomkey_result(s, census) == nullptr, "full-ring expiry is logically absent");
        require(ring.checks != 0, "full-ring availability window fired");
        require(s.size() == 1 && s.object_bytes() == before &&
                    s.find_resident(hash(key), slice(key)) == old,
                "full-ring read retains the physical object");
        require(notifications == notices && deletes.size() == records,
                "deferred expiry emits no premature notification or AOF delete");
        ring.full = false;
        require(randomkey_result(s, census) == nullptr && s.size() == 0,
                "expiry completes when retirement becomes available");
        require(notifications == notices + 1 && deletes.size() == records + 1,
                "eventual physical expiry emits exactly once");
    }
    {
        // The same full ring under the SCAN command's walker. Redis's SCAN deletes every elapsed
        // key it visits; the owner's real defer first reclaims the oldest grace. Every other
        // walker (KEYS, RANDOMKEY's fallback) keeps the no-wait guard: absent, still resident.
        static_assert(kScanExpiresVisited<ScanCommandWalker>);
        struct FullRing {
            unsigned checks = 0, deferred = 0;
        } ring;
        FlatStore s;
        arm(s, true);
        s.set_cached_now_ms(100);
        const std::string key = "scan-full-ring";
        KvObj* old = put(s, key, "expired", 200);
        auto sink = FlatStoreRegressionTest::retire_sink(s);
        sink.context = &ring;
        sink.available = [](void* context) {
            ++static_cast<FullRing*>(context)->checks;
            return false;
        };
        sink.defer = [](void* context, void* owner, void* payload, size_t bytes,
                        ReadLocalRetireSink::ReclaimFn reclaim) {
            ++static_cast<FullRing*>(context)->deferred;
            reclaim(owner, payload, bytes);
        };
        s.rebind_read_local_retire_sink(sink);
        s.set_cached_now_ms(201);
        const auto notices = notifications;
        const auto records = deletes.size();
        unsigned seen = 0;
        uint64_t cursor = 0;
        do cursor = s.scan(cursor, 16, [&](KvObj*) { ++seen; });
        while (cursor);
        require(seen == 0 && ring.checks != 0 && ring.deferred == 0 && s.size() == 1 &&
                    s.find_resident(hash(key), slice(key)) == old && notifications == notices &&
                    deletes.size() == records,
                "other walkers keep the full-ring no-wait guard");
        do cursor = s.scan(cursor, 16, ScanCommandWalker{seen});
        while (cursor);
        require(seen == 0 && ring.deferred == 1 && s.size() == 0 && notifications == notices + 1 &&
                    deletes.size() == records + 1,
                "SCAN deletes the elapsed key it visits under a full ring");
    }
    for (bool armed : {false, true}) {
        {
            FlatStore s;
            arm(s, armed);
            s.set_cached_now_ms(100);
            const std::string value(128 * 1024, 'x');
            KvObj* o = put(s, "snapshot-ttl", value, 200);
            require(s.snapshot_prepare(1, 100) == FlatStore::SnapshotWriteResult::Ready &&
                        s.snapshot_mark(0, 100),
                    "snapshot frozen");
            s.snapshot_progress(1, 2048);
            require(FlatStoreRegressionTest::capturing_record(s, o),
                    "record held partway through serialization");
            const size_t before = s.object_bytes();
            s.set_cached_now_ms(201);
            require(randomkey_result(s) == nullptr,
                    "RANDOMKEY logically excludes expired snapshot key");
            require(
                s.size() == 1 && s.object_bytes() == before &&
                    s.find_resident(hash("snapshot-ttl"), slice(std::string("snapshot-ttl"))) == o,
                "RANDOMKEY retains serializer's object");
            for (unsigned i = 0; i < 1000 && s.snapshot_active(); i++) {
                s.snapshot_progress(4096, 2048);
                if (s.snapshot_take_chunk()) s.snapshot_handoff_complete();
            }
            require(!s.snapshot_active() && !s.snapshot_failed(), "snapshot resumed after expiry");
        }
        {
            Group g({"private"});
            FlatStore s;
            arm(s, armed);
            g.prepare(s);
            KvObj* value = string_object("private");
            require(s.atomic_admit(slice(g.state.keys[0]), value), "admit private key");
            g.install(s, 0, value);
            g.publish(s);
            require(s.size() == 1 && g.epoch.load() == 0, "fresh undecided physical candidate");
            require(randomkey_result(s) == nullptr, "RANDOMKEY hides undecided candidate");
            g.finish(s);
            require(randomkey_result(s) == value, "RANDOMKEY sees committed candidate");
        }
        {
            Group g({"deleted"});
            FlatStore s;
            arm(s, armed);
            KvObj* old = put(s, "deleted");
            g.prepare(s);
            g.install(s, 0, nullptr);
            g.publish(s);
            require(s.size() == 0 && s.atomic_pending_entries() == 1, "only visible key is parked");
            require(randomkey_result(s) == old, "RANDOMKEY samples parked predecessor");
            g.finish(s, true);
        }
    }
}

static void rehash_capacity() {
    for (bool armed : {false, true}) {
        FlatStore s;
        arm(s, armed);
        const auto live = keys_at_slots(1024, 424, 600, "old-");
        const auto tombs = keys_at_slots(1024, 0, 100, "tomb-");
        for (const auto& key : live) FlatStoreRegressionTest::raw_insert(s, string_object(key));
        for (const auto& key : tombs) FlatStoreRegressionTest::raw_insert(s, string_object(key));
        for (const auto& key : tombs) FlatStoreRegressionTest::raw_erase(s, key);
        require(s.atomic_prepare_capacity(100) && s.rehashing() &&
                    FlatStoreRegressionTest::cap(s) == 1024,
                "600 live + 100 tombstones starts same-size atomic rehash");
        std::vector<std::string> added;
        for (unsigned pass = 0; pass < 12; pass++) {
            const bool admitted = pass == 0 || s.atomic_prepare_capacity(100);
            require(admitted, "room for an atomic pass without a spurious OOM");
            for (unsigned i = 0; i < 100; i++) {
                added.push_back("fresh-" + std::to_string(pass * 100 + i));
                FlatStoreRegressionTest::raw_insert(s, string_object(added.back()));
            }
            require(!s.rehashing() || s.size() < FlatStoreRegressionTest::cap(s),
                    "destination reserves every unmoved old key");
        }
        for (unsigned i = 0; i < 10000 && s.rehashing(); i++) FlatStoreRegressionTest::step(s);
        require(!s.rehashing() && s.size() == live.size() + added.size(),
                "rehash drains without loss");
        for (const auto& key : live)
            require(s.find(hash(key), slice(key)) != nullptr, "old key survived rehash");
        for (const auto& key : added)
            require(s.find(hash(key), slice(key)) != nullptr, "new key survived rehash");
    }
}

static void rollback() {
    for (bool armed : {false, true}) {
        auto keys = keys_at_slots(1024, 0, 700, "rollback-");
        Group g(keys);
        FlatStore s;
        arm(s, armed);
        for (const auto& key : keys) FlatStoreRegressionTest::raw_insert(s, string_object(key));
        require(s.atomic_prepare_capacity(700) && FlatStoreRegressionTest::cap(s) == 2048,
                "delete preflight grows table");
        g.prepare(s);
        for (unsigned i = 0; i < keys.size(); i++) g.install(s, i, nullptr);
        g.publish(s);
        require(s.size() == 0 && s.atomic_pending_entries() == 1,
                "700 predecessors held by undecided deletion");
        for (unsigned i = 0; i < 1000 && s.rehashing(); i++) FlatStoreRegressionTest::step(s);
        const auto unrelated = keys_at_slots(2048, 0, 1400, "unrelated-");
        for (const auto& key : unrelated) put(s, key);
        require(s.size() == 1400 && FlatStoreRegressionTest::cap(s) == 2048 && !s.rehashing(),
                "rollback needs 2100 slots in a 2048-slot destination");
        g.aborted.store(true);
        const size_t before = s.object_bytes();
        flatstore_debug_fail_table_allocations(1);
        require(s.atomic_sweep(UINT64_MAX, UINT64_MAX, 1) == 0,
                "rollback allocation failure defers cleanup");
        require(g_flatstore_table_alloc_failures.load() == 0 && s.atomic_pending_entries() == 1 &&
                    s.object_bytes() == before && s.size() == 1400,
                "failed preflight retains all ownership/accounting");
        g.finish(s, true);
        require(s.size() == 2100, "all rollback and unrelated keys remain");
        for (const auto& key : keys)
            require(s.find(hash(key), slice(key)) != nullptr, "predecessor restored");
        for (const auto& key : unrelated)
            require(s.find(hash(key), slice(key)) != nullptr, "unrelated write retained");
    }
}

static void snapshot_eviction() {
    FlatStore s(64);
    put(s, "frozen");
    require(s.snapshot_prepare(1, 100) == FlatStore::SnapshotWriteResult::Ready &&
                s.snapshot_mark(0, 100),
            "snapshot eviction fixture frozen");
    put(s, "postcut", "abcde");
    s.configure_maxmemory(true, 1, MaxmemoryPolicy::AllKeysRandom, 64);
    require(s.accounted_bytes() > 1 && FlatStoreRegressionTest::candidate(s, "postcut") != nullptr,
            "over-budget store has a frozen eviction victim");
    const size_t before = s.object_bytes();
    deletes.clear();
    require(s.try_overwrite(hash("postcut"), slice(std::string("postcut")),
                            slice(std::string("vwxyz"))) == FlatStore::OverwriteResult::Updated,
            "same-class overwrite runs during capture");
    require(s.size() == 2 && s.object_bytes() == before && deletes.empty(),
            "overwrite cannot evict frozen image");
    s.snapshot_cancel();
}

static void flags() {
    // Replacing the synchronized byte with a plain byte must fail even without a race detector.
    static_assert(std::is_same_v<decltype(KvObj::flags), KvObjFlagByte>);
    static_assert(!std::is_copy_assignable_v<KvObjFlagByte>);
    const std::string key(300, 'k');
    KvObj* o = string_object(key, "value", 1000);
    const size_t bytes = kvobj_size(o);
    std::barrier start(2);
    std::atomic<uint32_t> touches{0};
    std::thread reader([&] {
        start.arrive_and_wait();
        for (uint32_t i = 0; i < 100000; i++) {
            o->touch_eviction_meta_foreign(o->read_local_flags(), i & 31);
            touches++;
        }
    });
    start.arrive_and_wait();
    for (uint32_t i = 0; i < 100000; i++) {
        require(o->has_ttl_slot() && o->klen() == key.size() && o->key() == slice(key) &&
                    o->expire_at_ms() == 1000 && kvobj_size(o) == bytes,
                "layout reads coexist with foreign metadata CAS");
        o->set_eviction_meta(i & 31);
    }
    reader.join();
    require(touches == 100000, "foreign touches executed");
    kvobj_free(o);
}

static void lru_sample_order() {
    for (bool armed : {false, true})
        for (uint8_t clock : {uint8_t{8}, uint8_t{0}}) {
            FlatStore s(64);
            arm(s, armed);
            s.configure_maxmemory(true, 1 << 20, MaxmemoryPolicy::AllKeysLru, 64);
            s.set_cached_lru_clock(clock);
            std::vector<KvObj*> objects;
            for (uint32_t i = 0; i < 32; i++) objects.push_back(put(s, "lru-" + std::to_string(i)));
            std::pair<KvObj*, KvObj*> pair;
            uint64_t seed = 1;
            for (; seed <= 64; seed++) {
                pair = FlatStoreRegressionTest::first_lru_candidates(s, seed);
                if (pair.first && pair.second && pair.first != pair.second) break;
            }
            require(seed <= 64, "bounded seed construction yields two distinct sampled keys");
            const uint8_t older = (clock - 1) & 31;
            // Both orders matter: selecting the first sample unconditionally must fail too.
            for (KvObj* cold : {pair.first, pair.second}) {
                for (KvObj* o : objects) o->set_eviction_meta(clock);
                cold->set_eviction_meta(older);
                auto replay = FlatStoreRegressionTest::first_lru_candidates(s, seed);
                require(replay == pair, "candidate membership fixed before testing the chooser");
                require(FlatStoreRegressionTest::candidate(s) == cold,
                        "64-sample LRU must select the older key when it is in the sample");
            }
            // A newer victim is legitimate if the sample contains no older key. With N=1 the
            // observed first draw is that exact case, even though older keys remain in the store.
            for (KvObj* o : objects) o->set_eviction_meta(older);
            pair.first->set_eviction_meta(clock);
            s.configure_maxmemory(true, 1 << 20, MaxmemoryPolicy::AllKeysLru, 1);
            require(FlatStoreRegressionTest::first_lru_candidates(s, seed) == pair,
                    "newer-only sample constructed");
            require(FlatStoreRegressionTest::candidate(s) == pair.first,
                    "sampled LRU can evict a newer key while older keys exist outside its sample");
        }
}

static void idle_clock_accounting() {
    static_assert(sizeof(ObjectIdleClock) == sizeof(void*), "idle-clock layout unchanged");
    ObjectIdleClock clock;
    size_t charged = sizeof(clock);
    const void* first = reinterpret_cast<void*>(0x1000);
    const void* second = reinterpret_cast<void*>(0x2000);
    require(clock.allocated_bytes() == charged, "empty clock object accounted");
    const size_t needed = clock.allocation_bytes(first);
    require(needed == 4 * 4096 + 2048 && clock.allocation_bytes(first) == needed &&
                clock.allocated_bytes() == charged,
            "allocation estimate is exact and side-effect-free");
    require(clock.install(first, 17, charged) && charged == sizeof(clock) + needed &&
                clock.allocated_bytes() == charged,
            "every installed branch and leaf charged");
    require(clock.allocation_bytes(first) == 0 && clock.allocation_bytes(second) == 2048,
            "existing path costs zero; adjacent page needs only a leaf");
    const size_t before = charged;
    require(
        clock.install(first, 18, charged) && charged == before && clock.timestamp(first, 0) == 18,
        "existing-node write does not recharge");

    struct Retire {
        void* owner;
        void* payload;
        size_t bytes;
        ReadLocalRetireSink::ReclaimFn reclaim;
    };
    std::vector<Retire> retired;
    FlatStore store;
    KvBlockCache blocks;
    require(store.prepare_read_local(), "prepare clock reader lifetime");
    store.configure_read_local(true, {&retired,
                                      [](void* context, void* owner, void* payload, size_t bytes,
                                         ReadLocalRetireSink::ReclaimFn reclaim) {
                                          static_cast<std::vector<Retire>*>(context)->push_back(
                                              {owner, payload, bytes, reclaim});
                                      },
                                      &blocks});
    KvObj* object = put(store, "clock-owner");
    const size_t objects = store.object_bytes();
    store.configure_maxmemory(true, 1 << 20, MaxmemoryPolicy::NoEviction, 1);
    const size_t armed = store.object_bytes();
    require(armed >= objects + needed + sizeof(clock), "store includes clock nodes");
    auto* active = store.object_idle_slot()->load();
    for (unsigned i = 0; i < 8; ++i)
        require(active->allocated_bytes() == armed - objects &&
                    active->allocation_bytes(object) == 0 && store.object_bytes() == armed,
                "accounting walk leaves store and clock unchanged");
    store.configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction, 1);
    require(retired.size() == 1 && store.object_bytes() == armed,
            "retired clock remains charged until its grace period");
    for (const auto& record : retired) record.reclaim(record.owner, record.payload, record.bytes);
    retired.clear();
    require(store.object_bytes() == objects, "clock free removes exactly its charge");
    blocks.release_all();
}

static void aof_eviction() {
    idle_clock_accounting();
    lru_sample_order();
    for (bool armed : {false, true}) {
        FlatStore s(64);
        arm(s, armed);
        KvObj* old = put(s, "victim");
        KvObj* incoming = string_object("new");
        s.configure_maxmemory(true, 1 << 20, MaxmemoryPolicy::AllKeysRandom, 64);
        require(s.object_idle_install(hash("new"), incoming), "precharge incoming clock path");
        s.configure_maxmemory(true, s.object_bytes() + 12, MaxmemoryPolicy::AllKeysRandom, 64);
        uint64_t evicted = 0;
        s.bind_evicted_counter(&evicted);
        deletes.clear();
        require(s.atomic_admit(slice(std::string("new")), incoming),
                "atomic admission succeeds through eviction");
        require(evicted == 1 && s.size() == 0, "unrelated victim actually evicted");
        require(deletes == std::vector<std::string>{"victim"},
                "eviction emits exactly one independent AOF DEL");
        s.atomic_unadmit(incoming);
        kvobj_free(incoming);
    }
}

static void intents() {
    for (bool armed : {false, true}) {
        FlatStore s(64);
        arm(s, armed);
        KvObj* o = put(s, "pinned");
        s.configure_maxmemory(true, 1, MaxmemoryPolicy::AllKeysRandom, 64);
        s.configure_maxmemory(true, s.object_bytes() - kvobj_size(o),
                              MaxmemoryPolicy::AllKeysRandom, 64);
        require(FlatStoreRegressionTest::candidate(s) == o, "victim sampling positive control");
        require(s.atomic_script_pin(hash("pinned"), slice(std::string("pinned"))),
                "script pin created");
        require(s.atomic_has_script_intent(hash("pinned"), slice(std::string("pinned"))) &&
                    !s.atomic_has_record(hash("pinned"), slice(std::string("pinned"))),
                "intent exists without version record");
        require(FlatStoreRegressionTest::candidate(s) == nullptr &&
                    !s.budget_admit(slice(std::string("other"))),
                "ordinary eviction excludes intent-only key");
        require(s.size() == 1, "pinned predecessor retained");
        s.atomic_script_unpin(hash("pinned"), slice(std::string("pinned")));
        require(s.budget_admit(slice(std::string("other"))) && s.size() == 0,
                "unpin restores ordinary eviction");
    }
}

static KvObj* hash_object(const std::string& key) {
    auto* value = new HashVal;
    const char pair[] = {1, 'f', '1', '0'};
    require(value->append({pair, sizeof(pair)}), "hash field seeded");
    value->compact_payload_bytes = 3;
    value->ttls = new HashFieldTtl;
    require(value->ttls->set(slice(std::string("f")), 200), "hash field deadline installed");
    KvObj* object = kvobj_new_hash(slice(key), value);
    require(object != nullptr, "external hash allocation");
    hash_ttl_note_bytes(object);
    require(hash_ttl_field_count(object) == 1, "one field in real hash representation");
    return object;
}

static void imported_hash() {
    for (bool armed : {false, true}) {
        Group g({"imported"});
        FlatStore s;
        arm(s, armed);
        s.set_cached_now_ms(100);
        KvObj* o = hash_object("imported");
        require(s.field_expire_count() == 0, "destination has never registered a field deadline");
        require(s.atomic_admit(slice(g.state.keys[0]), o), "import admitted");
        g.prepare(s);
        g.install(s, 0, o);
        g.publish(s);
        g.finish(s);
        require(s.field_expire_count() != 0 && FlatStoreRegressionTest::field_index_size(s) == 1,
                "atomic APPLY registered imported field deadlines");
        s.set_cached_now_ms(201);
        require(s.active_expire_fields(1024) == 1 && s.size() == 0,
                "imported field expires on destination");
    }
}

static void field_index_failure() {
    FlatStore s;
    s.set_cached_now_ms(100);
    KvObj* o = hash_object("missed");
    require(s.insert(hash("missed"), o) == FlatStore::InsertResult::Inserted,
            "TTL-bearing hash seeded");
    flatstore_debug_fail_table_allocations(1);
    s.note_field_ttl(hash("missed"));
    require(g_flatstore_table_alloc_failures.load() == 0 &&
                FlatStoreRegressionTest::field_index_size(s) == 0,
            "first field-index allocation really failed");
    require(s.field_expire_count() != 0, "missed index must keep the lazy gate armed");
    // A later successful registration/removal must not erase knowledge of the unindexed key.
    s.note_field_ttl(hash("stale"));
    s.active_expire_fields(1024);
    require(FlatStoreRegressionTest::field_index_size(s) == 0 && s.field_expire_count() != 0,
            "stale-entry cleanup cannot disarm missed registration");
    s.set_cached_now_ms(201);
    uint32_t reaped = 0;
    const size_t before = kvobj_size(o);
    require(hash_ttl_active_reap(s, o, 201, reaped) && reaped == 1,
            "real lazy-reap dependency can collect missed field");
    s.note_object_size_change(before, kvobj_size(o));
    // This case verifies the gate, not the separate command-side shrink-accounting finding.
    s.clear();
    require(s.field_expire_count() == 0, "FLUSH resets sticky attention");
}

static void hash_bytes() {
    for (bool armed : {false, true}) {
        FlatStore s;
        arm(s, armed);
        for (unsigned i = 0; i < 12; i++) {
            s.set_cached_now_ms(100);
            KvObj* o = hash_object("one-field");
            require(s.insert(hash("one-field"), o) == FlatStore::InsertResult::Inserted,
                    "accounted hash seeded");
            s.note_field_ttl(hash("one-field"));
            require(s.object_bytes() == kvobj_size(o), "TTL bytes charged before reap");
            s.set_cached_now_ms(201);
            require(s.active_expire_fields(1024) == 1 && s.size() == 0,
                    "last hash field actively reaped");
            require(s.object_bytes() == 0, "last-field reaping leaves no phantom bytes");
        }
    }
}

static void deadline_allocation_failure() {
    FlatStore s;
    s.set_cached_now_ms(100);
    for (unsigned i = 0; i < 11; i++) put(s, "ttl-" + std::to_string(i), "value", 200);
    require(s.expire_count() == 11, "index at allocation-triggering occupancy");
    flatstore_debug_fail_table_allocations(1);
    require(s.set_expire(hash("ttl-0"), slice(std::string("ttl-0")), 400) ==
                FlatStore::TtlResult::Updated,
            "deadline extension completes despite attention allocation failure");
    require(g_flatstore_table_alloc_failures.load() == 0, "expiry-index growth allocation failed");
    s.set_cached_now_ms(201);
    KvObj* o = s.find(hash("ttl-0"), slice(std::string("ttl-0")));
    require(o && s.deadline(hash("ttl-0"), o) == 400,
            "inline deadline survives index allocation failure");
    s.set_cached_now_ms(401);
    require(s.find(hash("ttl-0"), slice(std::string("ttl-0"))) == nullptr,
            "extended deadline still expires");
}

// fix3a D3: every insertion path must reserve attention before changing the value.
static void deadline_insert_failure() {
    for (bool armed : {false, true}) {
        for (unsigned shape = 0; shape < 3; shape++) {
            FlatStore s(64);
            arm(s, armed);
            s.set_cached_now_ms(100);
            const std::string key = keys_at_slots(64, 50, 1, "deadline-")[0];
            KvObj* old = shape ? put(s, key, "old") : nullptr;
            if (shape == 2) {
                require(s.atomic_prepare_capacity(50) && s.rehashing(),
                        "old value held in the source table of a resize");
            }
            const size_t bytes = s.object_bytes();
            KvObj* incoming = string_object(key, "new", 200);
            flatstore_debug_fail_table_allocations(1);
            require(s.insert(hash(key), incoming) == FlatStore::InsertResult::MaxmemoryOom,
                    "insert refuses an unregistered deadline");
            require(g_flatstore_table_alloc_failures.load() == 0,
                    "insert reached the failing deadline allocation");
            require(s.find(hash(key), slice(key)) == old && s.expire_count() == 0 &&
                        s.object_bytes() == bytes,
                    "failed insert preserves value, expiry count and accounting");
            kvobj_free(incoming);
            put(s, key, "new", 200);
            s.set_cached_now_ms(201);
            for (unsigned i = 0; i < 32 && s.size(); i++) s.active_expire(1024);
            require(s.size() == 0 && s.expire_count() == 0,
                    "retry is actively reaped without a key lookup");
        }
    }
}

static void deadline_atomic_failure() {
    for (bool armed : {false, true}) {
        for (bool limited : {false, true}) {
            Group g({"atomic-deadline"});
            FlatStore s(64);
            arm(s, armed);
            s.set_cached_now_ms(100);
            const auto& key = g.state.keys[0];
            KvObj* old = put(s, key, "old");
            if (limited) s.configure_maxmemory(true, 1 << 20, MaxmemoryPolicy::VolatileRandom, 64);
            g.prepare(s);
            KvObj* incoming = string_object(key, "new", 200);
            // Remove eviction-clock allocation from the injected table allocation's path.
            if (limited) require(s.object_idle_install(hash(key), incoming), "clock prepared");
            flatstore_debug_fail_table_allocations(1);
            require(!s.atomic_admit(slice(key), incoming),
                    "atomic admission refuses an unregistered deadline");
            require(g_flatstore_table_alloc_failures.load() == 0 && s.expire_count() == 0 &&
                        s.find(hash(key), slice(key)) == old,
                    "atomic failure reached the index and preserved the predecessor");
            require(s.atomic_admit(slice(key), incoming), "deadline admission retry");
            require(s.expire_count() == 1, "deadline reserved before pointer exchange");
            if (limited) {
                require(!FlatStoreRegressionTest::candidate(s), "persistent predecessor not evictable");
                require(s.expire_count() == 1, "eviction sampling preserves a reserved deadline");
            }
            s.atomic_unadmit(incoming);
            require(s.expire_count() == 0 && s.find(hash(key), slice(key)) == old,
                    "abandoned install withdraws the temporary registration");
            require(s.atomic_admit(slice(key), incoming), "final admission");
            g.install(s, 0, incoming);
            g.publish(s);
            g.finish(s);
            s.set_cached_now_ms(201);
            for (unsigned i = 0; i < 32 && s.size(); i++) s.active_expire(1024);
            require(s.size() == 0 && s.expire_count() == 0, "atomic install reaped while idle");
        }

        for (bool overlap : {false, true}) {
            Group g({"rollback-deadline"}), later({"rollback-deadline"});
            FlatStore s(64);
            arm(s, armed);
            s.set_cached_now_ms(100);
            const auto& key = g.state.keys[0];
            put(s, key, "old", 200);
            // Grow the index, then empty it while the sole volatile predecessor is parked.
            for (unsigned i = 0; i < 11; i++) put(s, "helper-" + std::to_string(i), "v", 200);
            g.prepare(s);
            g.install(s, 0, nullptr);
            g.publish(s);
            if (overlap) {
                later.prepare(s);
                later.install(s, 0, nullptr);
                later.publish(s);
                later.aborted.store(true);
                later.epoch.store(1);
            }
            for (unsigned i = 0; i < 11; i++) {
                const auto helper = "helper-" + std::to_string(i);
                require(s.erase(hash(helper), slice(helper)), "helper removed");
            }
            require(s.size() == 0 && s.expire_count() == 0, "rollback index emptied");
            g.aborted.store(true);
            g.epoch.store(1);
            flatstore_debug_fail_table_allocations(1);
            require(s.atomic_sweep(UINT64_MAX, UINT64_MAX, 1) == 0,
                    "rollback defers before an unregistered restoration");
            require(g_flatstore_table_alloc_failures.load() == 0 && s.size() == 0 &&
                        s.expire_count() == 0 && s.atomic_pending_entries() == (overlap ? 2u : 1u),
                    "rollback allocation failed with all records and counts preserved");
            g.finish(s, true);
            require(!overlap || later.refs.load() == 0, "overlapping record released");
            require(s.size() == 1 && s.expire_count() == 1, "rollback restores registered TTL");
            s.set_cached_now_ms(201);
            for (unsigned i = 0; i < 32 && s.size(); i++) s.active_expire(1024);
            require(s.size() == 0, "restored deadline reaped without a lookup");
        }
    }
}

// snapfix2: writes continue between prepare and mark. A live-set-sized destination below the
// current capacity can become too small even without a FLUSH. Exercise ordinary and atomic
// admission with read-local both armed and disarmed, then finish the real capture and merge.
static void snapshot_prepared_growth() {
    for (bool armed : {false, true}) {
        FlatStore s(1024);
        arm(s, armed);
        put(s, "seed");
        require(s.snapshot_prepare(1, 100) == FlatStore::SnapshotWriteResult::Ready,
                "sparse prepare");
        require(s.atomic_prepare_capacity(512),
                "prepared atomic admission still uses current capacity");
        for (unsigned i = 0; i < 512; ++i) put(s, "prepared-" + std::to_string(i));
        require(s.size() == 513 && s.snapshot_mark(0, 100), "prepared growth fired before mark");
        // Fail before entering a merge that cannot terminate (the proposed unfloored patch).
        require(s.rehash_progress().current_capacity > s.size(),
                "prepared destination holds accepted keys");
        for (unsigned i = 0; i < 1000 && s.snapshot_active(); ++i) {
            s.snapshot_progress(4096, 2048);
            if (s.snapshot_take_chunk()) s.snapshot_handoff_complete();
        }
        require(!s.snapshot_active() && !s.snapshot_failed(), "prepared growth capture completed");
        for (unsigned i = 0; i < 1000 && s.rehashing(); ++i) FlatStoreRegressionTest::step(s);
        require(!s.rehashing() && s.size() == 513, "prepared growth merge completed without loss");
        for (unsigned i = 0; i < 512; ++i) {
            const std::string key = "prepared-" + std::to_string(i);
            require(s.find(hash(key), slice(key)), "prepared key survived capture and merge");
        }
    }
}

// rlresize: the current table cannot grow while prepared; it refuses only a full table. FLUSHALL in
// the prepare-to-mark window still reaches clear() (no capture is active yet). A 1024-slot
// replacement would let a small (e.g. shrunk) shard accept more keys than the prepared table can
// hold, and after the cut the post-capture merge would stall on a full destination forever.
static void flush_prepared_capacity() {
    snapshot_prepared_growth();
    for (bool armed : {false, true}) {
        FlatStore s(64);
        arm(s, armed);
        put(s, "before-flush");
        require(s.snapshot_prepare(1, 100) == FlatStore::SnapshotWriteResult::Ready,
                "prepared a post-cut table twice the current capacity");
        s.clear();
        std::vector<std::string> keys;
        for (unsigned i = 0; i < 256; i++) {  // a prepared store refuses keys only when full
            const std::string key = "after-flush-" + std::to_string(i);
            KvObj* o = string_object(key);
            if (s.insert(hash(key), o) != FlatStore::InsertResult::Inserted) {
                kvobj_free(o);
                break;
            }
            keys.push_back(key);
        }
        require(!keys.empty() && s.snapshot_mark(0, 100), "prepared table published at the cut");
        for (unsigned i = 0; i < 1000 && s.snapshot_active(); i++) {
            s.snapshot_progress(4096, 2048);
            if (s.snapshot_take_chunk()) s.snapshot_handoff_complete();
        }
        require(!s.snapshot_active() && !s.snapshot_failed(),
                "capture of the post-flush table finished");
        for (unsigned i = 0; i < 100000 && s.rehashing(); i++) FlatStoreRegressionTest::step(s);
        if (s.rehashing()) {
            const auto stalled = s.rehash_progress();
            std::fprintf(stderr,
                         "armed=%d merge stalled: %zu post-flush keys, %u-slot destination, "
                         "old cursor %u/%u, %u keys unmoved\n",
                         armed, keys.size(), stalled.current_capacity, stalled.cursor,
                         stalled.old_capacity, stalled.old_live);
        }
        require(!s.rehashing(),
                "post-capture merge completes: the prepared table holds the flushed shard");
        require(s.size() == keys.size(), "every accepted post-flush key survives the merge");
        for (const auto& key : keys)
            require(s.find(hash(key), slice(key)) != nullptr, "post-flush key readable");
        require(s.find(hash("before-flush"), slice(std::string("before-flush"))) == nullptr,
                "flushed key stays deleted");
        require(s.insert(hash("after-merge"), string_object("after-merge")) ==
                    FlatStore::InsertResult::Inserted,
                "the shard accepts new keys after the merge");
    }
}


// WORD-PUBLISH's direct storage contract. --negative controls are separate builds that
// remove one mechanism; each named case must then fail an assertion below.
static void wordpub_counter_lifetime() {
    FlatStore s;
    require(s.word_publish_incr() == 0 && s.word_publish_ttl() == 0 &&
                s.word_publish_unaligned() == 0, "cold counters start zero");
    const std::string key = "abcdefgh";
    const auto h = hash(key);
    auto* o = kvobj_new_int(slice(key), 1, 100000, true);
    require(o && s.insert(h, o) == FlatStore::InsertResult::Inserted, "counter fixture");

    require(s.try_publish_int(h, o, 2) == FlatStore::OverwriteResult::Updated,
            "unarmed counter publication");
    arm(s, true);  // Replaces the pending allocation; lifetime counters must survive it.
    require(s.word_publish_incr() == 1, "cold counters survive arming");
    require(s.set_expire(h, slice(key), 200000) == FlatStore::TtlResult::Updated,
            "armed counter publication");
    s.clear();
    require(s.word_publish_incr() == 1 && s.word_publish_ttl() == 1 &&
                s.word_publish_unaligned() == 0, "cold counters survive clear");
}

static void wordpub_integer() {
    for (bool armed : {false, true}) {
        for (bool ttl : {false, true}) {
            FlatStore s;
            arm(s, armed);
            const std::string key = "abcdefgh";
            const auto h = hash(key);
            auto* o = kvobj_new_int(slice(key), 7, ttl ? 100000 : -1, ttl);
            require(o && word_publish_aligned(o->val_ptr()), "fixture aligned integer");
            require(s.insert(h, o) == FlatStore::InsertResult::Inserted, "insert integer");
            const auto bytes_before = s.object_bytes();
            for (int64_t v : std::array<int64_t, 4>{8, -9, INT64_MAX, INT64_MIN}) {
                require(s.try_publish_int(h, o, v) == FlatStore::OverwriteResult::Updated,
                        "eligible integer publishes in place");
                require(s.find(h, slice(key)) == o && o->int_value() == v,
                        "integer pointer and value");
                require(s.deadline(h, o) == (ttl ? 100000 : -1), "integer preserves TTL");
                require(s.object_bytes() == bytes_before, "integer resident accounting unchanged");
            }
            require(s.word_publish_incr() == 4, "integer counter exact");
            word_publish_suppressed = true;
            require(s.try_publish_int(h, o, 0) == FlatStore::OverwriteResult::NotPossible,
                    "claim suppression preserves version path");
            word_publish_suppressed = false;
            require(s.atomic_script_pin(h, slice(key)), "pin integer key");
            require(s.try_publish_int(h, o, 0) == FlatStore::OverwriteResult::NotPossible,
                    "pending script pin refuses integer update");
            s.atomic_script_unpin(h, slice(key));
            Group pending({key});
            pending.prepare(s);
            pending.install(s, 0, kvobj_new_int(slice(key), 11, ttl ? 100000 : -1, ttl));
            pending.publish(s);
            auto* physical = s.find_resident(h, slice(key));
            require(s.try_publish_int(h, physical, 12) == FlatStore::OverwriteResult::NotPossible,
                    "pending atomic entry refuses in-place update");
            pending.finish(s, true);
        }
    }
}
static void wordpub_unaligned() {
    // Cover all residues, both TTL layouts and DB-0 KeyExt.
    for (size_t length = 1; length <= 264; ++length) {
        for (bool ttl : {false, true}) {
            const std::string key_bytes(length, 'x');
            auto* probe = kvobj_new_int(slice(key_bytes), 7, ttl ? 100000 : -1, ttl);
            require(probe && probe->int_word_aligned() == word_publish_aligned(probe->val_ptr()),
                    "early alignment matches decoded address");
            kvobj_free(probe);
        }
    }
    FlatStore s;
    arm(s, true);
    const std::string key = "abc";
    auto* o = kvobj_new_int(slice(key), 7);
    require(o && !word_publish_aligned(o->val_ptr()), "fixture unaligned integer");
    require(s.insert(hash(key), o) == FlatStore::InsertResult::Inserted, "insert unaligned");

    require(s.try_publish_int(hash(key), o, 8) == FlatStore::OverwriteResult::NotPossible,
            "unaligned integer fallback");
    require(s.word_publish_unaligned() == 0, "unaligned integer has no counter write");
    auto* replacement = kvobj_new_int(slice(key), 8);
    require(replacement != o && s.insert(hash(key), replacement) == FlatStore::InsertResult::Inserted,
            "replacement fallback keeps old path");
    require(s.find(hash(key), slice(key)) == replacement && replacement->int_value() == 8,
            "replacement value");
}
static void wordpub_deadline() {
    for (bool extended : {false, true}) {
        FlatStore s;
        arm(s, true);
        const std::string key(extended ? 256 : 8, 'k');
        const auto h = hash(key);
        auto* o = kvobj_new_int(slice(key), 7, 100000);
        require(o && word_publish_aligned(o->tail() + o->klen_ext_bytes()) == !extended,
                "fixture deadline alignment");
        require(s.insert(h, o) == FlatStore::InsertResult::Inserted, "insert deadline");

        require(s.set_expire(h, slice(key), 200000) == FlatStore::TtlResult::Updated,
                "deadline update");
        auto* after = s.find(h, slice(key));
        require((after == o) == !extended, "deadline identity follows alignment");
        require(after->read_local_expire_at_ms(after->read_local_flags()) == 200000,
                "deadline acquired value");
        require(s.word_publish_ttl() == (extended ? 0 : 1), "deadline counter");
        require(s.word_publish_unaligned() == (extended ? 1 : 0), "deadline fallback counter");
        require(s.persist(h, slice(key)) == FlatStore::TtlResult::Updated, "persist update");
        after = s.find(h, slice(key));
        require(after->read_local_expire_at_ms(after->read_local_flags()) == -1,
                "persist acquired deadline");
        require(s.word_publish_ttl() == (extended ? 0 : 2), "persist counter");
    }
}
static void wordpub_pending() {
    FlatStore s;
    arm(s, true);
    const std::string key = "abcdefgh";
    const auto h = hash(key);
    auto* o = kvobj_new_int(slice(key), 7, 100000);
    require(s.insert(h, o) == FlatStore::InsertResult::Inserted, "pending insertion");
    Group pending({key});
    pending.prepare(s);
    pending.install(s, 0, kvobj_new_int(slice(key), 11, 100000));
    pending.publish(s);
    auto* physical = s.find_resident(h, slice(key));

    require(s.try_publish_int(h, physical, 12) == FlatStore::OverwriteResult::NotPossible,
            "pending atomic prevents integer publication");
    require(s.try_publish_deadline(h, physical, 200000) == FlatStore::TtlResult::NoChange,
            "pending atomic prevents deadline publication");
    require(s.word_publish_incr() == 0 && s.word_publish_ttl() == 0,
            "pending atomic counters stay zero");
    pending.finish(s, true);
}
static void wordpub_snapshot() {
    for (bool armed : {false, true}) {
        FlatStore s;
        arm(s, armed);
        const std::string key = "abcdefgh";
        const auto h = hash(key);
        auto* o = kvobj_new_int(slice(key), 7, 100000);
        require(s.insert(h, o) == FlatStore::InsertResult::Inserted, "snapshot insertion");
        require(s.snapshot_prepare(1, 100) == FlatStore::SnapshotWriteResult::Ready &&
                    s.snapshot_mark(0, 100), "snapshot frozen");

        require(s.try_publish_int(h, o, 8) == FlatStore::OverwriteResult::NotPossible,
                "snapshot keeps immutable integer preimage");
        require(s.try_publish_deadline(h, o, 200000) == FlatStore::TtlResult::NoChange,
                "snapshot keeps immutable deadline preimage");
        require(o->int_value() == 7 && o->expire_at_ms() == 100000, "snapshot source unchanged");
        s.snapshot_cancel();
    }
}
static void wordpub_concurrent() {
    FlatStore s;
    arm(s, true);
    const std::string key = "abcdefgh";
    const auto h = hash(key);
    constexpr int64_t stride = (int64_t{1} << 32) + 1;
    constexpr int64_t deadline_a = 0x1111111122222222;
    constexpr int64_t deadline_b = 0x3333333344444444;
    auto* o = kvobj_new_int(slice(key), 0, deadline_a);
    require(o && word_publish_aligned(o->val_ptr()), "concurrent alignment");
    require(s.insert(h, o) == FlatStore::InsertResult::Inserted, "concurrent insertion");
    constexpr int64_t count = 100000;
    std::barrier start(2);
    std::atomic<bool> finished{false};
    std::thread reader([&] {
        const uint8_t flags = o->read_local_flags();
        start.arrive_and_wait();
        int64_t previous = 0;
        do {
            const int64_t value = o->read_local_int_value(flags);
            require(value >= previous && value <= count * stride && value % stride == 0, "acquired integer monotonic and written");
            previous = value;
            const int64_t deadline = o->read_local_expire_at_ms(flags);
            require(deadline == deadline_a || deadline == deadline_b, "acquired deadline was written");
        } while (!finished.load(std::memory_order_acquire));
        require(o->read_local_int_value(flags) == count * stride, "final integer acquire");
    });

    start.arrive_and_wait();
    for (int64_t value = 1; value <= count; ++value) {
        require(s.try_publish_int(h, o, value * stride) == FlatStore::OverwriteResult::Updated,
                "concurrent owner publishes");
        require(s.set_expire(h, slice(key), value & 1 ? deadline_b : deadline_a) ==
                    FlatStore::TtlResult::Updated, "concurrent owner deadline");
    }
    finished.store(true, std::memory_order_release);
    reader.join();
    require(s.find(h, slice(key)) == o, "concurrent object identity");
    require(s.word_publish_incr() == count && s.word_publish_ttl() == count,
            "concurrent counters");
}

int main(int argc, char** argv) {
    require(argc == 2, "select one named regression");
    struct Case {
        const char* name;
        void (*run)();
    };
    const Case cases[] = {{"wordpub-counters", wordpub_counter_lifetime},
                          {"wordpub-pending", wordpub_pending},
                          {"wordpub-snapshot", wordpub_snapshot},
                          {"wordpub-integer", wordpub_integer},
                          {"wordpub-unaligned", wordpub_unaligned},
                          {"wordpub-deadline", wordpub_deadline},
                          {"wordpub-concurrent", wordpub_concurrent},
                          {"unlinked", unlinked},
                          {"randomkey", randomkey},
                          {"rehash", rehash_capacity},
                          {"rollback", rollback},
                          {"snapshot-eviction", snapshot_eviction},
                          {"flags", flags},
                          {"aof-eviction", aof_eviction},
                          {"intents", intents},
                          {"imported-hash", imported_hash},
                          {"field-index-failure", field_index_failure},
                          {"hash-bytes", hash_bytes},
                          {"deadline-allocation-failure", deadline_allocation_failure},
                          {"deadline-insert-failure", deadline_insert_failure},
                          {"deadline-atomic-failure", deadline_atomic_failure},
                          {"flush-prepared-capacity", flush_prepared_capacity}};
    for (const auto& c : cases)
        if (std::strcmp(argv[1], c.name) == 0) {
            c.run();
            std::printf("PASS storage %s\n", c.name);
            return 0;
        }
    require(false, "unknown regression");
}
