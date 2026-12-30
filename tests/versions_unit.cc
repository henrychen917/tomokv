// docs/design/versions.md on a real FlatStore, without workers or sockets:
// 1. when a plain write may change the newest version of a key where it is,
// 2. that a record behind an undecided group leaves when it is the oldest record of its keys,
// 3. that cleanup which only frees also runs while a save captures the shard.
// Every version that a walk looks at is counted.
static unsigned long visits = 0, key_reads = 0;
#define TOMO_EXECLIN_VISIT(walk) (++visits)
#define TOMO_STORE_REGRESSION_TEST
#include "src/store/flatstore.h"
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <random>
#include <string>
#include <vector>
#include <algorithm>
#include <array>
#include <tuple>
#include <utility>

// The fixture installs plain and EXEC records over integer strings: no group state, no
// notification sink, no log. Fail closed if it reaches an unrelated subsystem.
namespace tomo {
// The state of a command that writes several keys, as far as the store asks for it.
struct ScatterState { std::deque<std::string> keys; };
uint64_t xshard_atomic_key_hash(const ScatterState* state, uint32_t i) {
    return FlatStore::hash_key(xshard_atomic_key_slice(state, i));
}
Slice xshard_atomic_key_slice(const ScatterState* state, uint32_t i) {
    ++key_reads;
    const std::string& key = state->keys[i];
    return Slice(key.data(), static_cast<uint32_t>(key.size()), kSingleDatabase ? 0 : 3);
}
void atomic_shutdown_unit_intent(AtomicScriptIntent&) { std::abort(); }
void atomic_free_unit_intent(UnitRef*) { std::abort(); }
HashVal::~HashVal() { std::abort(); }
ZsetVal::~ZsetVal() { std::abort(); }
StreamVal::~StreamVal() { std::abort(); }
ReclaimResult HashVal::reclaim_one() { std::abort(); }
ReclaimResult ZsetVal::reclaim_one() { std::abort(); }
ReclaimResult StreamVal::reclaim_one() { std::abort(); }
uint64_t stream_groups_allocation_bytes(const void*) { std::abort(); }
bool AofProducer::record_delete(Slice, uint64_t) { std::abort(); }
void notify_flat_store_emit(const FlatStore*, uint32_t, NotifyEventId, Slice) { std::abort(); }
struct FlatStoreRegressionTest {
    static uint64_t audit(const FlatStore& store) { return store.atomic_index_audit_impl(); }
};
}

using namespace tomo;
static unsigned checks = 0;
static void need(bool ok, const char* why) {
    ++checks;
    if (!ok) {
        std::fprintf(stderr, "FAIL versions: %s\n", why);
        std::exit(1);
    }
}
struct Decision {
    std::atomic<uint64_t> epoch{0};
    std::atomic<uint32_t> refs{1};
    std::atomic<bool> aborted{false};
};
static Slice name(const std::string& key) {
    return Slice(key.data(), static_cast<uint32_t>(key.size()), kSingleDatabase ? 0 : 3);
}
// What an EXEC installs: undecided until its ticket is stored.
static void exec_write(FlatStore& store, Decision& d, const std::string& key, uint64_t conn, int value) {
    void* entry = nullptr;
    const Slice k = name(key);
    const auto hash = FlatStore::hash_key(k);
    need(store.atomic_prepare_transaction(k, hash, conn, &d.epoch, &d.refs, &d.aborted, nullptr, entry),
         "prepare an EXEC record");
    KvObj* object = kvobj_new_int(k, value);
    need(store.atomic_admit(k, object), "admit an EXEC value");
    store.atomic_install_transaction(hash, k, entry, object);
    store.atomic_finish_plain();
}
// What a plain write that needs a version installs: decided at once.
static void plain_version(FlatStore& store, const std::string& key, uint64_t conn, uint64_t ticket, int value,
                          int64_t expires = -1) {
    void* entry = nullptr;
    const Slice k = name(key);
    const auto hash = FlatStore::hash_key(k);
    need(store.atomic_prepare_plain(k, hash, conn, entry), "prepare a plain record");
    KvObj* object = kvobj_new_int(k, value, expires);
    need(store.atomic_admit(k, object), "admit a plain value");
    store.atomic_install_plain(hash, k, entry, object, ticket);
    store.atomic_finish_plain();
}
static long long at(FlatStore& store, const std::string& key, uint64_t cut) {
    const Slice k = name(key);
    KvObj* v = store.atomic_resolve(FlatStore::hash_key(k), k, cut);
    return v ? v->int_value() : -1;
}
static bool in_place(FlatStore& store, const std::string& key, uint64_t conn, uint64_t* ticket = nullptr) {
    const Slice k = name(key);
    uint64_t t = 0;
    store.atomic_set_read_context(UINT64_MAX, conn);
    const bool yes = store.atomic_writes_in_place(FlatStore::hash_key(k), k, t);
    store.atomic_finish_plain();
    if (ticket) *ticket = t;
    return yes;
}

