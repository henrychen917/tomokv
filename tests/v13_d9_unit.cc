// D9: slot promises, growth during a snapshot and migration debt, on a real FlatStore. One
// owner, no network, scheduler or clock. Each case runs in a child process, so a crash is one
// failed row with its abort site. TOMO_D9_BASE builds the same cases against the base store
// with its callers' own sequence.
#include "src/store/flatstore.h"
#include "v13_calendar_bytes.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <execinfo.h>
#include <functional>
#include <latch>
#include <map>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace tomo;

static void check(bool ok, const char* reason) {
    if (ok) return;
    std::fprintf(stderr, "  check failed: %s\n", reason);
    std::_Exit(1);
}

namespace tomo {
struct ScatterState {
    std::vector<std::string> keys;
};
Slice xshard_atomic_key_slice(const ScatterState* group, uint32_t i) {
    return Slice(group->keys.at(i));
}
uint64_t xshard_atomic_key_hash(const ScatterState* group, uint32_t i) {
    return FlatStore::hash_key(xshard_atomic_key_slice(group, i));
}
bool AofProducer::record_delete(Slice, uint64_t) { return true; }
void notify_flat_store_emit(const FlatStore*, uint32_t, NotifyEventId, Slice) {}
// Reaching any of these is a fixture error, never a silent success.
bool AofProducer::record_post_image_buffered(FlatStore&, uint64_t, Slice, uint64_t) { std::abort(); }
bool hash_ttl_active_reap(FlatStore&, KvObj*, int64_t, uint32_t&) { std::abort(); }
void atomic_cancel_unit_record(AtomicEntry&) { std::abort(); }
void atomic_cancel_unit_intent(AtomicScriptIntent&) { std::abort(); }
void atomic_shutdown_unit_intent(AtomicScriptIntent&) { std::abort(); }
void atomic_free_unit_intent(UnitRef*) { std::abort(); }
HashVal::~HashVal() { std::abort(); }
ZsetVal::~ZsetVal() { std::abort(); }
StreamVal::~StreamVal() { std::abort(); }
#ifndef TOMO_D9_BASE
ReclaimResult HashVal::reclaim_one() { std::abort(); }
ReclaimResult ZsetVal::reclaim_one() { std::abort(); }
ReclaimResult StreamVal::reclaim_one() { std::abort(); }
#endif
uint64_t stream_groups_allocation_bytes(const void*) { std::abort(); }

const SnapshotTypeHooks& snapshot_type_hooks(Type type) {
    check(type == Type::String, "only strings are captured here");
    static const SnapshotTypeHooks hooks{
        [](const KvObj& o, SnapshotSaveCursor& c, uint8_t& encoding) {
            c.object = &o;
            c.total = o.str_value().n;
            encoding = 0;
            return SnapshotHookStatus::Ok;
        },
        [](SnapshotSaveCursor& c, uint8_t* out, size_t room, size_t& written) {
            written = std::min<uint64_t>(room, c.total - c.offset);
            std::memcpy(out, c.object->str_value().p + c.offset, written);
            c.offset += written;
            return SnapshotHookStatus::Ok;
        },
        nullptr};
    return hooks;
}

struct FlatStoreRegressionTest {
    static bool start(FlatStore& s, uint32_t cap) { return s.start_rehash(cap); }
    static const uint64_t* words(const FlatStore& s, int t) { return s.tab_[t]; }
    static uint32_t cap(const FlatStore& s, int t = 0) { return s.cap_[t]; }
    static uint32_t live(const FlatStore& s, int t = 0) { return s.live_[t]; }
    static uint32_t dead(const FlatStore& s, int t = 0) { return s.tombs_[t]; }
    static uint32_t cursor(const FlatStore& s) { return s.rehash_pos_; }
    static void raw(FlatStore& s, KvObj* o) {
        const auto h = FlatStore::hash_key(o->key());
        check(s.read_local_enabled() ? s.insert_into_read_local(0, h, o, true)
                                     : s.insert_into(0, h, o, true),
              "raw insertion");
    }
#ifndef TOMO_D9_BASE
    static uint64_t debt(const FlatStore& s, uint32_t n) { return s.slot_debt(n); }
    static void evacuate(FlatStore& s, uint64_t n) { s.evacuate(n); }
    static bool rebuild(FlatStore& s, uint32_t n) { return s.rebuild_current(n); }
    static const ResizeRetirement* reservation(const FlatStore& s) {
        return s.read_local_store_state_required().resize_retirement.get();
    }
    static bool published(const FlatStore& s) {
        if (!s.read_local_enabled_) return true;
        ReadLocalTopology root;
        if (!s.read_local_snapshot_topology(root)) return false;
        for (int i = 0; i < 2; ++i)
            if (root.tables[i].slots != s.tab_[i] || root.tables[i].cap != s.cap_[i] ||
                root.tables[i].mask != s.mask_[i]) return false;
        return true;
    }
#endif
};
}  // namespace tomo

