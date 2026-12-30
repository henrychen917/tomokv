#pragma once
// STRICTORDER3 read certificates. Only strict images include this header.
// All table/version walks stay on the shard owner. No foreign record pointer
// is dereferenced, and no point read spins or retries.
//
// STRICT4MK precise validation. A key observation records the key's owner-local
// change mark (a per-hash-bucket counter), the visible object and the visible
// version's commit ticket. Marks are bumped by every physical change of a key
// (insert, overwrite, erase on every path including expiry reaps and eviction,
// TTL changes, MVCC install/collapse) and by every key lookup that is not a
// declared read, which covers in-place container edits: an in-place edit needs
// a lookup of its key in the same owner invocation. A shard epoch covers FLUSH,
// SWAPDB, DEBUG RELOAD and writes whose keys are undeclared; a membership serial
// covers creation, deletion, expiry, eviction and TTL membership for readers of
// the whole owner scope. Nothing here is bumped by task starts, polls or
// maintenance passes that change no key.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <ctime>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>
#include "../base/slice.h"
#include "atomic_mvcc.h"

namespace tomo::order {
// A strict read of a whole shard or by a script gets one optimistic attempt. If it does not stand,
// the claimed path reads. For MGET, EXISTS and TOUCH see LeanOdds.
inline constexpr unsigned kReadCollectAttempts = 1;
inline constexpr int64_t kExpirySkewMarginMs = 2;

// The keys that units have read which are decided and which nobody can see yet: the prefix M has not come to
// their ticket. Such a unit has given its claims back, so others write these keys again. A write that goes
// straight into the table is seen at once, at any M, and that would be before the unit it comes after. So
// a write to a key that stands here makes a version, with a ticket of its own, which is the later one
// (docs/design/versions.md, "Behind a command that nobody sees yet"). Usually M is there before the claims go
// back, and nothing gets here. By hash: a key that only shares it gets a version that nobody needs.
class UnseenReads {
    std::unordered_map<uint64_t, uint64_t> tickets_;  // by key, of the last unit
    uint64_t whole_ = 0;                              // the same for every key of the shard
    uint64_t last_ = 0;                               // the highest ticket here
    uint64_t seen_ = 0;                               // where M was at the last look: what lies below is over
    size_t kept_ = 0;                                 // how many keys the last look over all of them has left

public:
    // `seen`: where M is.
    void note(uint64_t hash, uint64_t ticket, uint64_t seen) {
        last_ = std::max(last_, ticket);
        try {
            uint64_t& last = tickets_[hash];
            last = std::max(last, ticket);
        } catch (const std::bad_alloc&) {
            whole_ = std::max(whole_, ticket);
        }
        // M can lag behind for as long as units come. Each key is looked at twice at most.
        if (tickets_.size() <= 2 * kept_) return;
        std::erase_if(tickets_, [&](const auto& key) { return key.second <= seen; });
        kept_ = tickets_.size();
    }
    void note_all(uint64_t ticket) { last_ = whole_ = std::max(last_, ticket); }
    bool holds(uint64_t hash) const {
        if (whole_ > seen_) return true;
        const auto key = tickets_.find(hash);
        return key != tickets_.end() && key->second > seen_;
    }
    // M has come to `seen`. True: nothing is left.
    bool forget(uint64_t seen) {
        seen_ = seen;
        if (last_ > seen) return false;
        *this = {};
        return true;
    }
};

// Owner-local change marks, out of line (one pointer in the store sidecar's
// reserved census words). Only the shard owner reads or writes them; they move
// with the shard. 64-bit counters do not wrap within any read window.
struct KeyMarks {
    static constexpr uint32_t kBuckets = 16384;
    static constexpr uint32_t kPinCells = 1024;
    uint64_t membership = 0;
    uint64_t epoch = 0;
    uint64_t pin_wildcard = 0;   // whole-shard expiry/eviction pins (broad fallback)
    uint64_t pin_total = 0;      // key pins currently placed
    uint32_t pins[kPinCells] = {};
    uint64_t bucket[kBuckets] = {};
    static uint64_t mix(uint64_t hash) {
        hash ^= hash >> 31;
        hash *= 0x9e3779b97f4a7c15ULL;
        hash ^= hash >> 29;
        return hash;
    }
    static uint32_t index(uint64_t hash) { return static_cast<uint32_t>(mix(hash)) & (kBuckets - 1); }
    static uint32_t pin_index(uint64_t hash) {
        return static_cast<uint32_t>(mix(hash) >> 40) & (kPinCells - 1);
    }
    // MKOPT (lean optimistic MGET): bucket[] and epoch keep one writer, the shard owner, and gain
    // remote readers, the lean MGET's coordinating thread. The owner bumps with a relaxed load and
    // a RELEASE store, before the change it marks can become visible to any other thread (every
    // publication of the change - the task's Done release, the write gate's progress word, a
    // group decision, a read-local table publication - is sequenced after the bump). The owner
    // reads its own words relaxed; a remote validator reads them ACQUIRE after it acquired every
    // round-1 fragment completion and after a seq_cst fence (proof: strict_lean_remote_check).
    static uint64_t load(const uint64_t& word, std::memory_order order) {
        return std::atomic_ref<uint64_t>(const_cast<uint64_t&>(word)).load(order);
    }
    static void bump(uint64_t& word) {
        std::atomic_ref<uint64_t> ref(word);
        ref.store(ref.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
#ifdef TOMO_MKOPT_NC_LATE_MARK
    // negative-control: the owner publishes a bucket bump only at its next own mark read, after
    // the change it marks became visible (a remote validator in between reads the old mark).
    static constexpr uint32_t kLate = 256;
    uint32_t late[kLate] = {};
    uint32_t late_count = 0;
    void defer(uint32_t index) {
        if (late_count < kLate) late[late_count++] = index;
        else bump(bucket[index]);
    }
    void publish_late() {
        for (uint32_t i = 0; i < late_count; ++i) bump(bucket[late[i]]);
        late_count = 0;
    }
#endif
    // Behind the words that others read.
    UnseenReads unseen;
    Looks looks;  // of the units that stand in `unseen`, for the next reads of their connections
};
static_assert(std::atomic_ref<uint64_t>::required_alignment <= alignof(uint64_t));

// MKOPT round-1 observation of one key, recorded by its owner fragment (arena, no allocation).
struct LeanKey {
    uint64_t mark = 0;      // the key's bucket mark after the lookup (and any reap it performed)
    uint64_t ticket = 0;    // the visible version's commit ticket (owner validation only)
    uintptr_t value = 0;    // the visible object (owner validation only; never dereferenced)
    int64_t deadline = -1;  // the visible object's key deadline, -1 when none
    uint8_t versioned = 0;  // a version record (or a FLUSH range) covered the key at the sample
    // MKOPT3 item 4: the smallest decided ticket of a version of the key above the sample's cut
    // (UINT64_MAX: none). Remote validation requires M below it (the version is still invisible).
    uint64_t horizon = UINT64_MAX;
};
// MKOPT round-1 observation of one participant shard group.
struct LeanGroup {
    const KeyMarks* marks = nullptr;  // the shard store's marks (allocated once, never freed
                                      // while the server runs: the store lives with its shard)
    uint64_t epoch = 0;               // the shard epoch (FLUSH, SWAPDB, DEBUG RELOAD) at the sample
    int64_t now = 0;                  // the participant's expiry instant (cut and watermark)
    uint8_t owner_check = 0;          // an undecided version, field TTLs or no marks: owner validation
    uint8_t versioned = 0;            // MKOPT3: some key of the group had a version record
    uint8_t above = 0;                // some key was found above the cut (resolved_above)
};
// MKOPT: the parse loop asks xshard_prepare for a lean strict reader (IO thread only).
inline thread_local bool strict_lean_request = false;
#ifdef TOMO_CORE_CONCURRENCY_TEST
// Test instrumentation (fixture images only): lean attempts retried and handed to the fallback.
inline std::atomic<uint64_t> test_strict_lean_retries{0};
inline std::atomic<uint64_t> test_strict_lean_fallbacks{0};
// MKOPTFIX2: retry-lane passes in which a claim fallback waited for an older op of its connection.
inline std::atomic<uint64_t> test_strict_lean_fallback_waits{0};
// STRICT14 R2IO: round 2 runs executed by a coordinator IO (strict14_round2_io, multi.inc).
inline std::atomic<uint64_t> test_strict14_round2_io{0};
#endif
// MKOPT: whether the last owner resolve on this thread walked a version record of its key (or a
// FLUSH range). Written by atomic_resolve_internal and the record-free find() arm.
inline thread_local bool resolved_versioned = false;
// MKOPT3 item 4: written by atomic_resolve_internal for the key it resolved. undecided: a version
// of the key was undecided (or a FLUSH range covered it); horizon: the smallest decided ticket of a
// version of the key above the resolve's cut (UINT64_MAX: none). Callers reset both before a
// lookup that may not reach the resolver.
inline thread_local bool resolved_undecided = false;
inline thread_local uint64_t resolved_horizon = UINT64_MAX;
// The ticket of what the last resolve returned, if the reader's cut does not cover it, otherwise 0. The
// reader's connection has written that version, or has changed it, so it finds it at any cut. Whoever
// reads several keys has to see M there first (docs/design/versions.md, "Behind a write of its own").
inline thread_local uint64_t resolved_above = 0;
// A lean read (MGET, EXISTS, TOUCH) whose check fails can be collected again, or read under claims.
// To collect again costs one collection. The claims cost about four, because they also hold up the
// writers of these keys. If a collection fails with probability p, it takes 1/(1-p) of them until one
// stands. So collecting again pays while p is below 3/4, which each worker estimates from the reads
// it coordinates. Three repeats are the limit: by then at least two of three reads are through even
// at that p, and no read starves.
//
// MGET and MSET of 8 keys 1:1 in strict order over 8,192 keys, 16 workers, 256 connections: with
// claims after the first failure 29% of the reads took them and the total was 29% lower than with
// three repeats, where 4% did.
inline constexpr unsigned kLeanAttempts = 4;
struct LeanOdds {
    static constexpr uint32_t kOne = 1u << 16;
    uint32_t failing = 0;  // p in units of 1/kOne, over about the last 32 collections
    void note(bool failed) { failing += ((failed ? kOne : 0) >> 5) - (failing >> 5); }
    bool again(unsigned attempts) const { return attempts < kLeanAttempts && failing < kOne / 4 * 3; }
};
inline thread_local LeanOdds lean_odds;
// WIN19: the key-count threshold of the STRICT14 LEANWIN admission window. A lean reader with
// fewer keys than this bypasses the window entirely (no slot, no window test, no cut FIFO); a
// reader with at least this many keys takes an admission-only slot. A bypassing reader holds no
// slot, so its claim fallback inherits none: it passes the window test like any other cut
// (multi_dispatch_attempt). 1 would make every lean reader take a slot (the strict14r2 design).
// 16 (win19): the measured 8-key readers bypass (the window cost them 11% at 8 cores) and 32-key
// readers keep their slot (the window's measured gain); 16 splits the unmeasured 9..31 range at
// the geometric midpoint of 8 and 32 (quickab measures k=8 and k=32 only). rel21: fixed at 16
// (the measurement override TOMO_STRICT14_LEANWIN_MINKEYS was removed with the switches).
inline constexpr uint32_t kLeanWindowMinKeys = 16;
static_assert(kLeanWindowMinKeys >= 1, "a lean reader with no keys never reaches the window");
// STRICT7STARVE: admitted atomic groups (MSET, MSETNX, multi-key DEL/UNLINK, EXEC) one connection
// keeps in flight. The write gate runs a connection's atomic writes one at a time, so a second
// group keeps the gate fed (it starts as soon as the first is performed) and a third adds only a
// held window credit and gate polling (multi.inc / scatter_engine.inc, STRICT7STARVE).
inline constexpr unsigned kLeanGroupsPerConnection = 2;

// BUGS15: an optimistic attempt of a standalone strict RANDOMKEY asks xshard_prepare (IO thread,
// around prepare_commands) for a one-shard probe of this shard instead of the all-owner census;
// -1: none. The participant probes random slots at its read cut in one owner invocation
// (FlatStore::random_probe): a visible key is a one-instant answer of that owner event; a miss
// fails the attempt (never a nil answer), and the claimed census attempt answers next: the
// full walk, which also answers nil.
inline thread_local int32_t strict_random_probe_shard = -1;

// A lookup bumps its key's mark unless the executing context is a declared
// read (a strict collection or validation, or the owner executing a command
// whose registry row is read-only). Unknown contexts bump: the failure mode of
// a missed read scope is a false invalidation, never a missed change.
inline thread_local unsigned lookup_read_depth = 0;
struct LookupReadScope {
    bool active;
    explicit LookupReadScope(bool on = true) : active(on) { if (active) ++lookup_read_depth; }
    ~LookupReadScope() { if (active) --lookup_read_depth; }
    LookupReadScope(const LookupReadScope&) = delete;
    LookupReadScope& operator=(const LookupReadScope&) = delete;
};

// Commit ticket of the version the last owner resolve returned on this thread:
// 0 for the physical/base image, the repaired group epoch for a committed
// version, kUnknownTicket where identity is not stable (own private candidate,
// range resolver). Validation never accepts kUnknownTicket.
inline constexpr uint64_t kUnknownTicket = UINT64_MAX;
inline thread_local uint64_t resolved_ticket = 0;

struct VisibleRead {
    uint64_t hash;
    uint64_t cut;      // the MVCC cut this read resolved under
    uint64_t mark;
    uint64_t ticket;
    uintptr_t value;
    uint8_t ns;
    std::string key;
};
// The count that a PFCOUNT found and the value does not keep yet.
struct ReadCardinality {
    uint64_t hash, mark, count;
    const void* value;
    uint8_t ns;
    std::string key;
};
struct ReadCollect {
    const void* store = nullptr;
    uint64_t cut = 0;
    uint64_t membership = 0;
    uint64_t epoch = 0;
    uint64_t ttl_count = 0;      // key TTL count at first entry
    uint64_t field_ttl_count = 0; // field TTL count at first entry
    uint32_t invocations = 0;
    int64_t now = 0;
    uint64_t above = 0;           // the highest resolved_above of its reads
    bool started = false;
    bool failed = false;
    bool validated = false;
    bool collected = false;
    bool recording = true;
    bool expiry_hold = false;
    bool broad = false;          // observes the whole owner scope (KEYS, DBSIZE, ...)
    bool had_records = false;    // MVCC records present at first entry
    std::vector<VisibleRead> reads;
    std::vector<ReadCardinality> cardinalities;
    // Reuse capacity across attempts; keys within the SSO bound never allocate.
    void reset_attempt() {
        store = nullptr; cut = 0; membership = 0; epoch = 0; ttl_count = 0; field_ttl_count = 0;
        invocations = 0; now = 0; above = 0;
        started = failed = validated = collected = expiry_hold = had_records = false;
        recording = true;
        reads.clear();
        cardinalities.clear();
    }
    void note_cardinality(uint64_t hash, Slice key, const void* value, uint64_t count,
                          uint64_t mark) {
        try {
            cardinalities.push_back({hash, mark, count, value, static_cast<uint8_t>(key.ns),
                                     std::string(key.p, key.n)});
        } catch (...) {}  // the next PFCOUNT counts again
    }
};
inline thread_local ReadCollect* read_collect = nullptr;
struct ReadCollectScope {
    ReadCollect* previous;
    LookupReadScope read_lookups;
    explicit ReadCollectScope(ReadCollect* next)
        : previous(read_collect), read_lookups(next != nullptr) { read_collect = next; }
    ~ReadCollectScope() { read_collect = previous; }
};
inline void observe_read(const void* store, uint64_t hash, Slice key, const void* value,
                         uint64_t cut, uint64_t ticket, uint64_t mark) {
    auto* collect = read_collect;
    if (!collect || !collect->recording || collect->store != store || collect->failed) return;
    try {
        collect->reads.push_back({hash, cut, mark, ticket, reinterpret_cast<uintptr_t>(value),
                                  static_cast<uint8_t>(key.ns), std::string(key.p, key.n)});
    } catch (...) { collect->failed = true; }
    if (resolved_above > collect->above) collect->above = resolved_above;
}
} // namespace tomo::order