// 1. The newest version is changed in place only when nobody can tell.
static void writes_in_place() {
    FlatStore store(64);
    store.set_cached_now_ms(100);
    Decision exec, early, refused;
    need(!in_place(store, "k", 21), "a key without records is not asked about");
    exec_write(store, exec, "k", 11, 7);
    exec.epoch.store(7, std::memory_order_release);
    need(!in_place(store, "k", 21), "the first plain write after an EXEC makes a version");
    plain_version(store, "k", 21, 9, 9);
    uint64_t ticket = 0;
    need(in_place(store, "k", 21, &ticket) && ticket == 9, "the next one changes that version");
    need(in_place(store, "k", 22), "also from another connection");
    need(at(store, "k", 8) == 7 && at(store, "k", 9) == 9, "a read point below it reads the parked value");
    // Who wrote the version reads it at any cut, also when somebody else had made it: the read
    // can have been stamped before the ticket was drawn.
    const auto as = [&](uint64_t conn, uint64_t cut) {
        store.atomic_set_read_context(cut, conn);
        const long long value = at(store, "k", cut);
        store.atomic_finish_plain();
        return value;
    };
    need(as(21, 8) == 9 && as(22, 8) == 9, "both writers read the version below its ticket");
    need(as(23, 8) == 7 && as(20, 8) == 7, "nobody else does");
    const size_t one = store.calendar_stats().metadata_bytes;
    for (uint64_t conn = 60; conn > 40; --conn) need(in_place(store, "k", conn), "twenty more writers");
    need(as(41, 8) == 9 && as(50, 8) == 9 && as(60, 8) == 9 && as(40, 8) == 7 && as(61, 8) == 7,
         "each of them reads it, their neighbours do not");
    need(in_place(store, "k", 50) && store.calendar_stats().metadata_bytes - one <= 32 * sizeof(uint64_t),
         "one word for each writer, however often it writes");
#if !TOMO_STRICT_BUILD
    const uint64_t hk = FlatStore::hash_key(name("k"));
    need(store.atomic_keep_reads(false, [&](auto&& count) { count(hk); }), "an EXEC keeps its read");
    need(!in_place(store, "k", 21), "a kept read gets a version per write");
    store.atomic_release_reads(false, [&](auto&& count) { count(hk); });
    need(in_place(store, "k", 21), "until it is released");

    // Whoever reserves a key shows its read point. The newest version, 9, is out of reach for one that
    // is older, and for one that is not drawn yet, because it will lie behind the write.
    const size_t before = store.calendar_stats().metadata_bytes;
    std::atomic<uint64_t> point{FlatStore::kNoPoint}, other{FlatStore::kNoPoint};
    const auto keep = [&](std::atomic<uint64_t>& at) {
        return store.atomic_keep_reads(false, [&](auto&& count) { count(hk); }, &at);
    };
    need(keep(point) && in_place(store, "k", 21), "a point that is not drawn is no reason for a version");
    point.store(0);
    need(!in_place(store, "k", 21), "one that is just being drawn is");
    point.store(9);
    need(!in_place(store, "k", 21), "one that can see the version is");
    point.store(8);
    need(in_place(store, "k", 21), "one below it is not");
    need(store.atomic_script_pin(hk, name("k"), &other) && in_place(store, "k", 21), "a script behind an EXEC");
    other.store(12);
    need(!in_place(store, "k", 21), "one of two that can see it is enough");
    plain_version(store, "k", 21, 13, 13);
    need(in_place(store, "k", 21, &ticket) && ticket == 13, "a version later than both is changed again");
    need(at(store, "k", 12) == 9, "and the script reads the one before it");
    store.atomic_release_reads(false, [&](auto&& count) { count(hk); }, &point);
    store.atomic_script_unpin(hk, name("k"), &other);
    need(store.calendar_stats().metadata_bytes >= before && in_place(store, "k", 21), "nobody holds it any more");
#endif
    need(store.atomic_script_pin(FlatStore::hash_key(name("k")), name("k")), "a script reserves the key");
    need(!in_place(store, "k", 21), "a reserved key gets a version per write");
    store.atomic_script_unpin(FlatStore::hash_key(name("k")), name("k"));
    need(in_place(store, "k", 21), "until the reservation is gone");

    // A group that is ahead in the list and decided later wins: the table value is then not
    // what the newest state reads, and a write to it would be lost.
    exec_write(store, early, "late", 12, 1);
    plain_version(store, "late", 21, 20, 2);
    need(in_place(store, "late", 21, &ticket) && ticket == 20, "ahead and undecided: the plain version is the newest");
    store.atomic_set_read_context(ticket, 21);
    KvObj* mine = store.atomic_resolve(FlatStore::hash_key(name("late")), name("late"), ticket);
    early.epoch.store(30, std::memory_order_release);
    need(store.atomic_resolve(FlatStore::hash_key(name("late")), name("late"), ticket) == mine,
         "at the version's ticket the writer keeps its object when the group is decided meanwhile");
    store.atomic_finish_plain();
    need(at(store, "late", UINT64_MAX) == 1 && !in_place(store, "late", 21),
         "decided above it: the next write makes a version");

    exec_write(store, refused, "undone", 13, 5);
    refused.aborted.store(true, std::memory_order_release);
    need(!in_place(store, "undone", 21), "a refused value is in the table: a version, not that value");

    plain_version(store, "cleared", 0, 40, 4);
    need(!in_place(store, "cleared", 21), "a record of no connection (FLUSH) is not written through");

    exec_write(store, exec, "lapse", 11, 1);
    plain_version(store, "lapse", 21, 41, 2, 50);
    need(!in_place(store, "lapse", 21), "a lapsed value goes with a version, which reports its end");

    need(store.atomic_sweep(UINT64_MAX, UINT64_MAX, 64), "everything is decided: cleanup");
    need(store.atomic_pending_entries() == 0, "the list drains");
    store.atomic_shutdown_release_records();
}

// The writers of a version are accounted and go with its record, by cleanup and at shutdown.
static void writers_go_with_the_record() {
    for (bool sweep : {true, false}) {
        FlatStore store(64);
        store.set_cached_now_ms(100);
        plain_version(store, "w", 21, 5, 1);
        const size_t record = store.calendar_stats().metadata_bytes;
        for (uint64_t conn = 100; conn < 400; ++conn) need(in_place(store, "w", conn), "three hundred writers");
        need(store.calendar_stats().metadata_bytes >= record + 300 * sizeof(uint64_t), "their words are counted");
        if (sweep) {
            need(store.atomic_sweep(10, 9, 8) && store.atomic_pending_entries() == 0, "the record leaves");
            need(store.calendar_stats().metadata_bytes == 0, "and takes the words of its writers along");
        }
        store.atomic_shutdown_release_records();
    }
}