namespace {
using Peek = FlatStoreRegressionTest;
using Insert = FlatStore::InsertResult;
using Snapshot = FlatStore::SnapshotWriteResult;

#ifdef TOMO_D9_BASE
constexpr bool kBase = true;
// The base callers: one preflight, then admissions and installs, with nothing held between.
struct Promise {
    FlatStore& s;
    const bool ok;
    Promise(FlatStore& store, uint32_t n) : s(store), ok(store.atomic_prepare_capacity(n)) {}
    explicit operator bool() const { return ok; }
    bool admit(uint64_t, Slice key, const KvObj* o) { return s.atomic_admit(key, o); }
};
uint32_t promised(const FlatStore&) { return 0; }
#else
constexpr bool kBase = false;
using Promise = FlatStore::SlotPromise;
uint32_t promised(const FlatStore& s) { return s.slot_promises(); }
#endif

// The oracle's own arithmetic: 70% of the slots, less every owed one.
int64_t limit(uint64_t cap) { return static_cast<int64_t>((cap * 70 - 1) / 100); }
int64_t room(const FlatStore& s) {
    return limit(Peek::cap(s)) - Peek::live(s) - Peek::dead(s) - Peek::live(s, 1) - promised(s);
}
uint64_t left(const FlatStore& s) { return Peek::cap(s, 1) - Peek::cursor(s); }
// Objects, versions and slots only. Pressure also charges live metadata and recycled blocks.
size_t charged(const FlatStore& s) {
    return s.object_bytes() + size_t(s.size()) * FlatStore::kSlotOverheadPerKey;
}

std::string key(uint32_t i, const char* prefix = "k") { return prefix + std::to_string(i); }
uint64_t hash(const std::string& k) { return FlatStore::hash_key(Slice(k)); }
std::string text(const std::string& k) { return "value of " + k; }
KvObj* value(const std::string& k) {
    auto* o = kvobj_new_string(Slice(k), Slice(text(k)));
    check(o != nullptr, "allocate a value");
    return o;
}
KvObj* sized(const std::string& k, size_t bytes) {
    auto* o = kvobj_new_string(Slice(k), Slice(std::string(bytes, 'x')));
    check(o != nullptr, "allocate a sized value");
    return o;
}
bool put(FlatStore& s, KvObj* o) {
    if (s.insert(FlatStore::hash_key(o->key()), o) == Insert::Inserted) return true;
    kvobj_free(o);
    return false;
}
bool put(FlatStore& s, const std::string& k) { return put(s, value(k)); }
void expect(FlatStore& s, const std::string& k) {
    auto* o = s.find_resident(hash(k), Slice(k));
    if (!o || !(o->str_value() == Slice(text(k)))) {
        std::fprintf(stderr, "  key %s: %s\n", k.c_str(), o ? "wrong value" : "lost");
        std::_Exit(1);
    }
}

// Objects and tables are retired as a real owner does it; a queued table stays allocated.
struct Owner {
    KvBlockCache blocks;
    ResizeRetireQueue retired;
    ReadLocalRetireSink sink() {
        return {this,
                [](void*, void* store, void* p, size_t n, ReadLocalRetireSink::ReclaimFn fn) {
                    fn(store, p, n);
                },
                &blocks, nullptr,
                [](void* self, ResizeRetirement* record, uint64_t* table) {
                    static_cast<Owner*>(self)->retired.push(record, table, 1);
                }};
    }
    void arm(FlatStore& s, bool armed) {
        if (!armed) return;
        check(s.prepare_read_local(), "prepare the read-local state");
        s.configure_read_local(true, sink());
    }
    ~Owner() { blocks.release_all(); }
};

void drain(FlatStore& s) {
    // A table that is still too large after one halving is halved again.
    for (uint64_t i = 2 * uint64_t{Peek::cap(s, 1)}; s.rehashing(); i--) {
        const auto before = left(s);
        const auto from = Peek::cap(s, 1);
        check(i && s.active_expire(0), "maintenance reports migration work");
        check(!s.rehashing() || Peek::cap(s, 1) < from || left(s) < before,
              "maintenance advances without inserts");
    }
}

// One grouped owner pass, step for step as the scatter engine runs it.
struct Pass {
    ScatterState group;
    std::vector<KvObj*> values;  // nullptr deletes
    std::atomic<uint64_t> epoch{0};
    std::atomic<uint32_t> refs{1};
    std::atomic<bool> aborted{false};
    void* entry = nullptr;
    explicit Pass(std::vector<std::string> keys) { group.keys = std::move(keys); }
    static Pass* named(uint32_t n, const char* prefix) {
        std::vector<std::string> keys;
        for (uint32_t i = 0; i < n; i++) keys.push_back(key(i, prefix));
        return new Pass(std::move(keys));
    }
    uint32_t size() const { return static_cast<uint32_t>(group.keys.size()); }
    Slice name(uint32_t i) const { return Slice(group.keys[i]); }
    // Object-backed groups have one rounded entry with a pointer per occurrence.
    size_t record_bytes() const {
        return kBase ? 0 : good_size(sizeof(AtomicEntry) + size() * sizeof(KvObj*));
    }
    void build() {
        for (const auto& k : group.keys) values.push_back(value(k));
    }
    void prepare(FlatStore& s, uint64_t conn = 1) {
        uint64_t members = 0;
        for (const auto& k : group.keys) members |= atomic_membership_bit(hash(k));
        entry = s.atomic_prepare_group(&group, 0, size(), &epoch, &refs, &aborted, conn, nullptr,
                                       members);
        check(entry != nullptr, "group entry");
    }
    bool admit(FlatStore& s, Promise& promise, uint32_t* refused_at = nullptr) {
        for (uint32_t i = 0; i < size(); i++) {
            if (promise.admit(hash(group.keys[i]), name(i), values[i])) continue;
            if (refused_at) *refused_at = i;
            while (i--) s.atomic_unadmit(values[i]);
            return false;
        }
        return true;
    }
    void install(FlatStore& s) {
        size_t parked = 0, installed = 0;
        for (uint32_t i = 0; i < size(); i++) {
            if (values[i]) installed += kvobj_size(values[i]);
            KvObj* old = s.atomic_install_group(entry, hash(group.keys[i]), name(i), values[i]);
            if (old) parked += kvobj_size(old);
        }
        s.atomic_finish_group_install(parked, installed);
        s.atomic_publish_group(entry, false);
    }
    void settle(FlatStore& s, uint64_t ticket = 1) {
        epoch.store(ticket);
        check(s.atomic_sweep(UINT64_MAX, UINT64_MAX, 1) && refs == 0, "group collapses");
        delete this;
    }
    // Preflight, admissions, installs. False if the pass was refused.
    bool run(FlatStore& s) {
        Promise promise(s, size());
        if (!promise) return false;
        prepare(s);
        check(admit(s, promise), "admission without a limit");
        install(s);
        return true;
    }
};

// Disjoint groups with tickets in installation order have a safe boundary
// after every entry. Pressure must make exactly one release per unit of work.
void settle_ordered(FlatStore& s, const std::vector<Pass*>& passes) {
    size_t remaining = passes.size();
    check(s.atomic_pending_entries() == remaining, "every group linked");
    uint64_t ticket = 0;
    for (Pass* pass : passes) pass->epoch.store(++ticket);
    // The historical D9 reproducer predates the bounded sweep.
    if (kBase && remaining) check(s.atomic_sweep(UINT64_MAX, UINT64_MAX, 1), "groups collapse");
    for (Pass* pass : passes) {
        if (!kBase) {
            check(pass->refs == 1, "next group still pinned");
            check(s.atomic_sweep(UINT64_MAX, UINT64_MAX, 1) &&
                      s.atomic_pending_entries() == remaining - 1, "one group per sweep");
        }
        check(pass->refs == 0, "group released in ticket order");
        --remaining;
        delete pass;
    }
}

// The frozen image, read back as its records.
std::map<std::string, std::string> finish_capture(FlatStore& s) {
    std::vector<uint8_t> bytes;
    bool end = false;
    while (!end) {
        s.snapshot_progress(kSnapshotChunkBytes, 512);
        check(!s.snapshot_failed(), "capture progress");
        if (auto chunk = s.snapshot_take_chunk()) {
            end = chunk->flags & SnapshotFrameEnd;
            bytes.insert(bytes.end(), chunk->bytes.begin(), chunk->bytes.end());
            s.snapshot_handoff_complete();
        }
    }
    check(!s.snapshot_active(), "capture ends");
    std::map<std::string, std::string> image;
    for (size_t at = 0; at < bytes.size();) {
        const uint8_t* p = bytes.data() + at;
        const uint32_t nk = snapshot_get_u32(p + 8);
        const uint64_t nv = snapshot_get_u64(p + 16);
        const char* k = reinterpret_cast<const char*>(p + 32);
        check(bytes.size() - at >= 32 + nk + nv, "whole record");
        check(image.emplace(std::string(k, nk), std::string(k + nk, nv)).second, "one record per key");
        at += 32 + nk + nv;
    }
    return image;
}
void check_image(const std::map<std::string, std::string>& image, uint32_t seeds,
                 const char* prefix = "seed") {
    check(image.size() == seeds, "the image holds exactly the keys at the cut");
    for (uint32_t i = 0; i < seeds; i++) {
        const auto found = image.find(key(i, prefix));
        check(found != image.end() && found->second == text(key(i, prefix)), "image value");
    }
}
void cut(FlatStore& s) {
    for (;;) {
        const auto state = s.snapshot_prepare(1, 100);
        check(state != Snapshot::Error, "prepare the cut");
        if (state == Snapshot::Ready) break;
    }
    check(s.snapshot_mark(0, 100), "mark the cut");
}

// The historical store retains allocations after withdrawing an admission.
// Warm those allocations before measuring its slot boundary. The integrated
// store must hit that boundary on the first admission.
void warm_base(FlatStore& s, const std::vector<KvObj*>& values) {
    if constexpr (kBase) {
        for (auto* value : values) {
            check(s.atomic_admit(value->key(), value), "warm base admission");
            s.atomic_unadmit(value);
        }
    }
}

// ---- a pass keeps its slots ----

// M.D9: the pass's own evictions leave the table sparse and halve it before the installs.
void sparse(bool armed) {
    constexpr uint32_t cap = 2 * FlatStore::kMinCap, n = cap / 2 + 1;  // above cap / 3
    Owner owner;
    FlatStore s(cap);
    owner.arm(s, armed);
    check(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::AllKeysRandom, 64), "limits on");
    const size_t big = 4096;
    check(put(s, sized("victim", big)), "victim");
    Pass& pass = *Pass::named(n, "new");
    size_t bytes = 0;
    for (uint32_t i = 0; i < n; i++) {
        pass.values.push_back(sized(pass.group.keys[i], i + 1 == n ? big : 1));
        bytes += kvobj_size(pass.values[i]);
    }
    warm_base(s, pass.values);
    uint64_t evicted = 0;
    s.bind_evicted_counter(&evicted);
    // Only the last admission must evict, with or without slot bytes in the charge.
    const uint64_t budget = s.accounted_bytes() + pass.record_bytes() + bytes - 1;
    check(s.configure_maxmemory(true, budget, MaxmemoryPolicy::AllKeysRandom, 64), "budget");
    {
        Promise promise(s, n);
        check(bool(promise), "preflight");
        pass.prepare(s);
        check(pass.admit(s, promise) && evicted == 1 && s.size() == 0, "the pass evicts");
        std::fprintf(stderr, "  %u keys promised, table %u -> %u slots during admission\n", n, cap,
                     Peek::cap(s));
        pass.install(s);
        check(Peek::cap(s) == cap, "no shrink inside the pass");
    }
    for (uint32_t i = 0; i < n; i++)
        check(s.find_resident(hash(pass.group.keys[i]), pass.name(i)), "every key installed");
    pass.settle(s);
    check(s.accounted_bytes() <= budget && promised(s) == 0, "within budget, nothing promised");
}

// The same when a shrink is already running at the preflight, which finishes it.
void underway(bool armed) {
    Owner owner;
    FlatStore s(1024);
    owner.arm(s, armed);
    check(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::AllKeysRandom, 64), "limits on");
    constexpr size_t bytes = 1000;
    for (uint32_t i = 0; i < 180; i++) check(put(s, sized(key(i, "victim"), bytes)), "victim");
    check(s.erase(hash("victim0"), Slice(std::string("victim0"))) && s.rehashing() &&
              Peek::cap(s) == 512,
          "a shrink is under way");
    Pass& pass = *Pass::named(175, "new");
    for (const auto& k : pass.group.keys) pass.values.push_back(sized(k, bytes));
    warm_base(s, pass.values);
    uint64_t evicted = 0;
    s.bind_evicted_counter(&evicted);
    check(s.configure_maxmemory(true, s.accounted_bytes(), MaxmemoryPolicy::AllKeysRandom, 64),
          "no spare budget");
    {
        Promise promise(s, pass.size());
        check(bool(promise), "preflight during the shrink");
        pass.prepare(s);
        check(pass.admit(s, promise) && evicted >= 90, "evictions leave the table sparse again");
        std::fprintf(stderr, "  %lu evicted, %u slots for %u keys\n", evicted, Peek::cap(s),
                     pass.size());
        pass.install(s);
    }
    for (uint32_t i = 0; i < pass.size(); i++)
        check(s.find_resident(hash(pass.group.keys[i]), pass.name(i)), "every key installed");
    pass.settle(s);
    check(promised(s) == 0, "nothing promised");
}

// Two passes hold promises at once; the second one's preflight must count the first.
void overlap(bool armed) {
    Owner owner;
    FlatStore s(64);
    owner.arm(s, armed);
    Pass &a = *Pass::named(44, "a"), &b = *Pass::named(44, "b");
    a.build();
    b.build();
    {
        Promise first(s, a.size());
        {
            Promise second(s, b.size());
            check(first && second, "both preflights");
            if (!kBase) check(promised(s) == 88 && room(s) >= 0, "the sum is held");
            a.prepare(s, 1);
            b.prepare(s, 2);
            check(a.admit(s, first) && b.admit(s, second), "admit both");
            b.install(s);
            a.install(s);
        }
        if (!kBase) check(promised(s) == 44, "only the inner promise returned");
    }
    check(promised(s) == 0 && s.size() == 88, "both returned");
    for (uint32_t i = 0; i < 44; i++) expect(s, key(i, "a")), expect(s, key(i, "b"));
    settle_ordered(s, {&b, &a});
}

// Once G holds the last room, an ordinary insertion, an evacuation step and a growth during
// capture must all leave it: G installs last.
void others(bool armed) {
    for (const bool capture : {false, true}) {
        Owner owner;
        FlatStore s(64);
        owner.arm(s, armed);
        if (capture) {
            for (uint32_t i = 0; i < 40; i++) check(put(s, key(i, "seed")), "seed");
            cut(s);
        }
        const uint32_t cap = Peek::cap(s);
        const auto keep = capture ? (Peek::cap(s, 1) + 15) / 16 : 0;  // the merge's own share
        Pass& g = *Pass::named(static_cast<uint32_t>(room(s) - keep), "g");
        g.build();
        {
            Promise promise(s, g.size());
            check(bool(promise) && Peek::cap(s) == cap, "G takes exactly the last room");
            g.prepare(s);
            check(g.admit(s, promise), "admit G");
            // Few enough that the base sees no reason to grow, and more than G leaves.
            for (uint32_t i = 0; i < 40; i++) check(put(s, key(i, "other")), "ordinary insertion");
            for (uint32_t i = 0; i < 10; i++)
                check(s.erase(hash(key(i, "other")), Slice(key(i, "other"))), "ordinary delete");
            for (uint32_t i = 0; i < 4; i++) s.active_expire(0);  // evacuation steps
            if (!kBase) check(promised(s) == g.size() && room(s) >= 0, "G's slots are still free");
            g.install(s);
        }
        check(promised(s) == 0, "returned");
        if (capture) {
            if (!kBase) check(Peek::cap(s) > cap, "the post-cut table grew around G");
            check_image(finish_capture(s), 40);
        }
        for (const auto& k : g.group.keys) expect(s, k);
        for (uint32_t i = 10; i < 40; i++) expect(s, key(i, "other"));
        g.settle(s);
        drain(s);
    }
}