// 2. Behind an undecided group a record leaves when it is the oldest record of each of its keys.
static void cleanup_per_key() {
    FlatStore store(256);
    store.set_cached_now_ms(100);
    uint64_t freed = 0;  // the shard's count of freed records: the walk's cursor is checked against it
    store.bind_atomic_state(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &freed,
                            nullptr, nullptr);
    Decision undecided, exec;
    exec_write(store, undecided, "a", 11, 1);              // head of the list, stays undecided
    plain_version(store, "b", 21, 5, 50);                  // leaves: oldest of b, below the floor
    plain_version(store, "c", 21, 6, 60);                  // leaves
    plain_version(store, "a", 22, 7, 70);                  // stays: the undecided record is older
    exec_write(store, exec, "d", 12, 80);                  // leaves: an EXEC's record is like any other
    exec.epoch.store(8, std::memory_order_release);
    plain_version(store, "f", 21, 6, 61);                  // stays: a lower ticket of f follows
    plain_version(store, "f", 23, 4, 41);
    for (int i = 0; i < 8; ++i)                            // stay: not below the floor
        plain_version(store, "new" + std::to_string(i), 21, 20 + i, i);
    plain_version(store, "g", 21, 9, 90);                  // leaves, behind all of them
    plain_version(store, "g", 21, 9, 91);                  // then leaves as well
    need(store.atomic_pending_entries() == 17, "seventeen records");
    need(!store.atomic_sweep(10, 9, 64) && store.atomic_pending_entries() == 17,
         "a head that has to stay gets one sweep: in a steady flow the next one takes it");
    need(store.atomic_sweep(10, 9, 3) && store.atomic_pending_entries() == 15 && freed == 2,
         "an allowance of three looks at the undecided head and frees the two records behind it");
    need(store.atomic_sweep(10, 9, 3) && store.atomic_pending_entries() == 14 && freed == 3,
         "of the next two the key behind the undecided write stays, the EXEC's record goes");
    need(store.atomic_sweep(10, 9, 64) && store.atomic_pending_entries() == 12 && freed == 5,
         "the walk goes on behind them to the end of the list");
    need(at(store, "b", UINT64_MAX) == 50 && at(store, "c", UINT64_MAX) == 60 &&
             at(store, "g", UINT64_MAX) == 91,
         "their newest versions are the keys' values");
    need(at(store, "g", 9) == 91 && at(store, "b", 9) == 50, "also at the lowest read point there can be");
    need(at(store, "a", UINT64_MAX) == 70 && at(store, "a", 6) == -1,
         "the key behind the undecided group keeps its versions");
    need(at(store, "f", UINT64_MAX) == 61 && at(store, "f", 5) == 41, "tickets out of order stay for the election");
    need(at(store, "d", UINT64_MAX) == 80, "the EXEC's value is the key's value");
    need(!store.atomic_sweep(10, 9, 64) && store.atomic_pending_entries() == 12, "nothing else may go");
    undecided.epoch.store(9, std::memory_order_release);
    for (int i = 0; i < 8 && store.atomic_pending_entries(); ++i) store.atomic_sweep(100, 90, 64);
    need(store.atomic_pending_entries() == 0, "decided: the prefix walk takes the rest");
    need(at(store, "a", UINT64_MAX) == 1 && at(store, "f", UINT64_MAX) == 61 &&
             at(store, "d", UINT64_MAX) == 80,
         "and every key has the value of its highest ticket");
    store.atomic_shutdown_release_records();
}

// A list long enough to have its index: versions that no sweep below may take.
static void pad(FlatStore& store) {
    for (int i = 0; i < 8; ++i) plain_version(store, "pad" + std::to_string(i), 99, 50 + i, i);
}
static void sweep_twice(FlatStore& store) {
    store.atomic_sweep(10, 9, 64);
    store.atomic_sweep(10, 9, 64);
}
static void drain(FlatStore& store) {
    for (int i = 0; i < 16 && store.atomic_pending_entries(); ++i) store.atomic_sweep(100, 90, 64);
    need(store.atomic_pending_entries() == 0, "decided: everything drains");
}

// A real indexed list, a small visit, a complete visit, one append, both decisions and both
// bounds in every order. The second ticket can pass the first. A failed child still gets a
// ticket. Every key behind the pinned head is independent, so eligibility alone is the oracle.
static void sweep_orders() {
    unsigned schedules = 0;
    for (bool refuse : {false, true}) {
        std::array<unsigned, 7> events{0, 1, 2, 3, 4, 5, 6};
        do {
            FlatStore store(64);
            store.set_cached_now_ms(100);
            uint64_t freed = 0, floor = 5, cutoff = 4;
            store.bind_atomic_state(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                    &freed, nullptr, nullptr);
            Decision head, high, low;
            exec_write(store, head, "head", 10, 1);
            pad(store);
            exec_write(store, high, "high", 11, 2);
            exec_write(store, low, "low", 12, 3);
            store.atomic_sweep(floor, cutoff, 64);  // leave the head once
            for (auto event : events) {
                switch (event) {
                    case 0: high.epoch.store(21, std::memory_order_release); break;
                    case 1:
                        if (refuse) low.aborted.store(true, std::memory_order_release);
                        low.epoch.store(6, std::memory_order_release);
                        break;
                    case 2: floor = 7; break;
                    case 3: cutoff = 6; break;
                    case 4: plain_version(store, "new", 13, 5, 4); break;
                    case 5: store.atomic_sweep(floor, cutoff, 10); break;
                    case 6: store.atomic_sweep(floor, cutoff, 64); break;
                }
                need(low.refs || (low.epoch && (refuse || (floor > 6 && cutoff >= 6))),
                     "no premature release across either bound");
                need(head.refs && high.refs, "the pin and the higher ticket remain");
            }
            // Finish a partial walk and give any newly decided record a complete retry.
            for (unsigned pass = 0; pass < 2; ++pass) store.atomic_sweep(floor, cutoff, 64);
            need(freed == 2 && !low.refs && high.refs && head.refs &&
                     at(store, "low", UINT64_MAX) == (refuse ? -1 : 3) &&
                     at(store, "new", UINT64_MAX) == 4, "every eligible record leaves");
            uint32_t seen = 0;
            store.atomic_sweep(21, 21, 64, &seen);
            need(seen == 1 && high.refs, "a moving floor below the minimum visits only the head");
            store.atomic_sweep(22, 21, 64);
            need(!high.refs && freed == 3, "the first crossed ticket restarts the walk");
            head.epoch.store(22, std::memory_order_release);
            drain(store);
            store.atomic_shutdown_release_records();
            ++schedules;
        } while (std::next_permutation(events.begin(), events.end()));
    }
    std::printf("sweep orders: %u schedules\n", schedules);
}