// Every way out of a pass returns its slots and its bytes exactly once.
void exits(bool armed) {
    Owner owner;
    FlatStore s(64);
    owner.arm(s, armed);
    check(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::NoEviction, 1), "limits on");
    for (uint32_t i = 0; i < 30; i++) check(put(s, key(i)), "resident");
    const uint32_t cap = Peek::cap(s);
    const int64_t free = room(s);
    const auto balanced = [&](size_t bytes, const char* why) {
        check(promised(s) == 0 && room(s) == free && charged(s) == bytes, why);
    };
    const size_t before = charged(s);
    {
        Promise promise(s, 5);
        if (!kBase) check(room(s) == free - 5, "exactly five slots are held");
    }
    balanced(before, "a preflight that is never used");
    try {
        Promise promise(s, 5);
        throw 1;
    } catch (int) {
    }
    balanced(before, "an exception between preflight and install");
    flatstore_debug_fail_table_allocations(1);
    {
        Promise promise(s, 40);
        check(!promise, "refused without memory");
    }
    check(!g_flatstore_table_alloc_failures && Peek::cap(s) == cap && !s.rehashing(),
          "a refused preflight changes nothing");
    balanced(before, "a refused preflight");
    {
        // Admitted, then abandoned: the claims defer it, or another owner aborts the group.
        Pass& pass = *Pass::named(8, "gone");
        pass.build();
        warm_base(s, pass.values);
        const size_t warm = charged(s);
        size_t prefix_budget = 0;
        {
            Promise promise(s, 8);
            pass.prepare(s);
            for (uint32_t i = 0; i < pass.size(); ++i) {
                check(promise.admit(hash(pass.group.keys[i]), pass.name(i), pass.values[i]),
                      "admit");
                if (i == 1) prefix_budget = s.accounted_bytes() - pass.record_bytes();
            }
            for (KvObj* o : pass.values) s.atomic_unadmit(o);
            s.atomic_discard_group(pass.entry);
        }
        balanced(warm, "a deferred or aborted group");
        check(s.configure_maxmemory(true, prefix_budget, MaxmemoryPolicy::NoEviction, 1),
              "room for exactly two");
        {
            Promise promise(s, 8);
            pass.prepare(s);
            uint32_t refused_at = 0;
            check(!pass.admit(s, promise, &refused_at) && refused_at == 2,
                  "refused after exactly two admissions");
            s.atomic_discard_group(pass.entry);
        }
        balanced(warm, "a pass refused midway");
        check(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::NoEviction, 1), "no limit");
        for (KvObj* o : pass.values) kvobj_free(o);
        delete &pass;
    }
    // Present and repeated keys collide in place: five are promised, one slot is consumed.
    Pass& same = *new Pass({key(1), key(2), key(1), key(40), key(40)});
    same.build();
    check(same.run(s) && promised(s) == 0 && s.size() == 31 && room(s) == free - 1,
          "one new key among five takes one slot");
    same.settle(s);
    expect(s, key(1));
    expect(s, key(40));
}

// A grouped delete leaves a sparse table; c1 only ever shrank it on an ordinary erase.
void deletes(bool armed) {
    Owner owner;
    FlatStore s(64);
    owner.arm(s, armed);
    for (uint32_t i = 0; i < 2000; i++) check(put(s, key(i)), "resident");
    drain(s);
    const uint32_t cap = Peek::cap(s);
    Pass& pass = *Pass::named(2000, "k");
    pass.values.assign(2000, nullptr);
    flatstore_debug_fail_table_allocations(kBase ? 0 : 1);  // freeing memory needs none
    {
        Promise promise(s, kBase ? 2000 : 0);
        check(bool(promise) && (kBase || g_flatstore_table_alloc_failures == 1),
              "a delete pass asks for no slot");
        flatstore_debug_fail_table_allocations(0);
        pass.prepare(s);
        pass.install(s);
    }
    pass.settle(s);
    check(s.size() == 0, "all deleted");
    drain(s);
    std::fprintf(stderr, "  table %u -> %u slots for 0 keys\n", cap, Peek::cap(s));
    check(Peek::cap(s) < cap, "the empty table shrinks");
}

#ifndef TOMO_D9_BASE
bool dies(const std::function<void()>& run) {
    const pid_t child = fork();
    if (!child) {
        std::signal(SIGABRT, SIG_DFL);
        run();
        std::_Exit(0);
    }
    int status = 0;
    waitpid(child, &status, 0);
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}
// A promise can only outlive its owner turn by a leak. Hand-off and teardown refuse one.
void custody(bool armed) {
    Owner owner;
    FlatStore s(64);
    owner.arm(s, armed);
    check(put(s, "k"), "resident");
    check(!s.atomic_rehome_owner_refs() && !dies([&] { s.atomic_rehome_owner_refs(); }),
          "hand-off with nothing promised");
    check(dies([&] {
              new Promise(s, 4);
              s.atomic_rehome_owner_refs();
          }),
          "hand-off refuses a leaked promise");
    check(dies([&] {
              new Promise(s, 4);
              s.~FlatStore();
          }),
          "teardown refuses a leaked promise");
    // A shard moves in the middle of a migration. The new owner retires the old table in its
    // own queue and pays the rest of the debt.
    Pass& pass = *Pass::named(400, "moved");
    pass.build();
    check(pass.run(s), "a pass before the move");
    pass.settle(s);
    for (uint32_t i = 0; !s.rehashing(); i++) check(put(s, key(i, "more")), "grow");
    check(left(s) > 900 && promised(s) == 0, "mid-migration, none promised");
    Owner next;
    const auto* record = armed ? Peek::reservation(s) : nullptr;
    const uint64_t before = armed ? s.read_local_state_acquire() : 0;
    if (armed) check(dies([&] {
        Promise promise(s, 1);
        s.rebind_read_local_retire_sink(next.sink());
    }), "sink adoption refuses an outstanding promise");
    s.atomic_rehome_owner_refs();
    if (armed) s.rebind_read_local_retire_sink(next.sink());
    check(!armed || (record && Peek::reservation(s) == record && Peek::published(s) &&
                     !FlatStore::read_local_generation_equal(before, s.read_local_state_acquire())),
          "hand-off keeps the pair and invalidates the old owner's samples");
    for (uint32_t i = 0; s.rehashing(); i++) check(put(s, key(i, "next")), "the new owner inserts");
    check(!armed || (next.retired.size() == 1 && Peek::published(s) && !Peek::reservation(s)),
          "the old table retires once with the new owner");
    for (uint32_t i = 0; i < 400; i++) expect(s, key(i, "moved"));

    for (bool keep_current : {false, true}) {
        Owner q;
        FlatStore cleared(1024);
        q.arm(cleared, armed);
        check(put(cleared, "before") && Peek::start(cleared, 2048), "clear during resize");
        if (keep_current) flatstore_debug_fail_table_allocations(1);
        cleared.clear();
        check(!g_flatstore_table_alloc_failures && !cleared.rehashing() && !cleared.size() &&
              Peek::cap(cleared) == (keep_current ? 2048u : 1024u) && Peek::published(cleared),
              "clear publishes a single empty table, including on allocation failure");
        check(!armed || (q.retired.size() == (keep_current ? 1u : 2u) &&
                         !Peek::reservation(cleared)), "one reserved record per detached table");
    }
}
#endif

// ---- exact budget ----