static void sweep_revisits() {
    FlatStore store(64);
    store.set_cached_now_ms(100);
    uint64_t freed = 0;
    store.bind_atomic_state(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &freed,
                            nullptr, nullptr);
    Decision head, last, failed;
    exec_write(store, head, "head", 10, 1);
    pad(store);
    exec_write(store, last, "last", 11, 2);
    sweep_twice(store);
    uint32_t seen = 0;
    store.atomic_sweep(11, 10, 64, &seen);
    need(seen == 2, "only the head and the undecided tail need another look");
    last.epoch.store(12, std::memory_order_release);
    store.atomic_sweep(13, 11, 64, &seen);
    need(seen == 2 && last.refs, "the cutoff still holds the newly decided tail");
    store.atomic_sweep(13, 12, 64, &seen);
    need(!last.refs && freed == 1, "a cutoff alone can release a record");
    ++freed;  // a release outside the walk, even if the cursor address hasn't changed
    store.atomic_sweep(13, 12, 64, &seen);
    need(seen == 9, "an external release invalidates the cursor before reuse");
    plain_version(store, "early", 12, 15, 3);
    plain_version(store, "late", 13, 19, 4);
    exec_write(store, failed, "failed", 14, 5);
    failed.aborted.store(true, std::memory_order_release);
    failed.epoch.store(30, std::memory_order_release);
    store.atomic_sweep(13, 12, 64, &seen);
    need(!failed.refs && freed == 3, "a positive ticket cannot mask a refusal");
    store.atomic_sweep(16, 15, 64, &seen);
    need(freed == 4, "the first qualifying ticket can precede the last retained one");
    head.epoch.store(31, std::memory_order_release);
    drain(store);
    store.atomic_shutdown_release_records();
}

// Versions between an undecided write and the newest one: nobody can ask for them.
static void middle_versions() {
    for (bool refuse : {false, true}) {
        FlatStore store(256);
        store.set_cached_now_ms(100);
        Decision undecided;
        exec_write(store, undecided, "a", 11, 1);
        for (int t = 2; t < 9; ++t) plain_version(store, "a", 20 + t, t, 10 * t);
        pad(store);
        sweep_twice(store);
        need(store.atomic_pending_entries() == 10, "of seven versions on top of an undecided write the newest stays");
        need(at(store, "a", UINT64_MAX) == 80 && at(store, "a", 9) == 80, "and is what everybody reads");
        if (refuse) undecided.aborted.store(true, std::memory_order_release);
        else undecided.epoch.store(9, std::memory_order_release);
        need(at(store, "a", UINT64_MAX) == (refuse ? 80 : 1), "the open write still wins or goes");
        drain(store);
        need(at(store, "a", UINT64_MAX) == (refuse ? 80 : 1), "to the same value");
        store.atomic_shutdown_release_records();
    }
}
// A refused write takes back what it installed, from any place in the list.
static void refused_writes() {
    FlatStore store(256);
    store.set_cached_now_ms(100);
    plain_version(store, "had", 21, 1, 7);
    plain_version(store, "had2", 21, 2, 8);
    need(store.atomic_sweep(10, 9, 64) && !store.atomic_pending_entries(), "two keys exist");
    Decision undecided, refused[4];
    exec_write(store, undecided, "a", 11, 1);
    exec_write(store, refused[0], "new", 12, 2);
    exec_write(store, refused[1], "had", 12, 3);
    exec_write(store, refused[2], "had2", 12, 4);
    plain_version(store, "had2", 22, 5, 9);
    exec_write(store, refused[3], "a", 12, 5);
    for (auto& d : refused) d.aborted.store(true, std::memory_order_release);
    pad(store);
    need(store.size() == 4 + 8, "the table holds what the refused writes installed");
    need(!store.atomic_settled(), "so it is not what anybody reads");
    sweep_twice(store);
    need(store.atomic_pending_entries() == 9, "the refused records are gone, and the plain one above one of them");
    need(store.size() == 3 + 8 && at(store, "new", UINT64_MAX) == -1, "the key that never was is out of the table");
    need(at(store, "had", UINT64_MAX) == 7 && at(store, "had2", UINT64_MAX) == 9, "the others have their values");
    need(!store.atomic_settled(), "a write is still open");
    undecided.epoch.store(9, std::memory_order_release);
    need(store.atomic_settled(), "decided, and the table shows it");
    drain(store);
    need(at(store, "a", UINT64_MAX) == 1, "the open write has its value");
    // A plain write on top of an open one may change its version again, until the open one is decided later.
    Decision behind;
    exec_write(store, behind, "t", 11, 1);
    plain_version(store, "t", 22, 50, 2);
    need(in_place(store, "t", 22) && in_place(store, "t", 22), "in place above an open write");
    behind.epoch.store(60, std::memory_order_release);
    need(!in_place(store, "t", 22), "not any more when that one gets the higher ticket");
    plain_version(store, "t", 22, 61, 3);
    need(in_place(store, "t", 22) && in_place(store, "t", 23) && at(store, "t", UINT64_MAX) == 3, "but in the next version");

    // Decided out of order: the table holds the younger install, readers get the older one.
    Decision late;
    exec_write(store, late, "a", 11, 20);
    plain_version(store, "a", 22, 91, 30);
    late.epoch.store(92, std::memory_order_release);
    need(at(store, "a", UINT64_MAX) == 20 && !store.atomic_settled(), "out of order: not settled");
    need(store.atomic_sweep(100, 95, 64) && store.atomic_settled() && at(store, "a", UINT64_MAX) == 20,
         "cleanup puts the winner into the table");
    store.atomic_shutdown_release_records();
}
// The records of one EXEC lie together in their connection's bucket and are skipped as a run.
// They may leave in any order.
static void runs_in_a_bucket() {
    for (int order = 0; order < 4; ++order) {
        FlatStore store(256);
        store.set_cached_now_ms(100);
        Decision open[4], exec, earlier;
        const char* const names[] = {"r0", "r1", "r2", "r3"};
        for (int i = 0; i < 4; ++i)     // hold three of the four keys, so one record leaves first
            if (i != order) exec_write(store, open[i], names[i], 40, 1);
        exec_write(store, earlier, "e", 31, 1);
        for (int i = 0; i < 4; ++i) exec_write(store, exec, names[i], 31, 10 + i);
        exec.epoch.store(5, std::memory_order_release);
        pad(store);
        const auto own = [&](const AtomicEntry& entry) { return entry.group_epoch == &exec.epoch; };
        need(store.atomic_has_foreign_unit_undecided(31, own), "the earlier open write is found behind the run");
        sweep_twice(store);
        need(store.atomic_pending_entries() == 3 + 1 + 3 + 8, "one record of the run is gone");
        need(store.atomic_has_foreign_unit_undecided(31, own), "and the walk still finds what is behind it");
        for (int i = 0; i < 4; ++i) {
            open[i].aborted.store(true, std::memory_order_release);
            sweep_twice(store);
            need(store.atomic_has_foreign_unit_undecided(31, own), "after each of them");
        }
        earlier.aborted.store(true, std::memory_order_release);
        need(!store.atomic_has_foreign_unit_undecided(31, own), "until it is refused");
        drain(store);
        for (int i = 0; i < 4; ++i) need(at(store, names[i], UINT64_MAX) == 10 + i, "the EXEC's values stand");
        store.atomic_shutdown_release_records();
    }
}