// M.M09: a pass is refused exactly where insert() refuses the same keys: each distinct new key
// needs its slot bytes, a repeated or present key none, and predecessors stay charged.
void budget(bool armed) {
    struct Shape {
        const char* name;
        std::vector<std::string> keys;
        uint32_t fresh;
    };
    const Shape shapes[] = {
        {"one new key", {"a"}, 1},
        {"three new keys", {"a", "b", "c"}, 3},
        {"one key twice", {"a", "a"}, 1},
        {"a present key", {"present"}, 0},
        {"present, new, repeated", {"present", "a", "a", "b", "present"}, 2},
    };
    bool exact = true;
    for (const Shape& shape : shapes) {
        for (const bool fits : {true, false}) {
            Owner owner;
            FlatStore s(64);
            owner.arm(s, armed);
            check(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::NoEviction, 1), "on");
            check(put(s, "present"), "present");
            Pass& pass = *new Pass(shape.keys);
            pass.build();
            size_t bytes = shape.fresh * FlatStore::kSlotOverheadPerKey;
            warm_base(s, pass.values);
            for (auto* o : pass.values) bytes += kvobj_size(o);
            // The limit has to cover what the pass adds: not its record, and only the difference
            // for a key that is there already.
            size_t displaced = 0;
            for (const auto& name : shape.keys)
                if (const auto* old = s.find_resident(hash(name), Slice(name)); old && !kBase)
                    displaced = kvobj_size(old);
            const size_t before = s.accounted_bytes();
            const size_t prepared = before + pass.record_bytes();
            check(s.configure_maxmemory(true, before + bytes - displaced - !fits,
                                        MaxmemoryPolicy::NoEviction, 1),
                  "edge");
            Promise promise(s, pass.size());
            check(bool(promise), "preflight");
            pass.prepare(s);
            check(s.accounted_bytes() == prepared, "only the rounded group entry added");
            const bool admitted = pass.admit(s, promise);
            if (admitted && !kBase)
                check(s.accounted_bytes() == prepared + bytes, "each value and distinct slot once");
            if (admitted != fits) {
                std::fprintf(stderr, "  %s, %s: %s\n", shape.name, fits ? "exact fit" : "one byte short",
                             admitted ? "admitted" : "refused");
                exact = false;
            }
            if (admitted)
                for (KvObj* o : pass.values) s.atomic_unadmit(o);
            s.atomic_discard_group(pass.entry);
            for (KvObj* o : pass.values) kvobj_free(o);
            delete &pass;
        }
    }
    // The ordinary insertion is the oracle for a single key.
    for (const bool fits : {true, false}) {
        FlatStore s(64);
        check(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::NoEviction, 1), "on");
        KvObj* o = value("a");
        if constexpr (kBase) warm_base(s, {o});
        const size_t need = s.accounted_bytes() + kvobj_size(o) + FlatStore::kSlotOverheadPerKey;
        check(s.configure_maxmemory(true, need - !fits, MaxmemoryPolicy::NoEviction, 1), "edge");
        check(put(s, o) == fits, "insert() draws the same line");
    }
    check(exact, "a pass is admitted exactly at its budget");
#ifndef TOMO_D9_BASE
    {
        // Force a common hash in the admission table. No physical keys are
        // present, and no synthetic hash is used to install an object.
        Owner owner;
        FlatStore s(64);
        owner.arm(s, armed);
        check(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::AllKeysRandom, 1), "on");
        cut(s);
        Pass pass({"a", "b", "a"});
        pass.build();
        const auto baseline = s.accounted_bytes();
        size_t required = 2 * FlatStore::kSlotOverheadPerKey;
        for (auto* o : pass.values) required += kvobj_size(o);
        for (bool fits : {false, true}) {
            s.script_exchange_memory_limit(baseline + required - !fits);
            {
                Promise promise(s, pass.size());
                check(bool(promise), "capture capacity");
                for (uint32_t i = 0; i < pass.size(); ++i) {
                    const bool ok = promise.admit(0, pass.name(i), pass.values[i]);
                    check(ok == (fits || i < 2), "two distinct slots and three values at the cut");
                }
                if (fits) check(s.accounted_bytes() == baseline + required, "exact capture fit");
                for (uint32_t i = 0; i < pass.size() - !fits; ++i) s.atomic_unadmit(pass.values[i]);
            }
            check(s.accounted_bytes() == baseline && !promised(s), "all temporary charges returned");
        }
        for (auto* o : pass.values) kvobj_free(o);
        s.snapshot_cancel();
    }
    {
        // Only A is resident. Replacing A relies on that slot. If B
        // evicts A during admission, the group will reinstall A without
        // paying for its slot and exceed the cap by one byte.
        Owner owner;
        FlatStore s(64);
        owner.arm(s, armed);
        check(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::AllKeysRandom, 64), "on");
        check(put(s, "A"), "resident A");
        const auto old = kvobj_size(s.find_resident(hash("A"), Slice("A")));
        Pass pass({"A", "B"});
        pass.values = {value("A"), sized("B", 256)};
        const auto before = s.accounted_bytes();
        const auto limit = before + kvobj_size(pass.values[0]) + kvobj_size(pass.values[1]) +
                           FlatStore::kSlotOverheadPerKey - old - 1;
        s.script_exchange_memory_limit(limit);
        {
            Promise promise(s, pass.size());
            check(bool(promise), "replacement preflight");
            pass.prepare(s);
            bool over = true;
            check(promise.admit(hash("A"), pass.name(0), pass.values[0], &over) && !over,
                  "replacement prefix");
            check(!promise.admit(hash("B"), pass.name(1), pass.values[1], &over) && over,
                  "B cannot evict promised A");
            s.atomic_unadmit(pass.values[0]);
        }
        expect(s, "A");
        check(!promised(s) && s.size() == 1, "resident slot still funded");
        // Positive control. Once the pass ends, the same sampler must
        // evict A to make room for B under the same cap. Keep the record
        // active, since discarding it would make its storage shed-able.
        check(s.accounted_bytes() == before + pass.record_bytes(), "matched record charge");
        {
            Promise promise(s, 1);
            check(bool(promise) && promise.admit(hash("B"), pass.name(1), pass.values[1]) &&
                      s.size() == 0, "A eligible after release");
            s.atomic_unadmit(pass.values[1]);
        }
        s.atomic_discard_group(pass.entry);
        for (auto* o : pass.values) kvobj_free(o);
    }
#endif
    // Installed at the edge, the total is exactly the limit: nothing charged twice or lost.
    Owner owner;
    FlatStore s(64);
    owner.arm(s, armed);
    check(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::NoEviction, 1), "on");
    Pass& pass = *Pass::named(20, "new");
    pass.build();
    warm_base(s, pass.values);
    size_t limit_bytes = s.accounted_bytes();
    for (KvObj* o : pass.values) limit_bytes += kvobj_size(o) + FlatStore::kSlotOverheadPerKey;
    const size_t total = limit_bytes + pass.record_bytes();
    check(s.configure_maxmemory(true, total, MaxmemoryPolicy::NoEviction, 1), "edge");
    check(pass.run(s), "twenty keys fill the budget");
    check(s.accounted_bytes() == total && !promised(s), "live record replaces admission");
    pass.settle(s);
    check(charged(s) == limit_bytes && s.size() == 20, "charged exactly once");
    if (!kBase) check(s.accounted_bytes() == total, "entry charge transfers to cache once");
}

#ifndef TOMO_D9_BASE
// One resident and no secondary exclusions. The same sample must be
// productive once the particular protection being tested is released.
void victims(bool armed) {
    enum class Hold { Current, Record, Intent, Shield };
    for (Hold hold : {Hold::Current, Hold::Record, Hold::Intent, Hold::Shield}) {
        Owner owner;
        FlatStore s(64);
        owner.arm(s, armed);
        uint64_t evicted = 0;
        s.bind_evicted_counter(&evicted);
        check(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::AllKeysRandom, 64), "on");
        const uint64_t h = hash("A");
        Pass* record = nullptr;
        VictimShield shield;
        if (hold == Hold::Record) {
            record = new Pass({"A"});
            record->build();
            check(record->run(s) && s.atomic_pending_entries() == 1, "linked group");
        } else {
            check(put(s, "A"), "resident");
            if (hold == Hold::Intent) check(s.atomic_script_pin(h, Slice("A")), "script intent");
            if (hold == Hold::Shield) {
                shield.hashes = reinterpret_cast<const char*>(&h);
                shield.stride = sizeof(h);
                shield.count = 1;
                s.shield_victims(shield);
            }
        }
        s.script_exchange_memory_limit(charged(s) - 1);
        check(!s.budget_admit(hold == Hold::Current ? Slice("A") : Slice("B")) && !evicted,
              "sole protected resident cannot pay for an admission");
        expect(s, "A");
        if (record) record->settle(s);
        if (hold == Hold::Intent) s.atomic_script_unpin(h, Slice("A"));
        shield.drop();
        check(s.budget_admit(Slice("B")) && evicted == 1 && !s.size(),
              "same resident eligible after release");
    }
}
#endif

// ---- growth while a snapshot owns the old table ----

// E.D01: 1,000 keys at the cut leave 4,096 slots; the base refuses the 3,096th new key.
void capture_with(bool armed, uint32_t batch) {
    constexpr uint32_t seeds = 1000, fresh = 6000;
    Owner owner;
    FlatStore s;
    owner.arm(s, armed);
    for (uint32_t i = 0; i < seeds; i++) check(put(s, key(i, "seed")), "seed");
    cut(s);
    const uint64_t* frozen = Peek::words(s, 1);
    const uint32_t cap = Peek::cap(s), old_cap = Peek::cap(s, 1);
    const std::vector<uint64_t> image(frozen, frozen + old_cap);
    check(cap == 4096 && Peek::live(s, 1) == seeds, "the finding's geometry");
    std::vector<Pass*> passes;
    for (uint32_t i = 0; i < fresh; i += std::max(batch, 1u)) {
        bool taken;
        if (batch) {
            std::vector<std::string> keys;
            for (uint32_t j = i; j < std::min(i + batch, fresh); j++) keys.push_back(key(j, "new"));
            passes.push_back(new Pass(std::move(keys)));
            passes.back()->build();
            taken = passes.back()->run(s);
        } else {
            taken = put(s, key(i, "new"));
        }
        if (taken) continue;
        std::fprintf(stderr, "  refused after %u new keys, %u slots\n", i, Peek::cap(s));
        check(false, "a new key is refused during a save");
    }
    check(Peek::cap(s) > cap && Peek::words(s, 1) == frozen &&
              std::equal(image.begin(), image.end(), frozen),
          "only the post-cut table grew");
    check(!armed || !owner.retired.empty(), "the replaced table waits for grace");
    std::fprintf(stderr, "  %u -> %u post-cut slots for %u new keys\n", cap, Peek::cap(s), fresh);
    check_image(finish_capture(s), seeds);
    check(room(s) >= 0 && (left(s) + 15) / 16 <= static_cast<uint64_t>(room(s)),
          "the merge starts with its share free");
    if (!passes.empty()) settle_ordered(s, passes);
    drain(s);
    check(s.size() == seeds + fresh && promised(s) == 0, "current set");
    for (uint32_t i = 0; i < seeds; i++) expect(s, key(i, "seed"));
    for (uint32_t i = 0; i < fresh; i++) expect(s, key(i, "new"));
}
void capture(bool armed) { capture_with(armed, 0); }
void capture_groups(bool armed) { capture_with(armed, 500); }

// K.D1: the base accepts keys until the merge has no free slot, so after the save the
// migration cannot finish and every new key is refused for good.
void merge(bool armed) {
    constexpr uint32_t seeds = 1000, during = 3095, after = 5000;
    Owner owner;
    FlatStore s;
    owner.arm(s, armed);
    for (uint32_t i = 0; i < seeds; i++) check(put(s, key(i, "seed")), "seed");
    cut(s);
    for (uint32_t i = 0; i < during; i++) check(put(s, key(i, "new")), "the base accepts this many");
    check_image(finish_capture(s), seeds);
    uint64_t most = 0;
    for (uint32_t i = 0; i < after; i++) {
        const uint64_t before = left(s);
        const bool merging = s.rehashing();
        const uint32_t old_cap = Peek::cap(s, 1);
        if (!put(s, key(i, "after"))) {
            std::fprintf(stderr, "  refused after %u keys: %u of %u old slots left, %u occupied of %u\n",
                         i, static_cast<uint32_t>(left(s)), Peek::cap(s, 1),
                         Peek::live(s) + Peek::dead(s), Peek::cap(s));
            check(false, "a new key is refused after a save");
        }
        if (merging) most = std::max(most, before - (Peek::cap(s, 1) == old_cap ? left(s) : 0));
        if (!kBase) check(room(s) >= 0, "no slot is taken from one still owed");
    }
    std::fprintf(stderr, "  one key examined at most %lu old slots\n", most);
    check(most <= 16, "bounded work per key");
    drain(s);
    for (uint32_t i = 0; i < seeds; i++) expect(s, key(i, "seed"));
    for (uint32_t i = 0; i < during; i++) expect(s, key(i, "new"));
    for (uint32_t i = 0; i < after; i++) expect(s, key(i, "after"));
}

// The same refusal between prepare and mark, and in a capture that only churns.
void prepared(bool armed) {
    Owner owner;
    FlatStore s(64);
    owner.arm(s, armed);
    check(put(s, key(0, "seed")), "seed");
    check(s.snapshot_prepare(1, 100) == Snapshot::Ready, "prepared");
#ifndef TOMO_D9_BASE
    const auto* reservation = armed ? Peek::reservation(s) : nullptr;
    // Stop between a successful current rebuild and the private destination
    // allocation. Its 128 slots must still have an EMPTY word after the merge.
    {
        FlatStore small(64);
        owner.arm(small, armed);
        check(put(small, "seed") && small.snapshot_prepare(1, 100) == Snapshot::Ready,
              "prepared allocation failure fixture");
        check(Peek::rebuild(small, 256) && Peek::published(small), "single root replaced before mark");
        flatstore_debug_fail_table_allocations(2);
        check(!small.atomic_prepare_capacity(127) && small.atomic_prepare_capacity(126) &&
              !g_flatstore_table_alloc_failures, "only room in both tables can be promised");
    }
#endif
    for (uint32_t i = 1; i < 700; i++) {
        if (put(s, key(i, "seed"))) continue;
        std::fprintf(stderr, "  refused after %u keys in %u slots\n", i, Peek::cap(s));
        check(false, "a new key is refused while a cut is prepared");
    }
#ifndef TOMO_D9_BASE
    check(Peek::published(s) && (!armed || (reservation && Peek::reservation(s) == reservation)),
          "prepared rebuilds preserve the cut reservation");
#endif
    check(!s.rehashing() && s.snapshot_mark(0, 100), "the cut is not delayed");
    for (uint32_t i = 0; i < 700; i++) check(put(s, key(i, "new")), "post-cut key");
    check_image(finish_capture(s), 700);
    drain(s);
    for (uint32_t i = 0; i < 700; i++) expect(s, key(i, "seed")), expect(s, key(i, "new"));
}
void churn(bool armed) {
    constexpr uint32_t seeds = 1000;
    Owner owner;
    FlatStore s;
    owner.arm(s, armed);
    for (uint32_t i = 0; i < seeds; i++) check(put(s, key(i, "seed")), "seed");
    cut(s);
    uint64_t rebuilds = 0;
    s.bind_rehash_counter(&rebuilds);
    for (uint32_t i = 0; i < 40000; i++) {
        const auto k = key(i, "brief");
        if (!put(s, k)) {
            std::fprintf(stderr, "  refused after %u short-lived keys: %u live, %u dead of %u\n", i,
                         Peek::live(s), Peek::dead(s), Peek::cap(s));
            check(false, "deleted keys use up the post-cut table");
        }
        check(s.erase(hash(k), Slice(k)), "delete it again");
    }
    std::fprintf(stderr, "  %lu rebuilds in place, %u slots\n", rebuilds, Peek::cap(s));
    check(rebuilds < 40, "rebuilds are amortized");
    check_image(finish_capture(s), seeds);
    drain(s);
    for (uint32_t i = 0; i < seeds; i++) expect(s, key(i, "seed"));
}