// Has a connection a write under way on a key? Two lists know, and each of them drops or skips what is
// decided. Over random histories, with a floor that keeps many versions, the answer is that of the test's own books.
static void open_writes_of_a_connection() {
    std::mt19937 random(20261224);
    const auto below = [&](uint32_t n) { return uint32_t(random() % n); };
    for (int history = 0; history < 12; ++history) {
        FlatStore store(256);
        store.set_cached_now_ms(100);
        struct Write {
            Decision decision;
            uint64_t conn;
            std::vector<std::string> keys;
            bool open = true;
        };
        std::deque<Write> writes;
        const uint32_t conns = 1 + history % 4, keys = 1 + history % 3 * 3;
        uint64_t ticket = 10;
        const auto key_of = [](uint32_t i) { return "w" + std::to_string(i); };
        const auto open_on = [&](uint64_t conn, const std::string& key) {
            for (const Write& w : writes)
                if (w.open && w.conn == conn && std::count(w.keys.begin(), w.keys.end(), key)) return true;
            return false;
        };
        const auto ask = [&](uint64_t conn, const std::string& key) {
            struct Ref { uint64_t hash; } ref{FlatStore::hash_key(name(key))};
            // Any group will do: an EXEC's records belong to none.
            return store.atomic_group_has_own_undecided(
                reinterpret_cast<const ScatterState*>(&writes), 1, conn, 0,
                [&](uint32_t) -> const Ref& { return ref; }, [&](const Ref&) { return name(key); });
        };
        const auto close = [&](bool refuse) {
            uint32_t pick = below(8);
            for (Write& w : writes)
                if (w.open && !pick--) {
                    if (refuse) w.decision.aborted.store(true, std::memory_order_release);
                    else w.decision.epoch.store(++ticket, std::memory_order_release);
                    w.open = false;
                    return;
                }
        };
        for (int step = 0; step < 1500; ++step) {
            const uint64_t conn = 7 + below(conns);
            const uint32_t what = below(16);
            if (what < 7) {
                std::vector<std::string> named;
                for (uint32_t i = 0; i < keys; ++i)
                    if (const std::string key = key_of(i); !below(keys) && !open_on(conn, key)) named.push_back(key);
                if (named.empty()) continue;
                Write& w = writes.emplace_back();
                w.conn = conn;
                w.keys = named;
                for (const auto& key : named) exec_write(store, w.decision, key, conn, step);
            } else if (what < 13) {
                close(what == 12);
            } else {
                store.atomic_sweep(what == 13 ? ticket : 11, ticket, 1 + below(64));
            }
            const std::string key = key_of(below(keys));
            need(ask(conn, key) == open_on(conn, key), "an open write on the key, as the books say");
            bool any = false, foreign = false;
            const Write* const mine = writes.empty() ? nullptr : &writes.back();
            for (const Write& w : writes) {
                any |= w.open && w.conn == conn;
                foreign |= w.open && w.conn == conn && &w != mine;
            }
            const auto own = [&](const AtomicEntry& entry) { return mine && entry.group_epoch == &mine->decision.epoch; };
            need(store.atomic_has_foreign_unit_undecided(conn, own) == foreign, "one of another unit");
            need(store.atomic_has_any_own_undecided(conn, reinterpret_cast<const ScatterState*>(&writes)) == any,
                 "one on any key");
        }
        for (Write& w : writes)
            if (w.open) w.decision.epoch.store(++ticket, std::memory_order_release);
        for (int i = 0; i < 20 && store.atomic_pending_entries(); ++i) store.atomic_sweep(ticket + 1, ticket, UINT32_MAX);
        need(!store.atomic_pending_entries(), "all of them go in the end");
        store.atomic_shutdown_release_records();
    }
}