// Without memory for a larger table: a new key is refused as before, a present one replaced.
void refusal(bool armed) {
    constexpr uint32_t forever = 1u << 30;
    for (const bool capturing : {false, true}) {
        Owner owner;
        FlatStore s(64);
        owner.arm(s, armed);
        uint32_t n = 0;
        for (; n < 30; n++) check(put(s, key(n)), "seed");
        if (capturing) cut(s);
        flatstore_debug_fail_table_allocations(forever);
        while (n < 1000 && put(s, key(n))) n++;
        const uint32_t cap = Peek::cap(s);
        const uint64_t used = uint64_t(Peek::live(s)) + Peek::dead(s) + Peek::live(s, 1);
        std::fprintf(stderr, "  %s: %u keys in %u slots, then refused\n",
                     capturing ? "capturing" : "at rest", n, cap);
        check(n < 1000 && !put(s, key(n)), "new keys refused");
        check(capturing ? used == cap - 1 : used == static_cast<uint64_t>(limit(cap)),
              "every free word was used first");
        for (uint32_t i = 0; i < n; i++) {
            if (capturing && i < 30) continue;  // needs the snapshot's write gate first
            check(put(s, key(i)), "a key that holds a slot is replaced without memory");
        }
        flatstore_debug_fail_table_allocations(0);
        if (capturing) check(finish_capture(s).size() == 30, "image");
        check(put(s, key(n)), "memory is back");
        for (uint32_t i = 0; i <= n; i++) expect(s, key(i));
        drain(s);
    }
}

#ifndef TOMO_D9_BASE
// ---- migration debt ----

// Insert distinct keys until the migration ends. Every key pays its debt first, and the old
// table is empty before the room is.
void insert_through(FlatStore& s, uint32_t& next) {
    while (s.rehashing()) {
        const uint64_t before = left(s), debt = Peek::debt(s, 1);
        const int64_t free = room(s);
        check(free > 0 && debt == std::min<uint64_t>(before, (before + free - 1) / free),
              "debt is ceil(left / room)");
        check(debt <= 16, "one key owes at most two steps");
        check(put(s, key(next++, "fill")), "insert during migration");
        const uint64_t now = s.rehashing() ? left(s) : 0;
        check(before - now >= debt && before - now <= 16, "it is paid, and bounded");
        check(room(s) >= 0, "the room holds every owed key");
    }
}
void debt(bool armed) {
    // The worked example: 1,024 slots admit 716 keys, so 358 old ones ask three slots of each
    // new key and 511 ask five.
    for (const auto& [old, quota] : {std::pair{358u, 3u}, {511u, 5u}}) {
        Owner owner;
        FlatStore s(1024);
        owner.arm(s, armed);
        uint32_t next = 0;
        while (next < old) check(put(s, key(next++, "fill")), "seed");
        check(Peek::start(s, 1024) && Peek::debt(s, 1) == quota, "worked example");
        check(Peek::debt(s, 100) == std::min(1024u, 100 * quota), "a vector owes the combined quota");
        insert_through(s, next);
        for (uint32_t i = 0; i < next; i++) expect(s, key(i, "fill"));
    }
    // Every start an insertion or a delete can make, at every size from the smallest table up.
    for (uint32_t cap = 64; cap <= 16384; cap *= 2) {
        Owner owner;
        FlatStore s(cap);
        owner.arm(s, armed);
        uint32_t next = 0;
        while (!s.rehashing()) check(put(s, key(next++, "fill")), "grow by an insertion");
        check(Peek::cap(s) == 2 * cap && Peek::cursor(s) >= 1, "the triggering key pays too");
        insert_through(s, next);
        for (uint32_t gone = 0; !s.rehashing(); gone++)
            check(s.erase(hash(key(gone, "fill")), Slice(key(gone, "fill"))), "delete to a shrink");
        check(Peek::cap(s) == cap, "shrink");
        insert_through(s, next);
    }
    // A same-size rebuild for tombstones, started by a single grouped key at its worst.
    for (uint32_t cap = 64; cap <= 16384; cap *= 4) {
        for (uint32_t dead = 1; dead < limit(cap); dead = dead * 2 + 1) {
            Owner owner;
            FlatStore s(cap);
            owner.arm(s, armed);
            uint32_t next = 0;
            while (next < limit(cap)) Peek::raw(s, value(key(next++, "fill")));
            for (uint32_t i = 0; i < dead; i++)
                check(s.erase_resident(hash(key(i, "fill")), Slice(key(i, "fill"))), "tombstone");
            if (s.rehashing()) continue;  // sparse enough to shrink instead
            {
                Promise promise(s, 1);
                check(bool(promise) && s.rehashing(), "the pass rebuilds");
                if (s.rehashing()) check(left(s) <= 16 * uint64_t(room(s) + 1), "affordable start");
            }
            insert_through(s, next);
            for (uint32_t i = dead; i < next; i++) expect(s, key(i, "fill"));
        }
    }
    // A refused move keeps its source, and the walk stops instead of skipping it.
    FlatStore s(64);
    Owner owner;
    owner.arm(s, armed);
    for (uint32_t i = 0; i < 40; i++) check(put(s, key(i)), "seed");
    check(Peek::start(s, 64), "migration");
    for (uint32_t i = 0; i < 64; i++) Peek::raw(s, value(key(i, "squatter")));
    Peek::evacuate(s, 64);
    check(s.rehashing() && Peek::live(s, 1) == 40 && s.size() == 104, "nothing is lost or skipped");
    for (uint32_t i = 0; i < 40; i++) expect(s, key(i));
}