// The versions of a key are asked from the newest end, with marks (FlatStore::atomic_from). Over random histories
// every reader, at any read point that is still kept, finds what the test's own books say.
//
// In two of three histories somebody also flushes. That is one record for all keys, and while one is in the list another
// resolver answers (FlatStore::atomic_resolve_range, flush.cc). It stays until the last read from before it has ended, so
// there the read from the past moves on now and then.
static void readers_find_their_version() {
    std::mt19937 random(24122026);
    const auto below = [&](uint32_t n) { return uint32_t(random() % n); };
    unsigned long old_reads = 0, inverted = 0, under_flush = 0, own_in_place = 0;
    const int ns = kSingleDatabase ? 0 : 3;
    for (int history = 0; history < 72; ++history) {
        FlatStore store(256);
        store.set_cached_now_ms(100);
        struct Made { uint64_t ticket; std::vector<uint64_t> by; int value; };
        struct Write {
            Decision decision;
            uint64_t conn;
            std::vector<std::string> keys;
            bool open = true;
            AtomicEntry* flush = nullptr;
        };
        std::map<std::string, std::vector<Made>> books;   // decided versions, in the order of their installs
        std::map<const Write*, std::map<std::string, size_t>> places;
        std::deque<Write> writes;
        const uint32_t conns = 2 + history % 5, keys = history % 4 == 3 ? 60 : 1 + history % 2 * 5;
        uint64_t ticket = 10;
        const bool flushes = history >= 24;
        uint64_t slow = 10;                               // the cut of a read from the past
        std::pair<std::string, uint64_t> changed;         // the last change in place: the key, and who made it
        bool just_changed = false;
        enum { kNone, kWaits, kUnderWay } flushing = kNone; // a flush has claimed the keys
        const auto key_of = [](uint32_t i) { return "r" + std::to_string(i); };
        const auto open_on = [&](uint64_t conn, const std::string& key) {
            for (const Write& w : writes)
                if (w.open && w.conn == conn && std::count(w.keys.begin(), w.keys.end(), key)) return true;
            return false;
        };
        // What the owner of the keys does with a flush that nobody looks behind any more (cmd/flush.inc).
        const auto finish_flushes = [&] {
            for (Write& w : writes) {
                if (!w.flush || w.open || !store.atomic_flush_ready(w.flush, slow + 1, ticket)) continue;
                if (!w.decision.aborted.load()) {
                    if (!store.atomic_flush_has_post(*w.flush)) store.detach_flush(ns, true);
                    else need(store.atomic_flush_erase(*w.flush, true), "a flush takes the old values away");
                    for (int i = 0; i < 100000 && !store.flush_join(); ++i) store.reclaim_step();
                    need(!store.flush_busy(), "a flush comes to its end");
                }
                store.atomic_flush_release(w.flush);
                w.flush = nullptr;
            }
        };
        for (uint32_t i = 0; i < keys; ++i) plain_version(store, key_of(i), 99, 5 + i % 5, -7 - int(i));
        for (uint32_t i = 0; i < keys; ++i) books[key_of(i)] = {{5 + i % 5, {99}, -7 - int(i)}};
        for (int step = 1; step <= 1200; ++step) {
            const uint64_t conn = 7 + below(conns);
            const std::string key = key_of(below(keys));
            const uint32_t what = below(20);
            if (flushes) {
                finish_flushes();
                if (!below(12)) slow += below(uint32_t(ticket - slow + 1));
            }
            // A flush claims all keys (docs/design/key-claims.md): it comes when every earlier write is decided,
            // and later ones wait until it is.
            bool open = false;
            for (const Write& w : writes) open |= w.open;
            if (flushing == kUnderWay && !open) flushing = kNone;
            if (flushes && flushing == kNone && !below(std::exchange(just_changed, false) ? 4 : 60)) flushing = kWaits;
            if (flushing == kWaits && !open) {
                flushing = kUnderWay;
                Write& w = writes.emplace_back();
                w.conn = conn;
                for (uint32_t i = 0; i < keys; ++i) w.keys.push_back(key_of(i));
                w.flush = store.atomic_install_flush(nullptr, ns, &w.decision.epoch, &w.decision.aborted,
                                                     &w.decision.refs, conn, 0);
                need(w.flush, "a flush has a record");
                for (const auto& k : w.keys) {
                    places[&w][k] = books[k].size();
                    books[k].push_back({0, {conn}, -1});
                }
            } else if (flushing != kNone && (what < 8 || (what >= 14 && what < 17))) {
                // the write waits; reads do not
            } else if (what < 8) {
                std::vector<std::string> named;
                for (uint32_t i = 0; i < keys; ++i)
                    if (const std::string k = key_of(i); !below(std::min(keys, 20u)) && !open_on(conn, k)) named.push_back(k);
                if (named.empty()) continue;
                Write& w = writes.emplace_back();
                w.conn = conn;
                w.keys = named;
                for (const auto& k : named) {
                    exec_write(store, w.decision, k, conn, step);
                    places[&w][k] = books[k].size();
                    books[k].push_back({0, {conn}, step});
                }
            } else if (what < 14) {
                uint32_t pick = below(4);
                for (Write& w : writes)
                    if (w.open && !pick--) {
                        w.open = false;
                        const bool refuse = what == 13;
                        if (!refuse) ++ticket;
                        for (const auto& k : w.keys) {
                            Made& made = books[k][places[&w][k]];
                            made.ticket = refuse ? UINT64_MAX : ticket;
                            if (!refuse && places[&w][k] + 1 < books[k].size()) ++inverted;
                        }
                        if (refuse) w.decision.aborted.store(true, std::memory_order_release);
                        else w.decision.epoch.store(ticket, std::memory_order_release);
                        break;
                    }
            } else if (what < 17) {
                if (open_on(conn, key)) continue;
                uint64_t at = 0;
                if (in_place(store, key, conn, &at)) {    // the value stays; its writers grow by one
                    for (Made& made : books[key])
                        if (made.ticket == at) made.by.push_back(conn);
                    changed = {key, conn};
                    just_changed = true;                  // a good moment for a flush
                } else {
                    plain_version(store, key, conn, ++ticket, step);
                    books[key].push_back({ticket, {conn}, step});
                }
            } else {
                store.atomic_sweep(slow + 1, ticket, 1 + below(64));
            }
            if (step % 100 == 0) need(FlatStoreRegressionTest::audit(store) != UINT64_MAX, "the index is whole, its marks hold");
            const std::string drawn = key;
            for (int ask = 0; ask < 4; ++ask) {
                uint64_t reader = below(3) ? 0 : 7 + below(conns);
                std::string key = drawn;
                if (changed.second && !below(4)) std::tie(key, reader) = changed;
                if (reader && open_on(reader, key)) continue;   // such a read waits for its own write
                const uint64_t cut = ask == 0 ? UINT64_MAX : ask == 1 ? slow : slow + below(uint32_t(ticket - slow + 1));
                bool flush = false;
                for (const Write& w : writes) flush |= w.flush != nullptr;
                const Made* best = nullptr;
                for (const Made& made : books[key])
                    if (made.ticket && made.ticket != UINT64_MAX &&
                        (made.ticket <= cut || std::count(made.by.begin(), made.by.end(), reader)) &&
                        (!best || made.ticket >= best->ticket))
                        best = &made;
                store.atomic_set_read_context(cut, reader);
                const long long found = at(store, key, cut);
                store.atomic_finish_plain();
                need(best && found == best->value, "a reader finds the version of its read point");
                old_reads += cut < ticket;
                under_flush += flush;
                own_in_place += flush && best->ticket > cut && best->by.front() != reader;
            }
        }
        for (Write& w : writes)
            if (std::exchange(w.open, false)) w.decision.epoch.store(++ticket, std::memory_order_release);
        slow = ticket;
        for (int i = 0; i < 20 && store.atomic_pending_entries(); ++i) {
            finish_flushes();
            store.atomic_sweep(ticket + 1, ticket, UINT32_MAX);
        }
        need(!store.atomic_pending_entries(), "all versions go in the end");
        store.atomic_shutdown_release_records();
    }
    need(old_reads > 5000 && inverted > 500, "enough old reads and enough writes decided out of order");
    need(under_flush > 2000 && own_in_place > 50,
         "enough reads under a flush, some of what the reader has changed in somebody else's version");
}
// Behind a slow read a key has a version per write. Who asks for the present looks at what is new, not at all of them.
static void the_present_does_not_walk() {
    unsigned long cost[2][4] = {};
    for (const bool many : {false, true}) {
        FlatStore store(256);
        store.set_cached_now_ms(100);
        std::deque<Decision> decisions;
        const int count = many ? 4000 : 10;
        for (int i = 0; i < count; ++i) {
            exec_write(store, decisions.emplace_back(), "hot", 11 + i % 7, i);
            decisions.back().epoch.store(20 + i, std::memory_order_release);
            store.atomic_sweep(15, 20 + i, 64);           // the slow read's floor: none may go
        }
        need(store.atomic_pending_entries() == uint32_t(count), "every version waits");
        const std::string hot = "hot";
        const Slice k = name(hot);
        const uint64_t hash = FlatStore::hash_key(k), now = 20 + count;
        const auto spent = [&](auto&& ask) { visits = 0; ask(); return visits; };
        need(at(store, "hot", UINT64_MAX) == count - 1, "the newest value");       // marks them all
        cost[many][0] = spent([&] { need(at(store, "hot", now) == count - 1, "read it again"); });
        cost[many][1] = spent([&] { need(!store.atomic_script_changed(hash, k, now), "nothing newer"); });
        cost[many][2] = spent([&] { store.atomic_visit_unit_records(hash, k, false, [](AtomicEntry&) {}, now); });
        exec_write(store, decisions.emplace_back(), "hot", 5, 77);
        decisions.back().epoch.store(now, std::memory_order_release);
        cost[many][3] = spent([&] { need(at(store, "hot", now) == 77, "the next version"); });
        need(at(store, "hot", 20 + count / 2) == count / 2, "and an old read finds its own");
        for (int i = 0; i < 4 && store.atomic_pending_entries(); ++i) store.atomic_sweep(now + 1, now, UINT32_MAX);
        store.atomic_shutdown_release_records();
    }
    for (int i = 0; i < 4; ++i)
        need(cost[1][i] == cost[0][i] && cost[1][i] <= 8, "4,000 versions cost what 10 do");
}

// 3. A save marks a settled table. Cleanup then goes on during the capture: what it changes got its
// records after the mark, and the write gate has saved its old value before that.
static void cleanup_during_capture() {
    FlatStore store(64);
    store.set_cached_now_ms(100);
    Decision late, refused;
    while (store.snapshot_prepare(2, 100) == FlatStore::SnapshotWriteResult::Pending) {}
    need(store.snapshot_mark(0, 100) && store.snapshot_active(), "a second capture is running");
    plain_version(store, "n", 21, 5, 50);
    plain_version(store, "n", 21, 6, 60);
    need(store.atomic_sweep(10, 9, 64) && store.atomic_pending_entries() == 0,
         "decided records below every read point leave during the capture");
    need(at(store, "n", UINT64_MAX) == 60, "and leave the newest value");
    exec_write(store, late, "inv", 12, 1);            // decided after the plain write behind it
    plain_version(store, "inv", 21, 5, 2);
    late.epoch.store(7, std::memory_order_release);
    exec_write(store, refused, "undo", 13, 9);        // refused, born after the mark
    refused.aborted.store(true, std::memory_order_release);
    need(at(store, "inv", UINT64_MAX) == 1 && at(store, "undo", UINT64_MAX) == -1, "what readers see before cleanup");
    need(store.atomic_sweep(10, 9, 64) && store.atomic_pending_entries() == 0,
         "keys that got their records after the mark are elected and undone during the capture");
    need(at(store, "inv", UINT64_MAX) == 1 && at(store, "undo", UINT64_MAX) == -1, "to the same values");
    store.snapshot_cancel();
    store.atomic_shutdown_release_records();
}