// SCAN returns every key that stays present, although the post-cut table grows in place.
void scan(bool armed) {
    Owner owner;
    FlatStore s;
    owner.arm(s, armed);
    for (uint32_t i = 0; i < 1000; i++) check(put(s, key(i, "seed")), "seed");
    cut(s);
    for (uint32_t i = 0; i < 500; i++) check(put(s, key(i, "post")), "post-cut key");
    const uint32_t cap = Peek::cap(s);
    std::map<std::string, uint32_t> seen;
    uint64_t cursor = 0;
    uint32_t fresh = 0;
    do {
        cursor = s.scan(cursor, 10, [&](KvObj* o) {
            seen[std::string(o->key().p, o->key().n)]++;
        });
        for (uint32_t i = 0; i < 40 && fresh < 9000; i++) check(put(s, key(fresh++, "new")), "new");
    } while (cursor);
    check(Peek::cap(s) >= 4 * cap, "the table grew twice under the cursor");
    for (uint32_t i = 0; i < 1000; i++) check(seen.count(key(i, "seed")), "frozen key returned");
    for (uint32_t i = 0; i < 500; i++) check(seen.count(key(i, "post")), "post-cut key returned");
    std::fprintf(stderr, "  %u -> %u slots during one SCAN\n", cap, Peek::cap(s));
}

// A foreign reader probes through the growth. It may decline; it may not miss or misread.
void readers(bool armed) {
    if (!armed) return;
    Owner owner;
    FlatStore s;
    owner.arm(s, true);
    for (uint32_t i = 0; i < 1000; i++) check(put(s, key(i, "seed")), "seed");
    cut(s);
    for (uint32_t i = 0; i < 200; i++) check(put(s, key(i, "post")), "post-cut key");
    const uint32_t cap = Peek::cap(s);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> hits{0}, declined{0};
    std::latch ready(1);
    std::thread reader([&] {
        std::vector<std::string> names;
        for (uint32_t i = 0; i < 1000; i++) names.push_back(key(i, "seed"));
        for (uint32_t i = 0; i < 200; i++) names.push_back(key(i, "post"));
        std::vector<std::string> values;
        for (const auto& k : names) values.push_back(text(k));
        const auto first = s.read_local_probe(hash(names.front()), Slice(names.front()));
        check(first.result == FlatStore::ReadLocalProbeResult::Hit, "reader armed before growth");
        ready.count_down();
        do {
            for (size_t i = 0; i < names.size(); i++) {
                const auto probe = s.read_local_probe(hash(names[i]), Slice(names[i]));
                if (probe.result != FlatStore::ReadLocalProbeResult::Hit) {
                    check(probe.result != FlatStore::ReadLocalProbeResult::Missing,
                          "a present key is never reported missing");
                    declined.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                check(probe.object->str_value() == Slice(values[i]), "the value is its own");
                hits.fetch_add(1, std::memory_order_relaxed);
            }
        } while (!stop.load(std::memory_order_relaxed));
    });
    ready.wait();
    for (uint32_t i = 0; i < 20000; i++) check(put(s, key(i, "new")), "new");
    stop = true;
    reader.join();
    check(Peek::cap(s) >= 8 * cap && hits, "read through three growths");
    std::fprintf(stderr, "  %lu hits, %lu declined over %u tables\n", hits.load(), declined.load(),
                 owner.retired.size());
    check_image(finish_capture(s), 1000);
    drain(s);
    check(Peek::published(s) && s.size() == 21200, "image and current set survive the merge");
}
#endif

// An insertion moves ceil(remaining source slots / available insertions).
// Account for the shared wheel and copied names separately from both tables.
void index(bool) {
    constexpr uint32_t floor = 16;
    for (uint32_t cap = floor; cap <= 65536; cap *= 2) {
        for (const bool dense : {false, true}) {
            ExpireIndex index;
            uint64_t next = 0;
            const Slice key("calendar");
            const auto insert = [&] { check(index.insert(++next, key, 1000, 0), "fill"); };
            insert();
            const CalendarBytes capacity(index, floor);
            while (index.size() < static_cast<uint64_t>(limit(cap))) insert();
            check(!index.migrating() && capacity() == cap, "full, at rest");
            const uint64_t keep = dense ? limit(cap) : cap / 2 - 1;
            for (auto h = next; index.size() > keep; --h) check(index.erase(h, key), "erase");
            const uint32_t target = dense ? cap * 2 : cap;
            uint64_t remaining = cap;
            while (remaining) {
                const auto free = limit(target) - index.size();
                check(free > 0, "available insertion");
                remaining -= 1 + (remaining - 1) / free;
                insert();
                check(index.migrating() == bool(remaining) &&
                          capacity() == target + (remaining ? cap : 0), "migration frontier");
            }
            check(index.size() * 100 < target * 70, "room left at the end");
        }
    }
}

struct Case {
    const char* name;
    void (*run)(bool armed);
};
const Case kCases[] = {
    {"sparse", sparse},
    {"underway", underway},
    {"overlap", overlap},
    {"others", others},
    {"deletes", deletes},
    {"budget", budget},
    {"capture", capture},
    {"capture-groups", capture_groups},
    {"merge", merge},
    {"prepared", prepared},
    {"churn", churn},
    {"refusal", refusal},
    {"index", index},
    {"exits", exits},
#ifndef TOMO_D9_BASE
    {"victims", victims},
    {"custody", custody},
    {"debt", debt},
    {"scan", scan},
    {"readers", readers},
#endif
};

// Name the store function that aborted. addr2line sees through its inlined callers.
void on_abort(int) {
    void* frames[32];
    const int n = backtrace(frames, 32);
    char line[1024] = "addr2line -Cfpi -e /proc/PARENT/exe";
    std::snprintf(line, sizeof(line), "addr2line -Cfpi -e /proc/%d/exe", getpid());
    for (int i = 1; i < n; i++) {
        const size_t at = std::strlen(line);
        std::snprintf(line + at, sizeof(line) - at, " %p",
                      static_cast<void*>(static_cast<char*>(frames[i]) - 1));
    }
    std::strncat(line, " 2>/dev/null | grep -m1 -o 'atomic_exchange_physical[a-z_]*.*:[0-9]*' >&2",
                 sizeof(line) - std::strlen(line) - 1);
    std::fputs("  std::abort in ", stderr);
    std::fflush(stderr);
    if (std::system(line)) std::fputs("(no store frame)\n", stderr);
    std::signal(SIGABRT, SIG_DFL);
    raise(SIGABRT);
}
}  // namespace

int main(int argc, char** argv) {
    const std::string_view only = argc > 1 ? argv[1] : "";
    int failed = 0, ran = 0;
    void* warm[1];
    backtrace(warm, 1);  // loads the unwinder outside the signal handler
    for (const Case& c : kCases) {
        if (!only.empty() && only != c.name) continue;
        for (const bool armed : {false, true}) {
            std::fflush(nullptr);
            const pid_t child = fork();
            if (!child) {
                std::signal(SIGABRT, on_abort);
                alarm(300);
                c.run(armed);
                std::fflush(nullptr);
                std::_Exit(0);
            }
            int status = 0;
            waitpid(child, &status, 0);
            const bool ok = WIFEXITED(status) && !WEXITSTATUS(status);
            ran++;
            failed += !ok;
            std::fprintf(stderr, "%s %s read-local=%d%s%s\n", ok ? "PASS" : "FAIL", c.name, armed,
                         WIFSIGNALED(status) ? " " : "",
                         WIFSIGNALED(status) ? strsignal(WTERMSIG(status)) : "");
        }
    }
    std::fprintf(stderr, "%d of %d passed\n", ran - failed, ran);
    return failed || !ran;
}