// A write of several strings as MSET does it on one shard. Returns what it displaced.
static std::vector<KvObj*> group_write(FlatStore& store, ScatterState& state, Decision& d,
                                       const std::string& value, uint64_t client = 11) {
    const auto n = static_cast<uint32_t>(state.keys.size());
    uint64_t membership = 0;
    for (uint32_t i = 0; i < n; ++i) membership |= atomic_membership_bit(xshard_atomic_key_hash(&state, i));
    void* entry = store.atomic_prepare_group(&state, 0, n, &d.epoch, &d.refs, &d.aborted, client, nullptr, membership);
    need(entry, "prepare a group");
    std::vector<KvObj*> made, displaced;
    for (uint32_t i = 0; i < n; ++i) {
        made.push_back(store.make_set_string(xshard_atomic_key_slice(&state, i), Slice(value.data(), value.size()), -1, false, true));
        need(made[i] && store.atomic_admit(xshard_atomic_key_slice(&state, i), made[i]), "admit");
    }
    size_t out = 0, in = 0;
    for (uint32_t i = 0; i < n; ++i) {
        KvObj* old = store.atomic_install_group(entry, xshard_atomic_key_hash(&state, i), xshard_atomic_key_slice(&state, i), made[i]);
        displaced.push_back(old);
        if (old) need(store.atomic_displaced_bytes(*old) == kvobj_size(old), "the size of what was displaced");
        if (old) out += store.atomic_displaced_bytes(*old);
        need(store.atomic_installed_bytes() == kvobj_size(made[i]), "the size of what was installed");
        in += store.atomic_installed_bytes();
    }
    store.atomic_finish_group_install(out, in);
    const auto before = key_reads;
    store.atomic_publish_group(entry, false);
    if (n == 1) need(key_reads == before, "the first key hash is already on the record at link");
    return displaced;
}
static void group_hashes() {
    FlatStore store(64);
    store.set_cached_now_ms(100);
    Decision first, second;
    ScatterState single{{"one"}}, pair{{"two", "three"}};
    group_write(store, single, first, "first");
    key_reads = 0;
    pad(store);
    need(!key_reads, "index backfill uses the first installed hash");
    group_write(store, single, second, "second");
    Decision wider;
    group_write(store, pair, wider, "pair");
    need(FlatStoreRegressionTest::audit(store) == 12,
         "all indexed occurrences match the original group spans");
    first.epoch.store(2);
    second.epoch.store(3);
    wider.epoch.store(4);
    drain(store);
    store.atomic_shutdown_release_records();
}
// The oldest version of each key needs no successor for the handoff. If
// later tickets cannot be lower, cleanup need not fetch even one name.
static void ticket_order() {
    for (bool inverted : {false, true}) {
        FlatStore store(256);
        store.set_cached_now_ms(100);
        Decision pending, a, b, c;
        ScatterState state{{"hot"}};
        exec_write(store, pending, "other", 12, 1);
        group_write(store, state, a, "first", 21);
        a.epoch.store(4);
        group_write(store, state, b, "second", 22);
        b.epoch.store(5);
        group_write(store, state, c, "third", 23);
        c.epoch.store(inverted ? 3 : 6);
        pad(store);
        key_reads = 0;
        sweep_twice(store);
        if (inverted) {
            need(key_reads && store.atomic_pending_entries() == 12,
                 "a lower ticket beyond the first successor keeps both earlier writes");
        } else {
            need(store.atomic_pending_entries() == 9,
                 "three versions left behind an unrelated head");
            need(!key_reads, "ordered suffix needs no group key lookups");
        }
        pending.epoch.store(9);
        drain(store);
        const auto key = name(state.keys.front());
        const auto* newest = store.atomic_resolve(FlatStore::hash_key(key), key, UINT64_MAX);
        need(newest && newest->str_value().sv() == (inverted ? "second" : "third"), "greatest ticket wins");
        store.atomic_shutdown_release_records();
    }
}

// 4. A displaced string goes without a look: the exchange has left its size in the record. Its block has
// left the caches by then, so here it is filled with rubbish in between. Whatever is no plain string in
// its own block, or is still on its way to a client, is looked at.
static void nobody_looks_again() {
    for (const bool behind : {false, true}) {
        FlatStore store(256);
        store.set_cached_now_ms(100);
        ScatterState state{{"g1", "g2", "g3"}};
        Decision first, second, third, open;
        const std::string value(200, 'v');
        // Behind an undecided write the records leave one by one, without it all together.
        if (behind) exec_write(store, open, "other", 12, 1), pad(store);
        auto none = group_write(store, state, first, value);
        need(!none[0] && !none[1] && !none[2], "new keys");
        first.epoch.store(5, std::memory_order_release);
        const auto old = group_write(store, state, second, value + "w");
        need(old[0] && old[1] && old[2], "the first values are displaced");
        for (KvObj* o : old) std::memset(static_cast<void*>(o), 0xee, 64);
        second.epoch.store(6, std::memory_order_release);
        for (int i = 0; i < 4; ++i) store.atomic_sweep(10, 9, 64);
        need(store.atomic_pending_entries() == (behind ? 9 : 0), "both groups have left");
        // The next three values of this size lie in those blocks.
        group_write(store, state, third, value);
        third.epoch.store(7, std::memory_order_release);
        for (uint32_t i = 0; i < 3; ++i) {
            KvObj* now = store.atomic_resolve(xshard_atomic_key_hash(&state, i), xshard_atomic_key_slice(&state, i), UINT64_MAX);
            need(now && now->str_value().n == value.size() && std::count(old.begin(), old.end(), now) == 1, "a block is used again, by its address");
        }
        open.epoch.store(8, std::memory_order_release);
        drain(store);
        // An integer, a value outside of its object, and one that a reply still needs.
        ScatterState mixed{{"m1", "m2", "m3"}};
        Decision a, b, c;
        group_write(store, mixed, a, "12345");
        a.epoch.store(10, std::memory_order_release);
        group_write(store, mixed, b, std::string(3000, 'x'));
        b.epoch.store(11, std::memory_order_release);
        KvObj* lent = store.atomic_resolve(xshard_atomic_key_hash(&mixed, 0), xshard_atomic_key_slice(&mixed, 0), UINT64_MAX);
        const char* bytes = lent->str_data();
        store.borrow(bytes);
        group_write(store, mixed, c, value);
        c.epoch.store(12, std::memory_order_release);
        drain(store);
        need(std::string(bytes, 3000) == std::string(3000, 'x'), "a lent value stays");
        store.unborrow(bytes);
        store.atomic_shutdown_release_records();
    }
}

int main() {
    group_hashes();
    ticket_order();
    nobody_looks_again();
    writes_in_place();
    writers_go_with_the_record();
    cleanup_per_key();
    sweep_revisits();
    sweep_orders();
    middle_versions();
    refused_writes();
    runs_in_a_bucket();
    open_writes_of_a_connection();
    readers_find_their_version();
    the_present_does_not_walk();
    cleanup_during_capture();
    std::printf("versions unit: %u checks, namespace=%s\n", checks, kSingleDatabase ? "db0" : "normal");
    return 0;
}
