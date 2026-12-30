// FlatStore owns each shard's open-addressed keyspace, expiry indexes, snapshot cursor,
// borrow registry and owner-local MVCC state. It is included through shard.h and directly
// by store/command helpers and fixtures; definitions stay in each including translation unit.
// flatstore_atomic.inc, flatstore_flush.inc and flatstore_random.inc supply members inside the
// class; flatstore_impl.h, included just after it, defines the private storage, snapshot and
// read-local helpers declared from expire_found to rehash_step.
//
// The shard owner serializes mutations. Unarmed accesses use ordinary slot loads/stores;
// armed foreign probes acquire-load slots and topology, while writers release-publish
// replacement string objects and defer reclamation through the bound QSBR sink. Foreign
// readers must hold their caller's QSBR lifetime and validate the captured topology.
// Collection payloads and atomic header metadata have separate mutation rules; the whole
// KvObj is not immutable. try_overwrite_read_local rejects in-place string overwrite.
//
// Resizing moves eight-byte slot words, not the objects they name. Mutations and owner
// maintenance migrate bounded batches; lookups search both tables without advancing rehash.
// Armed resize admission reserves its retirement record before publishing the new table;
// the final step hands off the old table without waiting for object-ring capacity. QSBR
// may delay freeing it. Snapshot capture temporarily retains the old table's slot layout.
// Shard migration moves no slots or objects: the router reassigns ownership, and an armed
// store's retire sink is rebound at a quiesced handoff (rebind_read_local_retire_sink).
//
//   tab_[0]  current table; new keys are inserted here.
//   tab_[1]  old table during rehash, or frozen slot layout during snapshot capture.
//
// Between owner operations each key has at most one visible slot across both tables.
// Detached generations remain physically occupied until owner maintenance withdraws them.
// find returns the first visible match, erase stops there, size sums the visible
// live counts and SCAN visits both tables. Replacement must remove an old-table copy before
// publishing the new current-table copy, or deleting the replacement can resurrect the old
// value. Rehash briefly publishes two words naming the same object before tombstoning the
// source. Armed readers search the source first, then the destination. A replacement
// that withdraws its source first publishes a key exclusion for the gap.
//
// Slot encoding: [63:49] hash tag, [48] tombstone/pre-image mark, [47:0] KvObj pointer.
// Boot probes the allocator's address width; make_word asserts that each packed pointer
// fits. Zero is EMPTY and stops a probe. A nonzero pointer names an object; a nonzero word
// with a zero pointer is a reusable tombstone and does not stop probing.
//
// The router consumes low hash bits. Reusing them directly as a table index would restrict
// keys in a shard to a small set of homes and produce long probe runs. slot_start mixes the
// hash again before masking. Hash tags reject mismatches before loading key bytes.
#pragma once
#include "../base/owner_counter.h"
#include "../core/exec1s.h"
#include "../core/slice_target.h"
#include "../core/genthread_pipeline.h"
#include "memory_budget.h"
#if TOMO_STRICT_BUILD
#include "../core/order_watermark.h"
#include "strict_reads.h"
#endif
#include "../core/expiry_cut.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include "../base/tomo_assert.h"
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <type_traits>
#include <utility>
#include <unordered_map>
#include <vector>
#include "../base/alloc.h"
#include "../core/atomic_tripwire.h"
#include "eviction.h"
#include "../cmd/notify.h"
#include "../cmd/client_pause.h"
#include "kv_block_cache.h"
#include "kvobj.h"
#include "db_index.h"
#include "flush_index.h"
#include "../cmd/t_hash_ttl.h"
#include "use_steps.h"

// tests/table_copy_unit.cc takes each rule of FlatStore::copy_slots out in turn.
#ifdef TOMO_STORE_REGRESSION_TEST
namespace tomo::copy_rules {
enum Name { FollowNew, FollowReplaced, FollowGone, OnlyWhatIsCopied, DropAtFlush, Count };
inline bool off[Count] = {};
}  // namespace tomo::copy_rules
#define TOMO_COPY_RULE(name) (!copy_rules::off[copy_rules::name])
#else
#define TOMO_COPY_RULE(name) true
#endif
#include "atomic_mvcc.h"
#include "foreign_read_safety.h"
#include "read_local_reclaim.h"
#include "hash_read_view.h"
#include "../snapshot/format.h"
#include "../persist/aof.h"

namespace tomo {

// The keys one unfinished EXEC names on this shard. It may read a key more than once, so
// eviction must not take the key between two of those reads. An ExpiryCuts bound cannot say
// this: a victim need not have a deadline. Only the shard's owner links, walks and unlinks a
// node. The node lives in the transaction, the hashes in its claims.
struct VictimShield {
    VictimShield* next = nullptr;
    VictimShield** link = nullptr;  // what points at this node; null while unlinked
    const char* hashes = nullptr;   // `count` uint64_t, `stride` bytes apart
    uint32_t stride = 0, count = 0;

    VictimShield() = default;
    ~VictimShield() { drop(); }
    VictimShield(const VictimShield&) = delete;
    VictimShield& operator=(const VictimShield&) = delete;

    void raise(VictimShield*& head) {
        next = head;
        link = &head;
        if (next) next->link = &next;
        head = this;
    }
    void drop() {
        if (!link) return;
        *link = next;
        if (next) next->link = link;
        next = nullptr;
        link = nullptr;
    }
    bool names(uint64_t hash) const {
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t named;
            std::memcpy(&named, hashes + size_t(i) * stride, sizeof(named));
            if (named == hash) return true;
        }
        return false;
    }
};

// One physical database on one shard. Even UINT32_MAX deadlines of
// INT64_MAX fit in the sum. Round only after INFO has combined the shards.
struct KeyspaceStats {
    uint32_t keys = 0, expires = 0;
    unsigned __int128 deadlines = 0;
};

// Owner-maintained monitoring sidecar, allocated/freed by FlatStore's storesize helpers.
// The calendar cursor is owner state. Only a publication boundary changes the
// observer's keyspace row, including when a FLUSH discards the entire calendar.
struct StoreSizeState {
    uint64_t expiry_cursor = 0;
    // Single owner writes; INFO observes without touching the value or table.
    std::atomic<uint64_t> external_inplace{0};
    std::atomic<uint64_t> keyspace{0};
    std::atomic<bool> field_ttl_attention{false};
    // Owner-only cursor and charges in the gap preceding word_publish_incr.
    bool intent_turn = false;
    AtomicScriptIntent** intent_cursor = nullptr;
    size_t metadata_bytes = 0;
    std::atomic<uint64_t> published_cached{0}, published_retained{0};
    // Owner-written lifetime INFO counters, isolated from monitoring and read-local hot fields.
    alignas(64) uint64_t word_publish_incr = 0;
    uint64_t word_publish_ttl = 0;
    uint64_t word_publish_unaligned = 0;
    // Owner state and cold observer counters; no table/object layout changes.
    MaxmemoryPolicy score_policy = MaxmemoryPolicy::NoEviction;
    // Preserve the placement of construction counters after dropping the
    // percentage and the boot-only shadow of the shard limit.
    std::atomic<uint64_t> victim_slots{0};
    std::atomic<uint64_t> extern_built{0};
    std::atomic<uint64_t> embed_free{0};
    std::atomic<uint64_t> expiry_bytes{0};
    VictimShield* shields = nullptr;  // owner only, moves with the shard
    std::atomic<uint64_t> peak_deficit{0}, key_overdue_ms{0}, field_overdue_ms{0};
    std::atomic<uint64_t> action_ns{0}, service_ns{0}, actions{0};
    static void peak(std::atomic<uint64_t>& cell, uint64_t value) {
        if (value > cell.load(std::memory_order_relaxed))
            cell.store(value, std::memory_order_relaxed);
    }
};

// Co-allocated with the monitoring state at boot, before any possible
// retirement. Moving the shard preserves every outstanding fence address.
struct StoreReclaimState : StoreSizeState {
    KvObj* destroy_head = nullptr;
    KvObj* destroy_tail = nullptr;
    size_t destroy_bytes = 0;
    std::atomic<uint32_t> destroy_count{0};  // single writer, sampled by INFO
    bool flush_sync = false, slot_turn = false, frozen_before_flush = false;
    bool index_partial = false;  // some database has an index that has not seen every slot
    bool index_flushed = false;  // some index leads the reclaim to the keys of a flush
    uint64_t flush_pending = 0;
    KvObj** flush_post = nullptr;
    uint32_t flush_post_count = 0;
    FlushIndex index[3];  // current, source, prepared snapshot
    // This store's part of the server's memory budget (memory_budget.h). Owner only.
    // FlatStore::maxmemory_limit_, the word that admission tests, is equal to lease.bytes, except
    // while the limit is lifted for one owner task.
    MemoryLease lease;
    // Where a capture was when a search found no key that may go (FlatStore::capture_room). One
    // that an earlier capture left costs a write the wait for one step.
    uint32_t capture_spent = UINT32_MAX;
    // When the keys were last used, and where the walk over them is that frees names for the next steps
    // (use_steps.h, FlatStore::walk_uses). It goes through the slots of the tables that were there when
    // it began. A table that is gone was left by its keys one by one, and each got its name as it moved.
    UseSteps uses;
    struct UseWalk {
        const uint64_t* table[2] = {};
        uint64_t slots[2] = {};
        uint64_t at = 0;       // in the first of them, and behind it in the second
        uint64_t ns = 0;       // how long it has taken so far
        bool stepped = false;  // the maintenance action under way is one of its
        uint64_t all() const { return slots[0] + slots[1]; }
    } use_walk;
    // Growth while a capture holds the second table (FlatStore::copy_slots): a larger current table is
    // built beside the present one, a few slots at a time, and takes its place when it has every key.
    struct TableCopy {
        uint64_t* table = nullptr;
        uint32_t cap = 0, live = 0, tombs = 0;
        uint32_t pos = 0;  // the slots before it have been copied, and what changes there follows
        FlushIndex index;
        std::unique_ptr<ResizeRetirement>
            record;  // for the table that it replaces, with local readers
        ~TableCopy() { std::free(table); }
    } copy;
    // What the five bits in the headers mean now, or meant when the limit was switched off.
    enum class Bits : uint8_t { None, Steps, Counts } bits = Bits::None;
    // The walk that gives every key a first LFU count (FlatStore::configure_eviction): a scan cursor.
    uint64_t score_cursor = 0;
    bool score_walk = false;
    // While the bits change their meaning, what RESTORE says of keys: of when their last use is, or that
    // their count is given already. By the hash of the key.
    std::unordered_map<uint64_t, int64_t> scores_given;
    // What each pool of spare blocks may hold under a memory limit (FlatStore::limit_spares).
    size_t spare_room = SIZE_MAX;
    // For Server::memory_look, beside lease.unused: what the policy could evict here.
    std::atomic<uint64_t> published_evictable{0};
    // Times the budget gave this store more, and times it was lent room at the limit (INFO).
    std::atomic<uint64_t> lease_grants{0}, lease_loans{0};
    // The footprints that the last exchange has worked out, of the object that it took out and of the one
    // that it put in (FlatStore::atomic_exchange_physical), for those who go on with the two.
    size_t displaced_bytes = 0, installed_bytes = 0;
    // The blocks kept for reuse follow the demand, each size by itself: one that comes back stays only
    // while fewer are there than were asked for since the timer's last visit, or between the two
    // before it. A size that more comes back of than anybody asks for is freed at once, while it is warm.
    // The demand is the only limit (under maxmemory `spare_room`, too): 4 MB as a second one cost
    // MSETs of 4 KB values 6% on 8 workers, and said nothing about any other load or machine.
    struct SpareDemand {
        uint32_t held = 0, asked = 0, before = 0;
        uint32_t wanted() const { return std::max(asked, before); }
    };
    struct SpareValues : SpareDemand {
        uint32_t room = 0;  // for addresses, in AtomicPendingState::free_values
        size_t bytes = 0;   // of each block
    };
    SpareDemand spare_entries[AtomicPendingState::kPoolClasses];
    SpareValues spare_values[AtomicPendingState::kPoolClasses];
    // Sizes that hold more than that since the last visit, a bit each (atomic_release_spare).
    uint64_t surplus_entries = 0, surplus_values = 0;
    static_assert(AtomicPendingState::kPoolClasses <= 64);
    // Collections that a write left between two tables (FlatStore::note_table_change).
    struct ChangingTable {
        TableStep step;
        uint64_t hash;
        std::string key;
        uint32_t ns;
    };
    std::vector<ChangingTable> changing;
    // The read points of the scripts and EXECs that have reserved keys here (atomic_unseen).
    std::vector<const std::atomic<uint64_t>*> holders;
};

// Allocation-failure injection, compiled when NDEBUG is absent, as in the Makefile's default
// builds, release included. Defining NDEBUG also disables TOMO_ASSERT. Each table allocation
// checks a relaxed atomic counter; probes without allocation do not consult it. This includes
// allocations initiated by commands as well as startup and maintenance.
#ifndef NDEBUG
inline std::atomic<uint32_t> g_flatstore_table_alloc_failures{0};

inline void flatstore_debug_fail_table_allocations(uint32_t count) {
    g_flatstore_table_alloc_failures.store(count, std::memory_order_relaxed);
}

inline bool flatstore_debug_consume_table_alloc_failure() {
    uint32_t remaining = g_flatstore_table_alloc_failures.load(std::memory_order_relaxed);
    while (remaining) {
        if (g_flatstore_table_alloc_failures.compare_exchange_weak(remaining, remaining - 1,
                                                                   std::memory_order_relaxed))
            return true;
    }
    return false;
}
#endif

inline void* flatstore_table_calloc(size_t count, size_t width) {
#ifndef NDEBUG
    if (flatstore_debug_consume_table_alloc_failure()) return nullptr;
#endif
    return alloc_zeroed(count, width);
}

struct ScatterState;
uint64_t xshard_atomic_key_hash(const ScatterState* state, uint32_t ordered_index);
Slice xshard_atomic_key_slice(const ScatterState* state, uint32_t ordered_index);

inline uint64_t mix64(uint64_t h);

#include "expire_calendar.h"

// 64-bit finalizer (murmur3 fmix64). Cheap, and it decorrelates the index bits from the router's.
// ---- hash hardening ---------------------------------------------------------------------------
// Collisions are a CORRECTNESS non-event (find_in compares full key bytes after the tag filter)
// but a deterministic public hash is a DoS surface: craft keys sharing the low 14 bits and one
// thread does all the work; craft keys sharing slot_start and the probe runs the clustering
// pathology on purpose. Two layers, both keyed at boot from the kernel:
//   - the default mix64 path folds a random seed, killing offline precomputation for free;
//   - --hash siphash switches to SipHash-1-2 (redis's choice since 4.0), the principled PRF
//     answer for adversarial deployments.
// The kind is a boot-time enum read through one perfectly-predicted branch -- not a function
// pointer, which would tax every hash with an indirect call.
enum class HashKind : uint8_t { Mix64Seeded = 0, SipHash12 = 1 };
inline HashKind g_hash_kind = HashKind::Mix64Seeded;
// Chosen in main before workers start (fresh random or persistence metadata); read-only after.
inline uint64_t g_hash_seed = 0;
inline uint64_t g_sip_k0 = 0, g_sip_k1 = 0;

inline uint64_t rotl64(uint64_t x, int b) { return (x << b) | (x >> (64 - b)); }

// SipHash-1-2, reference-faithful, little-endian loads via memcpy.
inline uint64_t siphash12(const char* p, size_t n) {
    uint64_t v0 = 0x736f6d6570736575ULL ^ g_sip_k0;
    uint64_t v1 = 0x646f72616e646f6dULL ^ g_sip_k1;
    uint64_t v2 = 0x6c7967656e657261ULL ^ g_sip_k0;
    uint64_t v3 = 0x7465646279746573ULL ^ g_sip_k1;
    auto round = [&] {
        v0 += v1;
        v1 = rotl64(v1, 13);
        v1 ^= v0;
        v0 = rotl64(v0, 32);
        v2 += v3;
        v3 = rotl64(v3, 16);
        v3 ^= v2;
        v0 += v3;
        v3 = rotl64(v3, 21);
        v3 ^= v0;
        v2 += v1;
        v1 = rotl64(v1, 17);
        v1 ^= v2;
        v2 = rotl64(v2, 32);
    };
    const size_t end = n & ~size_t(7);
    for (size_t i = 0; i < end; i += 8) {
        uint64_t m;
        std::memcpy(&m, p + i, 8);
        v3 ^= m;
        round();
        v0 ^= m;
    }
    uint64_t b = static_cast<uint64_t>(n) << 56;
    for (size_t i = end; i < n; i++)
        b |= static_cast<uint64_t>(static_cast<unsigned char>(p[i])) << (8 * (i - end));
    v3 ^= b;
    round();
    v0 ^= b;
    v2 ^= 0xff;
    round();
    round();
    return v0 ^ v1 ^ v2 ^ v3;
}

inline uint64_t mix64(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

// ---- reverse-binary SCAN cursors ---------------------------------------------------------------
// THE guarantee every SCAN family member owes: an element present for the WHOLE iteration is
// returned at least once, no matter how many times the table was resized underneath it. A cursor
// that is a raw slot number cannot keep that promise -- doubling the table moves a key from a slot
// AHEAD of the cursor to one BEHIND it, and the key is silently never emitted.
//
// Reverse-binary traversal (Redis's dictScan algorithm) needs one property of the table homes:
// the home index is `hash & (2^k - 1)`, so a key's home in the small table is its home in the big
// table with the extra high bits masked off. Count the cursor in BIT-REVERSED order and the high
// bits therefore move FASTEST, which makes every family of homes that share the small table's low
// bits a contiguous block of the visiting order. A resize can then only move a key between homes
// that are on the same side of the cursor -- both already visited, or both still to come.
//
// The carry of a reversed increment clears the leading ones in the mask and sets the first
// zero. Keep the lower bits. Bits above the mask never matter, even on a client-supplied cursor.
// An all-ones home wraps to zero.
inline uint64_t scan_cursor_reverse_bits(uint64_t v) {
    v = ((v & 0x5555555555555555ULL) << 1) | ((v >> 1) & 0x5555555555555555ULL);
    v = ((v & 0x3333333333333333ULL) << 2) | ((v >> 2) & 0x3333333333333333ULL);
    v = ((v & 0x0f0f0f0f0f0f0f0fULL) << 4) | ((v >> 4) & 0x0f0f0f0f0f0f0f0fULL);
    v = ((v & 0x00ff00ff00ff00ffULL) << 8) | ((v >> 8) & 0x00ff00ff00ff00ffULL);
    v = ((v & 0x0000ffff0000ffffULL) << 16) | ((v >> 16) & 0x0000ffff0000ffffULL);
    return (v << 32) | (v >> 32);
}

inline uint64_t scan_cursor_next(uint64_t cursor, uint64_t mask) {
    const uint64_t carry = std::bit_floor(~cursor & mask);
    return carry ? (cursor & (carry - 1)) | carry : 0;
}

// The command walker advertises expiry of visited keys. All walkers hide
// expired keys even when the owner lacks credit to remove them physically.
// A funded visit removes the key and publishes expiry effects exactly once.
// Keep the visitor trait for the SCAN command and its regression fixture.
template <typename Fn>
inline constexpr bool kScanExpiresVisited = requires { requires Fn::kExpiresVisited; };

class /* TOMO_TOOL_BIND FlatStore */ FlatStore;
struct FlatStoreLayoutLock;

// FlatStore owns this extended pending-state allocation while the read-local lane is prepared.
// AtomicPendingState is first (asserted below), allowing atomic_pending_ to address either
// allocation shape without changing FlatStore offsets. The owner mutates counters, filter and
// retire binding. Foreign probes acquire the lookup descriptor, shard word and atomic cells.
// The sink borrows owner resources; resize_retirement owns a reserved table-retirement record.
// Unarmed atomic_ensure_pending allocates the smaller AtomicPendingState; preparation may fail.
struct ReadLocalStoreState {
    AtomicPendingState atomic;
    // W changes on structural publication and the first pending entry.
    std::atomic<uint64_t> publication{0};
    ReadLocalRetireSink retire_sink{};
    std::unique_ptr<ResizeRetirement> resize_retirement;
    uint64_t pending_count = 0;
    HashViewCache* hash_views_owner = nullptr;  // existing line-23 padding; owner only
    // One immutable table encoded by value, or a pointer to the immutable
    // resize pair. Zero declines before touching either table.
    std::atomic<uint64_t> lookup{0};
    // Beside it, for who has just looked a key up: of whose uses the owner need not hear, and until when
    // (UseSteps::silent).
    std::atomic<uint32_t> silent_uses{UINT32_MAX};
    std::atomic<int64_t> silent_until{INT64_MAX};
    ForeignReadSafety foreign_reads{};
    HashViewCache* hash_views = nullptr;  // boot-latched reader directory, away from owner writes
    ~ReadLocalStoreState() { delete hash_views_owner; }
};
static_assert(std::is_standard_layout_v<ReadLocalStoreState>);
static_assert(offsetof(ReadLocalStoreState, atomic) == 0);
// v1.0 offsets plus one cache line (AtomicPendingState's cancellation census): ordinary armed
// writes use the retire binding; structural/atomic writes additionally touch the lookup
// descriptor, pending witness and foreign-read filter. Which fields share a line is what is
// locked: each offset is v1.0's plus 64.
static_assert(sizeof(AtomicPendingState) % 64 == 1352 % 64);
static_assert(offsetof(ReadLocalStoreState, publication) == 1352 + 64);
static_assert(offsetof(ReadLocalStoreState, retire_sink) == 1360 + 64);
static_assert(offsetof(ReadLocalStoreState, resize_retirement) == 1400 + 64);
static_assert(offsetof(ReadLocalStoreState, pending_count) == 1408 + 64);
static_assert(offsetof(ReadLocalStoreState, lookup) == 1424 + 64);
static_assert(offsetof(ReadLocalStoreState, silent_until) / 64 ==
              offsetof(ReadLocalStoreState, lookup) / 64);
static_assert(offsetof(ReadLocalStoreState, foreign_reads) == 1472 + 64);
static_assert(offsetof(ReadLocalStoreState, hash_views_owner) == 1480);
static_assert(offsetof(ReadLocalStoreState, hash_views) == 1536 + sizeof(ForeignReadSafety));
static_assert(sizeof(ReadLocalStoreState) == 1536 + sizeof(ForeignReadSafety) + 64);

// Hash-field TTLs, defined in src/cmd/t_hash_ttl.cc. The store owns the ATTENTION (which keys carry
// field deadlines, and the bounded cycle that revisits them); the hash lane owns the reap itself,
// because only it knows the two hash representations. Returns true when no live field is left and
// the caller must delete the key; `reaped` counts fields removed.
bool hash_ttl_active_reap(FlatStore& store, KvObj* object, int64_t now_ms, uint32_t& reaped);

// Shard-owned keyspace. Command and maintenance paths run under shard ownership; boot,
// persistence replay and post-join cleanup access it without concurrent request execution.
// The table owns installed objects, MVCC entries retain displaced predecessors, and borrows
// or QSBR retirement can extend storage lifetime after logical removal. Foreign read-local
// callers use the capture API under their caller-provided QSBR lifetime, not owner lookup.
// Armed slot publication uses release stores paired with acquire loads; topology changes
// publish an immutable lookup descriptor. The owner must prepare snapshots/atomic capacity before
// those install passes. Allocation/admission can fail; retirement may wait for the sink,
// whereas ordinary lookup leaves expired objects resident if retirement has no capacity.
class FlatStore {
    friend class LocalBatch;

public:
    static constexpr uint64_t kPtrMask = kStorePointerMask;
    static constexpr uint64_t kTombBit = kPtrMask + 1;
    static constexpr int kLoadPct =
        table_rule::kLoadPct;  // one rule for every table (stepped_table.h)
    static constexpr uint32_t kMinCap = 64;

    // OLD slots examined per operation. Large enough that a rehash finishes well before the table
    // needs another, small enough that no single operation visibly stalls. Bounded per op is the
    // entire point.
    static constexpr uint32_t kRehashSlotsPerOp = table_rule::kSlotsPerWrite;

    // The stable logical charge is the rounded-up cost of a slot word
    // at target occupancy. Price the physical generation index, including
    // its transient resize copy, separately in resident_estimate().
    static_assert(kMinCap % FlushIndex::bits == 0);
    // Whether a table of `slots` is not too large for `keys`: a quarter of the load limit, half
    // of what a table has after it has grown. Below that it shrinks (maybe_start_shrink).
    static constexpr bool table_fits(uint64_t keys, uint64_t slots) {
        return keys * 400 > slots * kLoadPct;
    }
    static constexpr size_t kSlotOverheadPerKey =
        (100 * sizeof(uint64_t) + kLoadPct - 1) / kLoadPct;
    // One owner batch of random slot probes before advancing the tour.
    static constexpr uint32_t kSampleProbeAttempts = kGenthreadExBatchOps;

    // MaxmemoryOom: the limit has no room for it. Failed: the allocator had no memory for a table,
    // a deadline's filing, a namespace or the retirement of the value that is replaced.
    enum class InsertResult : uint8_t { Inserted, MaxmemoryOom, Failed };
    enum class OverwriteResult : uint8_t { Updated, NotPossible, MaxmemoryOom };
    enum class ReadLocalProbeResult : uint8_t { Hit, Missing, AtomicPending, Churn };

    // Non-owning probe result. Hit pointers require the caller's QSBR lifetime; the result
    // and state describe validation/fallback, not a transfer of the object's ownership.
    struct ReadLocalProbe {
        ReadLocalProbeResult result = ReadLocalProbeResult::Churn;
        const KvObj* object = nullptr;
        uint64_t state = 0;
    };

    // Stack-local result of the batch prefetch walk. `slot` identifies the exact word whose
    // acquire load produced `object`; execute must never dereference it, because doing so would
    // reload a concurrent replacement and defeat capture-at-prefetch. Rotation QSBR keeps both
    // pointers allocated until the fused pass returns. Keep this a trivial, uninitialized aggregate:
    // hot-path capture arrays assign every consumed entry, so default member stores would be waste.
    struct ReadLocalPrefetchCapture {
        ReadLocalProbeResult result;
        const uint64_t* slot;
        const KvObj* object;
        uint64_t state;
        uint64_t epoch;
    };

    // The pending bit has no writer-in-progress meaning. Readers may accept
    // a pending shard when their own cells are safe and unchanged.
    static constexpr uint64_t kReadLocalPendingBit = uint64_t{1} << 63;
    static constexpr uint64_t kReadLocalGenerationMask = kReadLocalPendingBit - 1;

    // Owner-scoped key exclusion, borrowing the store and hash until destruction. Opening
    // publishes the cell and epoch before mutation. Closing releases its matching reference.
    // Unarmed guards do nothing; moving transfers the closing duty without allocation.
    class ForeignReadKeyGuard {
    public:
        ForeignReadKeyGuard(FlatStore& store, uint64_t hash, bool active = true)
            : store_(active && store.read_local_enabled_ ? &store : nullptr), hash_(hash) {
            if (store_) store_->foreign_read_scope_open(hash_);
        }
        ~ForeignReadKeyGuard() {
            if (store_) store_->foreign_read_scope_close(hash_);
        }
        ForeignReadKeyGuard(const ForeignReadKeyGuard&) = delete;
        ForeignReadKeyGuard& operator=(const ForeignReadKeyGuard&) = delete;
        ForeignReadKeyGuard(ForeignReadKeyGuard&& other) noexcept
            : store_(other.store_), hash_(other.hash_) {
            other.store_ = nullptr;
        }
        ForeignReadKeyGuard& operator=(ForeignReadKeyGuard&&) = delete;

    private:
        FlatStore* store_ = nullptr;
        uint64_t hash_ = 0;
    };

    // Owner-scoped whole-shard exclusion for writes that cannot enumerate their keys.
    // Opening brackets filter poison publication; destruction closes the matching reference.
    // The store is borrowed; inactive/unarmed guards do nothing and moves transfer closure.
    class ForeignReadPoisonGuard {
    public:
        explicit ForeignReadPoisonGuard(FlatStore& store, bool active = true)
            : store_(active && store.read_local_enabled_ ? &store : nullptr) {
            if (store_) store_->foreign_read_poison_open();
        }
        ~ForeignReadPoisonGuard() {
            if (store_) store_->foreign_read_poison_close();
        }
        ForeignReadPoisonGuard(const ForeignReadPoisonGuard&) = delete;
        ForeignReadPoisonGuard& operator=(const ForeignReadPoisonGuard&) = delete;
        ForeignReadPoisonGuard(ForeignReadPoisonGuard&& other) noexcept : store_(other.store_) {
            other.store_ = nullptr;
        }
        ForeignReadPoisonGuard& operator=(ForeignReadPoisonGuard&&) = delete;

    private:
        FlatStore* store_ = nullptr;
    };

    // KvObj allocations use alloc_raw(), so probe that exact backend before any shard is built.
    // A platform/allocator that can only supply wider virtual addresses cannot safely use the
    // packed slot format and must be rejected at boot rather than losing pointer bits later.
    static bool pointer_encoding_supported() {
        constexpr size_t kProbeBytes = 64;
        void* probe = alloc_raw(kProbeBytes);
        if (!probe) return false;
        const bool fits = (reinterpret_cast<uint64_t>(probe) & ~kPtrMask) == 0;
        free_sized(probe, kProbeBytes);
        return fits;
    }

    explicit FlatStore(uint32_t initial_cap = 1024) {
        const uint32_t cap = round_pow2(initial_cap);
        if (!cap || !init_storesize()) throw std::bad_alloc();
        if (!alloc_table(0, cap)) {
            destroy_storesize();
            throw std::bad_alloc();
        }
#if TOMO_STRICT_BUILD
        // Boot-owned sidecar, transferred with the store on shard migration.
        if (!atomic_ensure_pending()) {
            destroy_storesize();
            std::free(tab_[0]);
            throw std::bad_alloc();
        }
#endif
    }
    ~FlatStore() {
        // At process teardown no reader survives. Collapse pending entries first so the ordinary
        // table destructor below remains the unique owner of each promoted winner.
        read_local_enabled_ =
            false;  // shutdown promotion/free is direct; no callback may outlive us
        atomic_promote_all_for_shutdown();
        expires_.clear();
        if (snapshot_new_tab_) std::free(snapshot_new_tab_);
        for (int t = 0; t < 2; t++)
            if (tab_[t]) {
                for (uint32_t i = 0; i < cap_[t]; i++)
                    if (KvObj* o = ptr_of(tab_[t][i])) kvobj_free(o);
                std::free(tab_[t]);
            }
        // Retired objects no longer appear in either table. They remain here only because an io
        // thread may still be handing their value bytes to the kernel.
        for (const Borrow& b : borrows_)
            if (b.retired) kvobj_free(b.retired);
        // No worker or snapshot can visit this shard after join.
        auto& state = *storesize_state();
        while (state.flush_post_count) kvobj_free(state.flush_post[--state.flush_post_count]);
        std::free(state.flush_post);
        while (auto* object = pop_destroy()) kvobj_free(object);
        destroy_storesize();
    }
    FlatStore(const FlatStore&) = delete;
    FlatStore& operator=(const FlatStore&) = delete;

    // Boot-only allocation, before persistence replay or any foreign probe can exist.
    bool prepare_read_local() {
        if (!ensure_read_local_store_state()) return false;
        // Persistence replay may leave a resize in flight before the lane is armed. Reserve
        // its completion record at boot as well as at every later resize admission.
        return prepare_resize_retirement();
    }

    // Enabled is boot-latched. The sink may be rebound only at a quiesced fused ownership handoff;
    // false keeps the old store path and every installed writer hook predicted cold.
    void configure_read_local(bool enabled, ReadLocalRetireSink sink) {
        if (enabled && (!sink.defer || !sink.block_cache)) std::abort();
        // Persistence loading finishes before the fused executor arms this store. Prepared atomic
        // records cannot be retroactively marked in their entry headers, so fail closed if that
        // boot invariant ever changes instead of publishing a false zero-pending state.
        if (enabled && atomic_pending_entries() != 0) std::abort();
        ReadLocalStoreState* state = read_local_store_state();
        if (enabled && !state) std::abort();
        if (state) state->retire_sink = sink;
        if (enabled && !read_local_enabled_) read_local_publish_topology();
        read_local_enabled_ = enabled;
        if (!enabled) return;
        if (open_use_ != kNoSteps) storesize_state()->uses.choose(cached_now_ms_, use_choice());
        publish_uses();
    }
    void rebind_read_local_retire_sink(ReadLocalRetireSink sink) {
        if (!read_local_enabled_ || !sink.defer || !sink.block_cache || slot_promises())
            std::abort();
        // Called only after the old owner has acknowledged an empty task/read/retire frontier and
        // before the new owner executes store work. Advance the table generation at that ownership
        // edge so a foreign copy cannot validate across two retire domains. Foreign probes never
        // read the sink; keeping the boot-latched enabled byte untouched avoids a true-to-true data
        // race at LB resume.
        read_local_store_state_required().retire_sink = sink;
        read_local_advance_generation();
    }
#include "flatstore_hashview.inc"

    bool read_local_enabled() const { return read_local_enabled_; }
    uint32_t reclaim_due() const {
        if (!pending_bytes_ && !retired_slots() && !spares_due()) return 0;
        const auto& state = *storesize_state();
        return uint32_t(std::min<uint64_t>(UINT32_MAX, uint64_t(pending_destruction()) +
                                                           state.flush_post_count +
                                                           reclaimable_slots() + spares_due()));
    }
    bool spares_due() const { return reader_owner_gap_[18]; }
    uint32_t pending_destruction() const {
        return storesize_state()->destroy_count.load(std::memory_order_relaxed);
    }
    uint32_t reclaim_batch(uint32_t limit, uint32_t& charged);
    bool reclaim_step() {
        uint32_t charged = 0;
        return reclaim_batch(1, charged);
    }
    // Free rows of unlinked objects and flushed slots until `need` bytes came back. True when any
    // did: what is left may be pinned by a reader.
    bool reclaim_bytes(uint64_t need) {
        const size_t before = charged_bytes(), target = before - std::min<size_t>(before, need);
        // Not the spare blocks, which the same step releases last: they are not charged.
        while (charged_bytes() > target && reclaim_due() > uint32_t{spares_due()} &&
               reclaim_step()) {
        }
        if (charged_bytes() == before) return false;
        memory_freed();  // before anybody uses the room: MemoryLease::published
        return true;
    }
    bool read_retirement_available(const KvObj* object = nullptr, bool header_only = false) const {
        if (!read_local_enabled_) return true;
        const auto& sink = read_local_store_state_required().retire_sink;
        if (!sink.available) return true;
        if (!sink.block_cache || !sink.block_cache->preflight ||
            (!object && !memory_limit_lifted()))
            return sink.available(sink.context);
        if (!object) return sink.block_cache->preflight(sink.context, 1, 1, true);
        size_t bytes = header_only ? kvobj_capacity(object) : retirement_footprint(object);
        uint32_t slots = 1;
        if (object->is_type(Type::Hash)) {
            const auto* view = hash_view_acquire(hash_key(object->key()));
            if (view && view->source == object) {
                if (bytes > SIZE_MAX - view->allocation) return false;
                bytes += view->allocation;
                ++slots;
            }
        }
        return sink.block_cache->preflight(sink.context, slots, bytes, memory_limit_lifted());
    }
    // A moved collection leaves its header behind, while the replacement
    // keeps the external allocation. Never invoke stream removal in preflight.
    static size_t retirement_footprint(const KvObj* o) {
        return (o->flags & KvObjFlags::OwnsExtern) ? kvobj_size(o) : kvobj_capacity(o);
    }
#ifdef TOMO_RL_CACHE_DEBUG
    // Debug builds only: lets Server assert that this store's sink still names its CURRENT owner.
    const ReadLocalRetireSink& read_local_retire_sink_debug() const {
        return read_local_store_state_required().retire_sink;
    }
#endif

    uint64_t read_local_state_acquire() const {
        return read_local_store_state_required().publication.load(std::memory_order_acquire);
    }
    static uint32_t read_local_pending(uint64_t state) {
        return (state & kReadLocalPendingBit) ? 1u : 0u;
    }
    static uint64_t read_local_generation(uint64_t state) {
        return state & kReadLocalGenerationMask;
    }
    // Wrap publishes this permanent fail-closed value rather than an equal "stable" generation.
    static bool read_local_generation_poisoned(uint64_t state) {
        return read_local_generation(state) == kReadLocalGenerationMask;
    }
    static bool read_local_state_eligible(uint64_t state) {
        return !read_local_generation_poisoned(state);
    }
    static bool read_local_generation_equal(uint64_t first, uint64_t second) {
        return read_local_generation(first) == read_local_generation(second);
    }

    bool foreign_read_key_unsafe(uint64_t state, uint64_t hash) const {
        // Pending is also the cheap empty-filter hint. It stays latched if filter bookkeeping ever
        // permanently poisons, so short-circuiting here cannot turn that fail-closed state into a
        // false negative after the last enumerable entry drains.
        if (!read_local_pending(state)) return false;
        return read_local_store_state_required().foreign_reads.might_contain(hash);
    }
    bool foreign_read_key_unsafe(uint64_t hash) const {
        const uint64_t state = read_local_state_acquire();
        return foreign_read_key_unsafe(state, hash);
    }
    // Multi-key window validator. Load it only for a key whose shard word carries the pending bit,
    // and only to compare against a later load of the same cell. Called only on the armed lane.
    uint64_t foreign_read_cell_epoch(uint64_t hash) const {
        return read_local_store_state_required().foreign_reads.cell_epoch(hash);
    }
    static uint32_t foreign_read_filter_index(uint64_t hash) {
        return ForeignReadSafety::cell_index(hash);
    }
    static uint32_t foreign_read_filter_fingerprint(uint64_t hash) {
        return ForeignReadSafety::fingerprint(hash);
    }
    uint64_t foreign_read_unsafe_refs() const {
        const ReadLocalStoreState* state = read_local_store_state();
        return state ? state->foreign_reads.unsafe_total_refs() : 0;
    }
    uint64_t foreign_read_occupied_cells() const {
        const ReadLocalStoreState* state = read_local_store_state();
        return state ? state->foreign_reads.occupied_cells() : 0;
    }
    uint64_t foreign_read_wildcard_cells() const {
        const ReadLocalStoreState* state = read_local_store_state();
        return state ? state->foreign_reads.wildcard_cells() : 0;
    }
    uint64_t foreign_read_saturated_cells() const {
        const ReadLocalStoreState* state = read_local_store_state();
        return state ? state->foreign_reads.saturated_cells() : 0;
    }
    bool foreign_read_poisoned() const {
        const ReadLocalStoreState* state = read_local_store_state();
        return state && state->foreign_reads.poison_refs() != 0;
    }
    [[nodiscard]] ForeignReadKeyGuard foreign_read_key_guard(uint64_t hash) {
        return ForeignReadKeyGuard(*this, hash);
    }
    [[nodiscard]] ForeignReadPoisonGuard foreign_read_poison_guard(bool active = true) {
        return ForeignReadPoisonGuard(*this, active);
    }

    // Same-owner group/script paths retain their enumerated hashes through finish. Duplicate
    // occurrences are intentional and must be closed symmetrically.
    template <typename HashAt>
    void foreign_read_scope_open_span(uint32_t count, HashAt&& hash_at) {
        if (!read_local_enabled_) return;
        ReadLocalStoreState& state = read_local_store_state_required();
        state.foreign_reads.add_span(count, std::forward<HashAt>(hash_at));
        foreign_read_pending_witness_open(state);
    }

    template <typename HashAt>
    void foreign_read_scope_close_span(uint32_t count, HashAt&& hash_at) {
        if (!read_local_enabled_) return;
        ReadLocalStoreState& state = read_local_store_state_required();
        state.foreign_reads.close_span(count, std::forward<HashAt>(hash_at));
        foreign_read_pending_witness_close(state);
    }

    void foreign_read_scope_open(uint64_t hash) {
        foreign_read_scope_open_span(1, [&](uint32_t) { return hash; });
    }

    void foreign_read_scope_close(uint64_t hash) {
        foreign_read_scope_close_span(1, [&](uint32_t) { return hash; });
    }

    // An enumerator that cannot name every key publishes a whole-shard wildcard. The caller must
    // retain and close this scope after declining or completing the write.
    void foreign_read_unenumerable_open() {
        if (read_local_enabled_) foreign_read_poison_open();
    }
    void foreign_read_unenumerable_close() {
        if (read_local_enabled_) foreign_read_poison_close();
    }

    enum class ReadLocalCheck : uint8_t { Safe, Pending, Changed };

    // One sample per occurrence, all before any slot loads. If W was
    // clear the next first publication changes its generation, even if
    // every cell has cleared again before our final load.
    ReadLocalCheck read_local_sample(uint64_t hash, uint64_t& state, uint64_t& epoch) const {
        state = epoch = 0;
        if (__builtin_expect(!read_local_enabled_, false)) return ReadLocalCheck::Changed;
        state = read_local_state_acquire();
        if (!read_local_state_eligible(state)) return ReadLocalCheck::Changed;
        if (read_local_pending(state)) {
            epoch = foreign_read_cell_epoch(hash);
            if (epoch == UINT64_MAX) return ReadLocalCheck::Changed;
            if (foreign_read_key_unsafe(state, hash)) return ReadLocalCheck::Pending;
        }
        return ReadLocalCheck::Safe;
    }

    // The second collection follows the last private copy. On x86 TSO
    // acquire loads and the compiler fences delimit the common interval.
    [[gnu::always_inline]] ReadLocalCheck read_local_validate(uint64_t hash, uint64_t state,
                                                              uint64_t epoch) const {
        std::atomic_signal_fence(std::memory_order_acq_rel);
        const uint64_t after = read_local_state_acquire();
        if (!read_local_pending(state)) {
            if (state == after) return ReadLocalCheck::Safe;
            if (foreign_read_key_unsafe(after, hash)) return ReadLocalCheck::Pending;
        } else {
            if (foreign_read_key_unsafe(state, hash)) return ReadLocalCheck::Pending;
            if (foreign_read_cell_epoch(hash) == epoch && read_local_generation_equal(state, after))
                return ReadLocalCheck::Safe;
        }
        return ReadLocalCheck::Changed;
    }

    void read_local_prefetch(uint64_t hash) const {
        if (__builtin_expect(!read_local_enabled_, false)) return;
        ReadLocalTopology topology;
        if (!read_local_snapshot_topology(topology)) return;
        for (const ReadLocalTable& table : topology.tables) {
            if (!table.slots) continue;
            const uint32_t slot = static_cast<uint32_t>(mix64(hash)) & table.mask;
            __builtin_prefetch(table.slots + slot, 0, 1);
        }
    }

#ifdef TOMO_PROBEADAPTER_TEST
    inline static void (*test_read_local_capture_entered)(const FlatStore&) = nullptr;
#endif
#if defined(TOMO_CORE_CONCURRENCY_TEST) || defined(TOMO_PROBEADAPTER_TEST)
    inline static void (*test_read_local_captured)(const FlatStore&) = nullptr;
#endif

    // The caller owns a foreign-read scope and an open sample. No acceptance here.
    // A migrating owner inserts in the destination before removing the
    // source. Probing the source first cannot miss that move. Replacements
    // which withdraw first are covered by the key's publication.
    ReadLocalPrefetchCapture read_local_capture_slot(uint64_t hash, Slice key, uint64_t state,
                                                     uint64_t epoch) const {
#ifdef TOMO_PROBEADAPTER_TEST
        if (test_read_local_capture_entered) test_read_local_capture_entered(*this);
#endif
        ReadLocalTopology topology;
        if (!read_local_snapshot_topology(topology))
            return {ReadLocalProbeResult::Churn, nullptr, nullptr, state, epoch};
        const uint64_t* slot = nullptr;
        const KvObj* object = nullptr;
        if (topology.tables[1].slots)
            object = read_local_capture_in(topology.tables[1], hash, key, slot);
        if (!object) object = read_local_capture_in(topology.tables[0], hash, key, slot);
#if TOMO_STRICT_BUILD
        if (object && strict_local_ttl_refused(object))
            return {ReadLocalProbeResult::AtomicPending, nullptr, nullptr, state, epoch};
#endif
#if defined(TOMO_CORE_CONCURRENCY_TEST) || defined(TOMO_PROBEADAPTER_TEST)
        if (test_read_local_captured) test_read_local_captured(*this);
#endif
        if (object) read_local_prefetch_object(object);
        return {object ? ReadLocalProbeResult::Hit : ReadLocalProbeResult::Missing, slot, object,
                state, epoch};
    }

    ReadLocalPrefetchCapture read_local_prefetch_capture(uint64_t hash, Slice key) const {
        uint64_t state, epoch;
        const auto check = read_local_sample(hash, state, epoch);
        if (check != ReadLocalCheck::Safe) {
#ifdef TOMO_PROBEADAPTER_TEST
            if (test_read_local_capture_entered) test_read_local_capture_entered(*this);
#endif
            return {check == ReadLocalCheck::Pending ? ReadLocalProbeResult::AtomicPending
                                                     : ReadLocalProbeResult::Churn,
                    nullptr, nullptr, state, epoch};
        }
        std::atomic_signal_fence(std::memory_order_acq_rel);
        return read_local_capture_slot(hash, key, state, epoch);
    }

    // Standalone single-key test adapter. Production closes only after copying.
    ReadLocalProbe read_local_probe(uint64_t hash, Slice key) const {
        const auto c = read_local_prefetch_capture(hash, key);
        if (c.result == ReadLocalProbeResult::Hit || c.result == ReadLocalProbeResult::Missing) {
            auto check = read_local_validate(hash, c.state, c.epoch);
            if (check != ReadLocalCheck::Safe)
                return {check == ReadLocalCheck::Pending ? ReadLocalProbeResult::AtomicPending
                                                         : ReadLocalProbeResult::Churn,
                        nullptr, read_local_state_acquire()};
        }
        return {c.result, c.object, c.state};
    }
    bool rehashing() const { return tab_[1] != nullptr; }
    // Owner-only observation: DEBUG REHASH-STATE runs on shard 0's owner, so these real
    // migration counters need neither cross-thread sampling nor new per-step instrumentation.
    struct RehashProgress {
        uint32_t current_capacity, old_capacity, cursor, old_live;
    };
    RehashProgress rehash_progress() const { return {cap_[0], cap_[1], rehash_pos_, live_[1]}; }
    uint32_t size() const { return live_[0] + live_[1] - retired_slots(); }
    uint64_t capacity() const { return static_cast<uint64_t>(cap_[0]) + cap_[1]; }
    size_t object_bytes() const { return obj_bytes_ + atomic_version_bytes_; }
    uint32_t expire_count() const { return expires_.visible(); }
    size_t calendar_bytes() const {
        return expires_.memory_bytes() + field_expires_.memory_bytes();
    }
    const StoreSizeState& calendar_stats() const { return *storesize_state(); }
    // Cold batch-boundary publication. No key/TTL mutation publishes counters.
    [[gnu::noinline, gnu::cold]] bool init_storesize();
    [[gnu::noinline]] void publish_keyspace_sample() const noexcept;
    bool published_field_ttl_attention() const noexcept;
    KeyspaceStats published_keyspace(uint8_t physical = 0) const noexcept;
    uint64_t published_database_counts(uint8_t physical) const;
    // STRICT11INFO: one database's (namespace's) physical key count on this owner, exact at every
    // owner instant (storesize_replace keeps the owner rows; size() in the one-database image).
    // Owner thread only. The strict census's counter path (atomic_census_records) starts from it.
    uint32_t owner_database_keys(uint8_t physical) const;
    // ---- keys indexed per database (db_index.h, docs/design/tables-and-collections.md), several databases only ----
    // The keys of one database here. The single-database image needs no call for them.
    uint32_t database_keys(uint8_t physical) const {
        if constexpr (kSingleDatabase)
            return size();
        else
            return owner_database_keys(physical);
    }
    // The index of one database here, or null: the database has no key in this shard, or it is
    // dense, or an allocation failed. storesize_replace keeps it together with the exact count,
    // storesize_clear sets it aside.
    DbIndex* database_index(uint8_t physical) const;
    // A database is dense while the table would keep its size for this database alone. A walk
    // through the table then costs it no more than the table's own policy allows a walk to cost,
    // and its keys, usually the only ones, need not pay for being entered in an index.
    bool dense_database(uint32_t keys) const { return table_fits(keys, cap_[0]); }
    // How a database that is not dense any more gets its index. Who makes it sparse pays:
    // - A table that grows moves every key it has, and the moves enter those of sparse databases
    //   (index_tables, index_moved, index_source_gone). A copy shows it slot by slot (index_copied).
    // - A key that leaves a sparse database goes on with a pass over the slots, by one line of
    //   words. That is more than the 400 / kLoadPct slots per key at which a database becomes
    //   sparse, so the pass ends before the keys do: a database without a complete index has at
    //   least kLoadPct / 400 - 1 / 8 = 1/20 as many keys as the table has slots
    //   (docs/design/tables-and-collections.md).
    // - A walk through the table repairs what is left, after an allocation that failed.
    void index_key(const KvObj* object, bool created, int t, uint32_t slot);
    void index_moved(uint64_t hash, const KvObj* object, uint32_t slot);
    [[gnu::noinline]] void index_tables(uint32_t cap, bool by_copy);
    [[gnu::noinline]] void index_copied(uint32_t from, uint32_t end);
    [[gnu::noinline]] void index_copy_done();
    [[gnu::noinline]] void index_source_gone();
    [[gnu::noinline]] void see_slots(uint8_t physical, uint64_t slots,
                                     const KvObj* leaving = nullptr);
    static_assert(kRehashSlotsPerOp * kLoadPct > 400);
    void release_index_leaf();
    // The index of a flushed database leads the reclaim to its keys, and loses each as it goes.
    const DbIndex* flushed_index() const;
    KvObj* find_detached(uint8_t database, uint32_t position, int& t, uint32_t& slot) const;
    [[gnu::noinline]] void flushed_key_gone(const KvObj* object);
    size_t database_index_bytes() const;
    // Whether a FLUSH of this database (-1: all) removes a key here. A shard holding only other
    // databases is no change for the save schedule, as on Redis, which counts removed keys.
    bool flush_removes(int physical) const {
        return (physical < 0 ? size() : owner_database_keys(static_cast<uint8_t>(physical))) != 0;
    }
    [[gnu::noinline]] void publish_database_counts() const noexcept;
    // Hashes in this shard carrying at least one field deadline. THE gate for the whole hash-field
    // TTL feature: a shard that has never seen HEXPIRE reads zero here and every hash command pays
    // one predicted-false test, with all field-TTL machinery out of line behind it.
    uint32_t field_expire_count() const { return field_ttl_gate_; }
    bool reserve_field_ttl(uint64_t h, Slice key, int64_t at) {
        if (!field_expires_.insert(h, key, at, cached_now_ms_)) return false;
        refresh_field_ttl_gate();
        return true;
    }
    // On command paths the first field is preflighted. Refiling an existing
    // hash after a field update, HPERSIST or a reap needs no allocation.
    void note_field_ttl(uint64_t h, const KvObj* object) {
        const int64_t at = field_deadline(object);
        if (at < 0) {
            untrack_fields(h, object->key());
        } else if (!reserve_field_ttl(h, object->key(), at)) {
            field_ttl_index_incomplete_ = true;
            refresh_field_ttl_gate();
        }
    }
    // Every key with this hash. It visits the full collision run, including both
    // sides of an incremental move.
    template <class Fn>
    void for_each_of_hash(uint64_t h, Fn&& fn) const {
        for (int t : {0, 1}) {
            if (!tab_[t]) continue;
            for (uint32_t i = slot_start(t, h); tab_[t][i]; i = (i + 1) & mask_[t]) {
                auto* o = visible_ptr(t, i, tab_[t][i]);
                if (o && hash_key(o->key()) == h) fn(o);
            }
        }
    }
    // Command paths already know the object.
    void note_field_ttl(uint64_t h) {
        for_each_of_hash(h, [&](const KvObj* o) { note_field_ttl(h, o); });
    }
    // A positive count means a hash field was collected on an access path,
    // not merely filtered out of a reply. INFO reports it as expired_hash_fields.
    void note_field_expired(uint32_t n) { field_expired_ += n; }
    // Re-arms type-specific attention for an imported image, including atomic COPY/RENAME APPLY.
    // The type guard keeps hash-field machinery behind the hash-only branch.
    void note_loaded_object(uint64_t h, const KvObj* o) {
        if (static_cast<Type>(o->type) == Type::String) return;
        // Imported images (COPY/RESTORE/*STORE/RENAME) create collections
        // without going through their native push handlers. Signal here, at
        // installation, so wake coverage follows the type rather than a list
        // of commands. Native pushes already signal behind their waiter gate.
        if (static_cast<Type>(o->type) == Type::List || static_cast<Type>(o->type) == Type::Zset ||
            static_cast<Type>(o->type) == Type::Stream) {
            if (blocking_key_created) blocking_key_created(this, o->key());
            return;
        }
        if (static_cast<Type>(o->type) != Type::Hash) return;
        if (static_cast<Enc>(o->enc) == Enc::Compact) return;
        if (static_cast<const HashVal*>(o->external_ptr())->ttls) note_field_ttl(h, o);
    }
    void bind_aof(AofManager* manager, int32_t sid, uint32_t next_sequence) {
        aof_.init(manager, sid, next_sequence);
    }
    AofProducer& aof() { return aof_; }
    const AofProducer& aof() const { return aof_; }
    // AOF group fragments describe the private candidate installed by this owner before its
    // cross-shard visibility ticket is published. Logical find() must hide that candidate; this
    // owner-only tap intentionally reads the newest physical representation instead.
    KvObj* aof_physical(uint64_t hash, Slice key) const {
        if (KvObj* object = find_in(0, hash, key)) return object;
        return rehashing() ? find_in(1, hash, key) : nullptr;
    }
    size_t accounted_payload_bytes(ViewCharge charge = ViewCharge::Physical) const {
        // Owner only. Displaced wire loans belong to pending_bytes_ until
        // unborrow drops the last ref. The resident estimate already includes
        // them. Recycled blocks leave their pool counters on acquisition.
        size_t total = 0;
        if (__builtin_add_overflow(total, obj_bytes_, &total) ||
            __builtin_add_overflow(total, atomic_version_bytes_, &total) ||
            __builtin_add_overflow(total, pending_bytes_, &total))
            return SIZE_MAX;
        if (atomic_pending_ &&
            (__builtin_add_overflow(total, storesize_state()->metadata_bytes, &total) ||
             __builtin_add_overflow(total, atomic_pending_->cached_entry_bytes, &total) ||
             __builtin_add_overflow(total, atomic_pending_->cached_value_bytes, &total)))
            return SIZE_MAX;
        if (__builtin_add_overflow(total, hash_view_charge(charge), &total) ||
            __builtin_add_overflow(total, calendar_bytes(), &total))
            return SIZE_MAX;
        // Delayed destruction is still physical debt. Do not pick
        // unrelated victims for room that queued work alone will return.
        if (charge == ViewCharge::AfterGrace) total -= storesize_state()->destroy_bytes;
        return total;
    }

    size_t accounted_bytes(ViewCharge charge = ViewCharge::Physical) const {
        const size_t slots = size_t(live_[0] + live_[1]) * kSlotOverheadPerKey;
        size_t total;
        return __builtin_add_overflow(accounted_payload_bytes(charge), slots, &total) ? SIZE_MAX
                                                                                      : total;
    }

    // What the keys hold already that a write is about to replace: none of it can be evicted for
    // that write.
    struct HeldKeys {
        size_t bytes = 0;
        uint32_t keys = 0, deadlines = 0;
        void add(const KvObj* object) {
            if (!object) return;
            bytes += kvobj_charged_size(object);
            ++keys;
            deadlines += object->expire_at_ms() >= 0;
        }
    };

    // What counts against `maxmemory`: the data, what replies and local readers still hold of it,
    // its views and deadlines. Not what only waits for cleanup, the versions that a multi-key
    // write or a transaction displaced and their records: the values that took their place count.
    // And not the blocks that the atomic half keeps for reuse, which only take what nobody needs
    // (limit_spares).
    size_t charged_bytes(ViewCharge charge = ViewCharge::Physical) const {
        size_t total = size_t(live_[0] + live_[1]) * kSlotOverheadPerKey;
        if (__builtin_add_overflow(total, obj_bytes_, &total) ||
            __builtin_add_overflow(total, pending_bytes_, &total) ||
            __builtin_add_overflow(total, hash_view_charge(charge), &total) ||
            __builtin_add_overflow(total, calendar_bytes(), &total))
            return SIZE_MAX;
        if (charge == ViewCharge::AfterGrace) total -= storesize_state()->destroy_bytes;
        return total;
    }
    size_t spare_bytes() const {
        return atomic_pending_
                   ? atomic_pending_->cached_entry_bytes + atomic_pending_->cached_value_bytes
                   : 0;
    }
    // The owner's turn under a memory limit: each of the two pools of spare blocks may take `room`,
    // this store's part of what the server has free. True when there is more to give back: one
    // call frees at most a block of each size, so the turns that follow go on with it.
    bool limit_spares(size_t room) {
        storesize_state()->spare_room = room;
        if (spares_above(room)) atomic_trim_spares(room);
        return spares_above(room);
    }
    bool spares_above(size_t room) const {
        return atomic_pending_ && std::max(atomic_pending_->cached_entry_bytes,
                                           atomic_pending_->cached_value_bytes) > room;
    }

// ==== epoch-MVCC atomics (see src/store/flatstore_atomic.inc) ====
#include "flatstore_atomic.inc"

    enum class SnapshotWriteResult : uint8_t { Ready, Pending, Error };
    enum class EraseEvent : uint8_t { Del, Evicted, None };

    // Phase 1 of the cut barrier.  Existing incremental rehashing is completed in its ordinary
    // bounded steps; only then is a fresh post-cut table allocated. While prepared, admission can
    // rebuild the current table and enlarge the unpublished destination independently.
    // Mark needs no table or retirement allocation at the epoch boundary.
    SnapshotWriteResult snapshot_prepare(uint64_t epoch, int64_t cut_ms) {
        if (snapshot_active_) return SnapshotWriteResult::Error;
        if (rehashing()) {
            rehash_step();
            return SnapshotWriteResult::Pending;
        }
        if (snapshot_prepared_) return SnapshotWriteResult::Ready;
        if (read_local_enabled_ && !prepare_resize_retirement()) return SnapshotWriteResult::Error;
        // A completed snapshot leaves its fresh table installed. Doubling cap_[0] on every
        // cut therefore grows an idle store forever. Reserve twice the ordinary live-set
        // capacity instead, bounded above by twice cap_[0]. Do not shrink here: until Mark,
        // prepared inserts (including atomic reservations) may still fill the current table.
        // Keeping at least cap_[0] makes their admission bound safe for the merge.
        uint64_t sized = kMinCap;
        while ((static_cast<uint64_t>(live_[0]) + 1) * 100 >= sized * kLoadPct) sized *= 2;
        uint64_t wanted = std::max<uint64_t>(cap_[0], std::min<uint64_t>(sized, cap_[0]) * 2);
        if (wanted > UINT32_MAX) return SnapshotWriteResult::Error;
        const uint32_t cap = round_pow2(static_cast<uint32_t>(wanted));
        if (!cap) return SnapshotWriteResult::Error;
        auto* fresh = allocate_table(cap, flush_index(2));
        if (!fresh) return SnapshotWriteResult::Error;
        snapshot_new_tab_ = fresh;
        snapshot_new_cap_ = cap;
        snapshot_epoch_ = epoch;
        snapshot_cut_ms_ = cut_ms;
        snapshot_prepared_ = true;
        return SnapshotWriteResult::Ready;
    }

    // Phase 2 of the cut barrier: no owner is executing an operation while these swaps run.  The
    // old table becomes the immutable-layout snapshot table (values may change only after their
    // pre-image has been serialized), and all new keys land in the fresh current table.
    bool snapshot_mark(int32_t shard_id, int64_t cut_ms) {
        if (__builtin_expect(read_local_enabled_, false))
            return snapshot_mark_read_local(shard_id, cut_ms);
        if (!snapshot_prepared_ || snapshot_active_ || rehashing()) return false;
        install_flush_index(flush_index(2), snapshot_new_cap_);
        tab_[1] = tab_[0];
        cap_[1] = cap_[0];
        mask_[1] = mask_[0];
        live_[1] = live_[0];
        tombs_[1] = tombs_[0];
        tab_[0] = snapshot_new_tab_;
        cap_[0] = snapshot_new_cap_;
        mask_[0] = cap_[0] - 1;
        live_[0] = tombs_[0] = 0;
        snapshot_new_tab_ = nullptr;
        snapshot_new_cap_ = 0;
        snapshot_prepared_ = false;
        rehash_pos_ = 0;
        snapshot_active_ = true;
        snapshot_shard_id_ = shard_id;
        snapshot_cut_ms_ = cut_ms;
        snapshot_pos_ = 0;
        snapshot_sequence_ = 0;
        snapshot_failed_ = false;
        snapshot_finished_ = false;
        snapshot_build_ = make_snapshot_chunk(SnapshotFrameBegin);
        snapshot_ready_.clear();
        snapshot_record_ = {};
        return snapshot_build_ != nullptr;
    }

    bool snapshot_active() const { return snapshot_active_; }
    bool snapshot_failed() const { return snapshot_failed_; }

    uint64_t snapshot_preimages() const { return snapshot_preimages_; }

    // Owner write gate: a slot behind the traversal cursor is already dumped. A slot ahead
    // is serialized first (the pre-image) and marked with kTombBit; traversal clears the mark and
    // skips the post-cut value. Pending keeps the caller from mutating that object yet: the
    // pre-image is long, and goes on in the next calls. It never means that the file writer is slow
    // (snapshot_preimage).
    SnapshotWriteResult snapshot_prepare_write(uint64_t h, Slice key) {
#if TOMO_STRICT_BUILD
        strict_mark_key(h);
#endif
        if (__builtin_expect(read_local_enabled_, false))
            return snapshot_prepare_write_read_local(h, key);
        if (!snapshot_active_) return SnapshotWriteResult::Ready;
        if (snapshot_failed_) return SnapshotWriteResult::Error;
        if (find_in(0, h, key)) return capture_room();  // born/moved after the cut
        uint32_t slot = 0;
        KvObj* object = find_slot_in(1, h, key, slot);
        if (!object || slot < snapshot_pos_ || (tab_[1][slot] & kTombBit)) return capture_room();
        if (deadline_elapsed(h, object, snapshot_cut_ms_)) {
            tab_[1][slot] |= kTombBit;  // absent at the cut; traversal must skip it
            return capture_room();
        }
        const auto taken = snapshot_preimage(object, slot);
        return taken == SnapshotWriteResult::Ready ? capture_room() : taken;
    }

    // The capture is in the middle of this key's value: its record holds a place there from one step to the
    // next, a node or a slot.
    bool snapshot_in_record(Slice key) const {
        return snapshot_record_.active && snapshot_record_.value.object->key().key_eq(key);
    }
    // Whoever would move the elements of that value to other places waits for the record, writer or not.
    SnapshotWriteResult snapshot_leave_value(Slice key) {
        uint32_t budget = kSnapshotChunkBytes;
        return snapshot_in_record(key) ? snapshot_await_record(budget) : SnapshotWriteResult::Ready;
    }
    // Eviction and expiry during a capture take what the capture is done with, as the write gate
    // does: a key born after the cut, one behind the cursor, one whose pre-image was taken, one
    // that had lapsed at the cut. Every other key follows as the cursor moves on.
    bool capture_done_with(uint64_t h, Slice key) const {
        if (!snapshot_active_ || find_in(0, h, key)) return true;
        uint32_t slot = 0;
        const KvObj* object = find_slot_in(1, h, key, slot);
        return !object || slot < snapshot_pos_ || (tab_[1][slot] & kTombBit) ||
               deadline_elapsed(h, object, snapshot_cut_ms_);
    }
    // How much of `bytes` that is: the slots are in hash order, so the part of the frozen table
    // behind the cursor holds that part of its keys, and they are taken to be of average size.
    // None before it has moved, or the keys written since the cut would be all there is to evict.
    size_t capture_share(size_t bytes) const {
        const uint64_t keys = uint64_t(live_[0]) + live_[1];
        if (!snapshot_active_ || !keys || !cap_[1]) return bytes;
        if (!snapshot_pos_) return 0;
        const uint64_t done =
            live_[0] + uint64_t(live_[1]) * std::min(snapshot_pos_, cap_[1]) / cap_[1];
        return static_cast<size_t>(static_cast<unsigned __int128>(bytes) * done / keys);
    }
    // Deadlines that come up for keys ahead of the cursor wait by the part of the frozen table
    // that their key is in (ExpireIndex::park). `capture_passed`: the parts behind the cursor.
    unsigned capture_part(uint64_t h, Slice key) const {
        uint32_t slot = 0;
        (void)find_slot_in(1, h, key, slot);
        return slot / (cap_[1] / ExpireIndex::parts);
    }
    uint64_t capture_passed() const {
        if (!snapshot_active_) return UINT64_MAX;
        const unsigned part = snapshot_pos_ / (cap_[1] / ExpireIndex::parts);
        return part < ExpireIndex::parts ? (uint64_t{1} << part) - 1 : UINT64_MAX;
    }
    void unpark_deadlines(uint64_t parts) {
        expires_.unpark(parts);
        field_expires_.unpark(parts);
    }
    // The write gate lets a write go once its own key is free. At the memory limit it also needs
    // keys that may be evicted for it. While the capture is done with none, or a search found that
    // none of those is left, the write waits, as it does for a pre-image; the capture moves on
    // without it. A write that is larger than what may go at the moment is not refused for it:
    // the server lends it the room and evicts when the capture has moved on. So a store is above
    // its limit by one write per step of the capture at most.
    SnapshotWriteResult capture_room() const {
        if (!maxmemory_enabled_ || never_refused() || charged_bytes() < maxmemory_limit_ ||
            snapshot_pos_ >= cap_[1] || !has_evictable())
            return SnapshotWriteResult::Ready;
        const auto& state = *storesize_state();
        if (state.lease.budget && state.lease.budget->free_bytes())
            return SnapshotWriteResult::Ready;
        return snapshot_pos_ != state.capture_spent && evictable_bytes({})
                   ? SnapshotWriteResult::Ready
                   : SnapshotWriteResult::Pending;
    }
    // The old value of a key that is about to change goes into the shard's line of frames, behind the
    // record that is under way: a shard's section is one sequence of bytes. The scan stops while a
    // frame of its own waits for the file writer. A record that a write waits for does not: its frames
    // pile up in the line, charged to the budget of the image, and when that is used up the owner takes
    // no new command (storage_io.h). So a write waits for this owner's own work only. One call does no
    // more than a frame's worth of it. What is left goes on in the next passes, beside other work.
    SnapshotWriteResult snapshot_preimage(const KvObj* object, uint32_t slot) {
        uint32_t budget = kSnapshotChunkBytes;
        if (snapshot_record_.active) {
            const auto result = snapshot_await_record(budget);
            if (result != SnapshotWriteResult::Ready) return result;
            // It can have been this very object.
            if (slot < snapshot_pos_ || (tab_[1][slot] & kTombBit))
                return SnapshotWriteResult::Ready;
        }
        if (!snapshot_start_record(object, slot, true)) return SnapshotWriteResult::Error;
        snapshot_preimages_++;  // counts pre-images started by writes ahead of traversal
        return snapshot_await_record(budget);
    }
    // For whoever waits for the record under way: a part of it.
    SnapshotWriteResult snapshot_await_record(uint32_t& budget) {
        snapshot_record_.awaited = true;
        snapshot_progress_record(budget);
        if (snapshot_failed_) return SnapshotWriteResult::Error;
        return snapshot_record_.active ? SnapshotWriteResult::Pending : SnapshotWriteResult::Ready;
    }
    // A write waits for the record under way.
    bool snapshot_awaited() const { return snapshot_record_.awaited; }
    // The scan has a frame that the file writer has not taken, and goes on when it has.
    bool snapshot_paused() const { return !snapshot_ready_.empty() && !snapshot_record_.awaited; }
    storage::Line<SnapshotChunk>& snapshot_line() { return snapshot_ready_; }

    // CPU work on the owner, bounded by both bytes and examined slots.  It never writes a file.
    uint32_t snapshot_progress(uint32_t byte_budget, uint32_t slot_budget) {
        if (__builtin_expect(read_local_enabled_, false))
            return snapshot_progress_read_local(byte_budget, slot_budget);
        if (!snapshot_active_ || snapshot_failed_ || snapshot_paused()) return 0;
        uint32_t work = 0;
        while (byte_budget && !snapshot_paused() && !snapshot_failed_) {
            if (snapshot_record_.active) {
                const uint32_t before = byte_budget;
                snapshot_progress_record(byte_budget);
                work += before - byte_budget;
                if (snapshot_record_.active || !snapshot_ready_.empty()) break;
                continue;
            }
            if (snapshot_pos_ >= cap_[1]) {
                snapshot_finish_stream();
                break;
            }
            if (!slot_budget) break;
            const uint32_t slot = snapshot_pos_;
            const uint64_t word = tab_[1][slot];
            KvObj* object = snapshot_ptr(slot, word);
            slot_budget--;
            work++;
            if (!object) {
                snapshot_pos_++;
                continue;
            }
            if (word & kTombBit) {
                tab_[1][slot] = word & ~kTombBit;
                snapshot_pos_++;
                continue;
            }
            if (deadline_elapsed(hash_key(object->key()), object, snapshot_cut_ms_)) {
                snapshot_pos_++;
                continue;
            }
            if (!snapshot_start_record(object, slot, false)) break;
        }
        return work;
    }

    std::unique_ptr<SnapshotChunk> snapshot_take_chunk() { return snapshot_ready_.pop(); }

    void snapshot_handoff_complete() {
        if (!snapshot_finished_) return;
        snapshot_active_ = false;
        unpark_deadlines(UINT64_MAX);
        if (retired_slots()) storesize_state()->frozen_before_flush = false;
        snapshot_shard_id_ = -1;
        snapshot_build_.reset();
        snapshot_ready_.clear();
        snapshot_record_ = {};
        // tab_[1] becomes an ordinary old table. Subsequent operations merge it with the bounded
        // rehash step; successful post-cut inserts are capacity-gated so the destination
        // can hold the complete logical set.
    }

    void snapshot_cancel() {
        flush_index(2) = {};
        if (snapshot_new_tab_) std::free(snapshot_new_tab_);
        snapshot_new_tab_ = nullptr;
        snapshot_new_cap_ = 0;
        snapshot_prepared_ = false;
        snapshot_active_ = false;
        unpark_deadlines(UINT64_MAX);
        if (retired_slots()) storesize_state()->frozen_before_flush = false;
        snapshot_failed_ = false;
        snapshot_finished_ = false;
        snapshot_build_.reset();
        snapshot_ready_.clear();
        snapshot_record_ = {};
        snapshot_shard_id_ = -1;
        // Any pre-image marks still live in tab_[1] are harmless to normal lookup and are cleared
        // as the ordinary rehash moves those slot words back through make_word().
    }

    // What a migration of this shard would cost the NEW domain to re-pull through the fabric. Not a
    // copy cost — nothing is copied — but an L3 domain is filled by access, so a shard that moves
    // has to be read back in on the other side.
    size_t resident_estimate() const {
        return static_cast<size_t>((static_cast<uint64_t>(cap_[0]) + cap_[1]) * sizeof(uint64_t)) +
               flush_index(0).bytes() + flush_index(1).bytes() + copy_bytes() +
               (kSingleDatabase ? 0 : database_index_bytes()) + accounted_payload_bytes();
    }

    // The owner settles the resident charge when an in-place mutation ends.
    // A single SET can use its queued argument as the complete staged
    // image. Only a winning decision may copy it into this owner's storage.
    // No reader, version, deadline, loan or frozen cut may need those bytes.
    [[gnu::noinline]] KvObj* exec_overwrite_target(uint64_t hash, Slice key, Slice next,
                                                   const void* unit) {
        if (read_local_enabled_ || snapshot_active_ || charged_bytes() > maxmemory_limit_ ||
            atomic_has_record(hash, key) || atomic_has_script_pin(hash, key))
            return nullptr;
        bool foreign = false;
        atomic_visit_unit_intents(hash, key, false, [&](const AtomicScriptIntent& intent) {
            if (atomic_intent_unit(intent).unit != unit) foreign = true;
        });
        if (foreign) return nullptr;
        KvObj* old = find_resident(hash, key);
        if (!old || !old->is_type(Type::String) || old->has_ttl_slot() || old->is_int() ||
            old->str_value().n != next.n ||
            string_embeds(next.n) != (old->encoding() == Enc::Raw) ||
            (old->encoding() != Enc::Raw &&
             (old->encoding() != Enc::Extern || !(old->flags & KvObjFlags::OwnsExtern))) ||
            (outstanding_borrows_ && is_borrowed(old->str_data())))
            return nullptr;
        return old;
    }

    void exec_commit_overwrite(KvObj* target, Slice next) {
#if TOMO_STRICT_BUILD
        strict_mark_key(hash_key(target->key()));
#endif
        touch(target);
        if (next.n) std::memcpy(const_cast<char*>(target->str_data()), next.p, next.n);
    }

    // Owner-only admission for a detached part of a collection. The
    // unchanged portion (header, PEL or log) remains charged throughout.
    bool admit_collection_resize(const KvObj* object, size_t before, size_t after) {
        if (!maxmemory_enabled_ || after <= before) return true;
        size_t bytes;
        if (__builtin_add_overflow(kvobj_size(object), after - before, &bytes)) return false;
        return make_room_for(object->key(), bytes);
    }

    void recharge(KvObj* object) {
        const size_t before = kvobj_charged_size(object);
        note_object_size_change(before, kvobj_charge(object));
        if (__builtin_expect(table_change_started != nullptr, false)) note_table_change(object);
    }

    // The write that is being settled left this collection between two tables (stepped_table.h).
    // The writes that follow empty the old one. In case none follow, its name goes to the
    // maintenance rotation (TableMove), where the keyspace's own table is emptied too. A name, not
    // a pointer: the key can go, move or become something else before its turn, and is then
    // dropped. A small table is done with one step more, here.
    [[gnu::cold, gnu::noinline]] void note_table_change(KvObj* object) {
        const TableStep step = std::exchange(table_change_started, nullptr);
        if (!table_change_step(step, object)) return;
        auto& names = storesize_state()->changing;
        const Slice key = object->key();
        const uint64_t hash = hash_key(key);
        if (names.empty() || names.back().hash != hash) try {
                names.push_back({step, hash, std::string(key.p, key.n), key.ns});
            } catch (const std::bad_alloc&) {
                return;  // then only writes finish it
            }
        collections_changing_ = true;
    }
    bool collections_changing() const { return collections_changing_; }

    void note_object_size_change(size_t before, size_t after) {
        if (after >= before)
            obj_bytes_ += after - before;
        else
            obj_bytes_ -= before - after;
    }
    KvObj* find(uint64_t h, Slice key) {
#if TOMO_STRICT_BUILD && !defined(NDEBUG)
        order::assert_read_context(atomic_read_epoch_);
#endif
        // Lookup must not inherit a resize's QSBR retirement wait. Both tables remain searchable;
        // mutations and owner maintenance advance rehashing, including its final table retirement.
        KvObj* found = nullptr;
#if TOMO_STRICT_BUILD
        bool strict_observed = false;  // atomic_resolve records its own observation
#endif
        if (__builtin_expect(atomic_pending_ != nullptr, false) &&
            __builtin_expect(atomic_pending_->live != 0, false)) {
            found = atomic_find_tracked(h, key);
#if TOMO_STRICT_BUILD
            strict_observed = true;
#endif
        } else {
#if TOMO_STRICT_BUILD
            strict_mark_lookup(h);
            order::resolved_ticket = 0;
            order::resolved_above = 0;
            order::resolved_versioned = false;
#endif
            if (KvObj* o = find_in(0, h, key)) found = live_or_expire(0, h, key, o);
            if (rehashing()) {
                if (!found)
                    if (KvObj* o = find_in(1, h, key)) found = live_or_expire(1, h, key, o);
            }
            // The entire disabled-feature read tax: one predicted branch, no metadata write.
            // CLIENT NO-TOUCH rides INSIDE that branch -- with maxmemory off (the default) the
            // no-touch byte is never even loaded.
            if (__builtin_expect(maxmemory_enabled_, false) && found) touch(found);
        }
#if TOMO_STRICT_BUILD
        // The mark is read after the lookup, including any reap it performed.
        if (!strict_observed)
            order::observe_read(this, h, key, found, atomic_read_epoch_, order::resolved_ticket,
                                strict_key_mark(h));
#endif
        return found;
    }

    // After find() has missed: it leaves a lapsed key in its slot while versions are live on the
    // shard. End the key here the way find() does otherwise, unless a version names it.
    void reap_lapsed(uint64_t h, Slice key) {
        if (atomic_has_records() && find_resident(h, key) && !atomic_has_record(h, key))
            (void)find_without_touch(h, key);
    }

    KvObj* find_notify(uint64_t h, Slice key, FlatNotifySink* sink) {
#if TOMO_STRICT_BUILD
        strict_mark_lookup(h);
#endif
        // A bound store reports the reap itself (expire_found), for every kind of lookup.
        KvObj* candidate = notify_binding_ ? nullptr : find_in(0, h, key);
        if (!notify_binding_ && !candidate && rehashing()) candidate = find_in(1, h, key);
        const bool expired = candidate && deadline_elapsed(h, candidate, cached_now_ms_) &&
                             !(snapshot_active_ && candidate == find_in(1, h, key));
        if (expired && !client_pause_expiry_held() && !notify_read_resolves_versions() &&
#if TOMO_STRICT_BUILD
            !strict_expiry_pinned(h) &&
#endif
            read_retirement_available(candidate) && !expiry_held(deadline(h, candidate)))
            notify_emit(sink, NOTIFY_EXPIRED, NotifyEventId::Expired, candidate->key());
        KvObj* found = find(h, key);
        if (!found) notify_emit(sink, NOTIFY_KEY_MISS, NotifyEventId::Keymiss, key);
        return found;
    }

    // Notification-only cold query. The version-aware find is a logical read:
    // it neither deletes a foreign candidate nor reaps an expired predecessor.
    // Match find's live-version predicate exactly: script intents alone leave
    // physical expiry enabled. Unrelated keys use the resolver while versions live.
    __attribute__((noinline)) bool notify_read_resolves_versions() const {
        return atomic_pending_ && atomic_pending_->live != 0;
    }

    uint64_t external_inplace_overwrites() const {
        return storesize_state()->external_inplace.load(std::memory_order_relaxed);
    }

    // External mutations retain the header and the external allocation. Equality of classes
    // keeps both resident accounting and sdallocx's reconstructed size exact after length changes.
    // Frozen snapshot objects and transaction/script predecessors always use replacement.
    OverwriteResult try_external_patch(uint64_t h, Slice key, Slice bytes, uint32_t offset,
                                       uint32_t length, bool preserve_ttl) {
        return patch_external(h, key, bytes, offset, length, preserve_ttl, nullptr);
    }

private:
    // SET has already validated liveness on this owner. Only an encoding
    // decision separates its lookup from the patch. APPEND and SETRANGE
    // enter without a candidate and still perform their own lookup.
    OverwriteResult patch_external(uint64_t h, Slice key, Slice bytes, uint32_t offset,
                                   uint32_t length, bool preserve_ttl, KvObj* o) {
#if TOMO_STRICT_BUILD
        strict_mark_key(h);
#endif
#ifdef TOMO_VALCOST_PRE
        return OverwriteResult::NotPossible;
#endif
        if (read_local_enabled_) return OverwriteResult::NotPossible;
        if (!o) o = find_without_touch(h, key);
        if (!o || !o->is_type(Type::String) || o->encoding() != Enc::Extern ||
            !(o->flags & KvObjFlags::OwnsExtern) || (!preserve_ttl && o->has_ttl_slot()) ||
            !length || (length != o->vlen && good_size(length) != good_size(o->vlen)) ||
            uint64_t(offset) + bytes.n > length)
            return OverwriteResult::NotPossible;
        // live covers keyed/range records. script_intent_count also carries
        // the kept-read bit, so an empty ledger needs no per-key probes.
        if ((snapshot_active_ && find_in(1, h, key) == o) ||
            (atomic_has_records() && atomic_needs_version(h, key)))
            return OverwriteResult::NotPossible;
        const auto* data = static_cast<const char*>(o->external_ptr());
        if (outstanding_borrows_) {
            // To keep most of a value for a paused reader costs more than a new block does.
            const bool most = 2 * uint64_t{bytes.n} > o->vlen;
            if (most ? is_borrowed(data)
                     : !keep_text(data, std::min(offset, o->vlen), uint64_t(offset) + bytes.n,
                                  o->vlen))
                return OverwriteResult::NotPossible;
        }
        if (__builtin_expect(maxmemory_enabled_, false)) {
            if (!snapshot_active_ && !make_room_for(key, kvobj_size(o)))
                return OverwriteResult::MaxmemoryOom;
            touch(o);
        }
        char* target = const_cast<char*>(data);
        if (offset > o->vlen) std::memset(target + o->vlen, 0, offset - o->vlen);
        std::memcpy(target + offset, bytes.p, bytes.n);
        o->init_nonraw_length(length);
        auto& counter = storesize_state()->external_inplace;
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        return OverwriteResult::Updated;
    }

public:
    OverwriteResult try_publish_int(uint64_t h, KvObj* object, int64_t value);
    uint64_t word_publish_incr() const { return storesize_state()->word_publish_incr; }
    uint64_t word_publish_ttl() const { return storesize_state()->word_publish_ttl; }
    uint64_t word_publish_unaligned() const { return storesize_state()->word_publish_unaligned; }

    // Same-size-CLASS overwrite, allocation-free. Asking for 88 bytes gets 96, so a value that grew
    // or shrank a little still fits what was already paid for. The test is equality of CLASS rather
    // than "new <= old" because good_size() is recomputed from the header — letting the real
    // allocation and the implied one diverge would silently break the resident estimate.
    OverwriteResult try_overwrite(uint64_t h, Slice key, Slice val) {
#if TOMO_STRICT_BUILD
        strict_mark_key(h);
#endif
        if (__builtin_expect(read_local_enabled_, false))
            return try_overwrite_read_local(h, key, val);
        KvObj* o = find_without_touch(h, key);
        if (!o) return OverwriteResult::NotPossible;
        if (o->is_type(Type::String) && o->encoding() == Enc::Extern) {
            // The new value decides where it lives, not the one that it replaces: that can have been
            // longer, built in place by APPEND, or older than the present embed-max.
            if (string_embeds(val.n)) return OverwriteResult::NotPossible;
            return patch_external(h, key, val, 0, val.n, false, o);
        }
        if (o->encoding() != Enc::Raw) return OverwriteResult::NotPossible;
        if (o->flags & KvObjFlags::HasTtl) return OverwriteResult::NotPossible;  // SET clears TTL
        if (!string_embeds(val.n)) return OverwriteResult::NotPossible;
        const bool same_length = val.n == kvobj_read_local_raw_length(o);
        const size_t want = kvobj_alloc_size(key.identity(), val.n, false, Enc::Raw);
        // The lookup matched this key, and both encodings are raw without
        // a deadline slot. Equal lengths give identical allocator requests.
        if (!same_length && good_size(want) != kvobj_capacity(o))
            return OverwriteResult::NotPossible;

        // In-place overwrite is the one mutation that would change bytes without retiring their
        // allocation. With no outstanding borrows this is one predicted branch and no lookup.
        if (outstanding_borrows_ && is_borrowed(o->str_data())) return OverwriteResult::NotPossible;

        // The entire disabled-feature write tax is this branch. When enabled, the target key is
        // protected while make_room_for() evicts other candidates.
        if (__builtin_expect(maxmemory_enabled_, false)) {
            // An admitted same-class write to a post-cut slot adds no bytes.
            if (!snapshot_active_ && !make_room_for(key, good_size(want)))
                return OverwriteResult::MaxmemoryOom;
            touch(o);
        }

        // Same length means the same class and footprint, so the accounting delta is zero.
        if (same_length) {
            std::memcpy(o->val_ptr(), val.p, val.n);
            return OverwriteResult::Updated;
        }
        obj_bytes_ -= kvobj_size(o);
        o->store_raw_length_relaxed(val.n);
        std::memcpy(o->val_ptr(), val.p, val.n);
        obj_bytes_ += kvobj_size(o);
        return OverwriteResult::Updated;
    }

    OverwriteResult try_overwrite_notify(uint64_t h, Slice key, Slice val, FlatNotifySink*) {
        return try_overwrite(h, key, val);
    }

    const StoreSizeState& embed_fit_stats() const { return *storesize_state(); }

    void record_string_build(const KvObj* object) {
        if (!object) return;
        auto& state = *storesize_state();
        auto& count = object->encoding() == Enc::Extern ? state.extern_built : state.embed_free;
        count.store(count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    bool can_load_fit_string(Type type, uint8_t encoding) const {
        return type == Type::String && (encoding == static_cast<uint8_t>(Enc::Raw) ||
                                        encoding == static_cast<uint8_t>(Enc::Extern));
    }

    // One encoding decision for owner SET, atomic candidates and recovery.
    // Only the actual owner can allocate from the armed cache or atomic pool.
    KvObj* make_set_string(Slice key, Slice value, int64_t expire_at_ms = -1,
                           bool reserve_ttl_slot = false, bool atomic_value = false) {
        const bool ttl = reserve_ttl_slot || expire_at_ms >= 0;
        const bool embed = string_embeds(value.n);
        const size_t allocation = good_size(
            kvobj_alloc_size(key.identity(), value.n, ttl, embed ? Enc::Raw : Enc::Extern));
        auto* cache =
            read_local_enabled_ ? read_local_store_state_armed().retire_sink.block_cache : nullptr;
        const bool pooled = atomic_value && (embed || !cache);
        void* memory = pooled  ? atomic_acquire_value_block(allocation)
                       : cache ? cache->allocate(allocation)
                               : alloc_raw(allocation);
        if (!memory) return nullptr;
        KvObj* object;
        if (embed) {
            object = kvobj_init_raw_string(memory, key, value, expire_at_ms, reserve_ttl_slot);
        } else {
            const size_t payload = good_size(value.n);
            void* external = pooled  ? atomic_acquire_value_block(payload)
                             : cache ? cache->allocate(payload, true)
                                     : alloc_raw(payload);
            if (!external) {
                if (cache)
                    cache->dispose(memory, allocation);
                else
                    free_sized(memory, allocation);
                return nullptr;
            }
            object = static_cast<KvObj*>(memory);
            kvobj_init_header(object, key, static_cast<uint8_t>(Type::String),
                              static_cast<uint8_t>(Enc::Extern), value.n, ttl,
                              KvObjFlags::OwnsExtern);
            if (ttl) object->set_expire_at_ms(expire_at_ms);
            if (key.n) bytes_copy(object->key_ptr(), key.p, key.n);
            std::memcpy(external, value.p, value.n);
            std::memcpy(object->val_ptr(), &external, sizeof(external));
        }
        record_string_build(object);
        return object;
    }

    KvObj* make_set_int(Slice key, int64_t value, int64_t expire_at_ms = -1,
                        bool reserve_ttl_slot = false) {
        if (__builtin_expect(read_local_enabled_, false)) {
            const bool has_ttl_slot = reserve_ttl_slot || expire_at_ms >= 0;
            const size_t allocation =
                good_size(kvobj_alloc_size(key.identity(), 0, has_ttl_slot, Enc::Int));
            void* memory =
                read_local_store_state_armed().retire_sink.block_cache->allocate(allocation);
            return memory ? kvobj_init_int(memory, key, value, expire_at_ms, reserve_ttl_slot)
                          : nullptr;
        }
        return kvobj_new_int(key, value, expire_at_ms, reserve_ttl_slot);
    }

    // Callers retain ownership on failed insertion. Discard the unpublished
    // replacement directly instead of growing the cache under pressure.
    void discard_set_value(KvObj* object) {
        if (!object) return;
        kvobj_free(object);
    }

    // Called by GET on the shard owner before publishing the Op. Pointer identity is sufficient:
    // an allocation cannot be reused while it is either table-owned or retained as `retired`.
    void borrow(const char* ptr) {
        const uint32_t at = borrow_find(ptr);
        if (at != kNoBorrow) {
            borrows_[at].refs++;
            outstanding_borrows_++;
            return;
        }
        borrows_.push_back(Borrow{ptr, 1, nullptr});
        // Publish the count only after push_back succeeds. A failed registry growth must not leave
        // an unreturnable phantom borrow behind (cross-shard MGET can recover as an OOM reply).
        borrow_index_added(ptr, static_cast<uint32_t>(borrows_.size() - 1));
        outstanding_borrows_++;
    }

    // Called only by the shard owner after an io-thread release crosses back through its channel.
    // The last reference is also the point at which a logically removed object may be destroyed.
    void unborrow(const char* ptr) {
        const uint32_t at = borrow_find(ptr);
        if (at == kNoBorrow) return;
        Borrow& b = borrows_[at];
        if (b.refs == 0 || outstanding_borrows_ == 0) return;
        b.refs--;
        outstanding_borrows_--;
        if (b.refs) return;
        if (b.retired) {
            const size_t capacity = kvobj_capacity(b.retired);
            pending_bytes_ -= capacity + kvobj_external_bytes(b.retired);
            free_retired_obj_now(b.retired, capacity);
        }
        borrow_index_dropped(ptr);
        const uint32_t last = static_cast<uint32_t>(borrows_.size() - 1);
        if (at != last) {
            borrows_[at] = borrows_[last];
            // The moved entry keeps its identity but changes slot; relabel BEFORE pop_back, while
            // borrows_[last] is still readable for the pointer comparison inside the index.
            borrow_index_put(borrows_[at].ptr, at);
        }
        borrows_.pop_back();
        if (borrows_.empty()) borrow_index_release();
    }

    // A paused reader of the bytes at `ptr` (docs/design/long-reads.md). The block stays for it as for a loan, but it
    // is not a loan to a socket: a writer may change the bytes in place, and keeps the pieces for it.
    std::shared_ptr<TextVersions::Version> pin_text(const char* ptr, uint64_t size) {
        borrow(ptr);
        Borrow& b = borrows_[borrow_find(ptr)];
        try {
            if (!b.text) b.text = new TextVersions;
            auto version = b.text->pin(static_cast<uint32_t>(size / kTextPiece + 1));
            ++b.readers;
            return version;
        } catch (...) {
            if (!b.readers) delete std::exchange(b.text, nullptr);
            unborrow(ptr);
            throw;
        }
    }
    void unpin_text(const char* ptr) {
        Borrow& b = borrows_[borrow_find(ptr)];
        if (!--b.readers) delete std::exchange(b.text, nullptr);
        unborrow(ptr);
    }
    // Before the bytes [from, to) of a block of `size` bytes are changed in place. False: a socket still reads
    // the block, it must not be changed.
    bool keep_text(const char* data, uint64_t from, uint64_t to, uint64_t size) {
        const uint32_t at = outstanding_borrows_ ? borrow_find(data) : kNoBorrow;
        if (at == kNoBorrow) return true;
        const Borrow& b = borrows_[at];
        if (b.refs != b.readers) return false;
        for (uint64_t piece = from / kTextPiece; piece * kTextPiece < std::min(to, size); ++piece)
            b.text->preserve(static_cast<uint32_t>(piece), [&] {
                const uint64_t begin = piece * kTextPiece;
                return std::string(data + begin, std::min(kTextPiece, size - begin));
            });
        return true;
    }
    uint32_t outstanding_borrows() const { return outstanding_borrows_; }
    // Called by the current shard owner only, after it has stopped lending.
    bool drain_borrow_storage() {
        if (outstanding_borrows_) return false;
        std::vector<Borrow>().swap(borrows_);
        borrow_index_release();
        return true;
    }

    int64_t cached_now_ms() const { return cached_now_ms_; }
    void set_cached_now_ms(int64_t now_ms) {
        if (__builtin_expect(maxmemory_enabled_, false) && now_ms >= storesize_state()->uses.due())
            time_uses(now_ms);
        cached_now_ms_ = now_ms;
    }
    // How far this owner may physically remove lapsed data. It trails the owner's clock while
    // a cross-owner unit that read an earlier one is unfinished. Ask only about data that has
    // lapsed: every live lookup stays free of it.
    int64_t reap_bound() const { return ExpiryCuts::reap_bound(cached_now_ms_); }
    // A lapsed key such a unit still sees: gone for every later reader, kept until it is done.
    // Neither expiry nor (while another key can go) eviction takes it. A client's own write to
    // the key does, as it would take a live one.
    bool expiry_held(int64_t deadline_ms) const { return deadline_ms >= reap_bound(); }
    bool lapsed_but_held(const KvObj* object) const {
        const int64_t at = deadline(0, object);
        return at >= 0 && at < cached_now_ms_ && expiry_held(at);
    }
    // Lifetime high-water mark for successful active reaps.  The deadline is known logical here;
    // still reject a negative value defensively so a retained-but-persisted slot cannot report a
    // multi-billion-millisecond lag.  Four bytes are enough for almost 50 days and larger stalls
    // saturate instead of wrapping.
    void note_active_expire_reap(int64_t deadline_ms) {
        if (deadline_ms < 0 || cached_now_ms_ <= deadline_ms) return;
        const uint64_t lag = static_cast<uint64_t>(cached_now_ms_ - deadline_ms);
        const uint32_t bounded = lag > std::numeric_limits<uint32_t>::max()
                                     ? std::numeric_limits<uint32_t>::max()
                                     : static_cast<uint32_t>(lag);
        if (bounded > active_expire_reap_lag_ms_max_) active_expire_reap_lag_ms_max_ = bounded;
    }
    uint32_t active_expire_reap_lag_ms_max() const { return active_expire_reap_lag_ms_max_; }
    // Owner-thread scratch: the current task's CLIENT NO-TOUCH answer. Written only when
    // maxmemory is enabled, so it costs nothing in the default configuration.
    bool no_touch() const { return task_flags_ & kNoTouch; }
    void set_no_touch(bool value) {
        task_flags_ = static_cast<uint8_t>((task_flags_ & ~kNoTouch) | (value ? kNoTouch : 0));
    }
    // The current command is one that Redis never refuses for memory (CmdFlags::NeverOom). It
    // makes room like any other write and runs also when there is none.
    // `admitted`: or it belongs to an EXEC that had room when it began, and runs to its end as in
    // Redis. Its writes make room and wait for a capture like any other, and are not refused.
    void set_task(bool no_touch, bool never_refused, bool admitted = false) {
        task_flags_ =
            static_cast<uint8_t>((no_touch ? kNoTouch : 0) | (never_refused ? kNeverRefused : 0) |
                                 (admitted ? kAdmitted : 0));
    }
    bool never_refused() const { return task_flags_ & kNeverRefused; }
    bool let_in() const { return task_flags_ & (kNeverRefused | kAdmitted); }

    // OBJECT IDLETIME and FREQ report from the same five bits that the victim chooser reads, so they
    // need the policy and the arming flag. Owner thread only; nothing here is on the lookup path.
    MaxmemoryPolicy maxmemory_policy() const { return maxmemory_policy_; }
    bool maxmemory_enabled() const { return maxmemory_enabled_; }
    // OBJECT must not count as an access: reporting idle time through find() would reset the very
    // metadata being reported. Redis solves the same problem with LOOKUP_NOTOUCH.
    // As find(), but nobody has used the key. While versions are pending, what stands in the table can be a
    // change that is undecided, or was called off and is not taken back yet.
    KvObj* find_no_touch(uint64_t h, Slice key) {
        if (__builtin_expect(atomic_pending_ != nullptr, false) && atomic_pending_->live != 0)
            return atomic_resolve(h, key, atomic_read_epoch_);
#if TOMO_STRICT_BUILD
        strict_mark_lookup(h);
        KvObj* const found = find_without_touch(h, key);
        strict_observe(h, key, found);
        return found;
#else
        return find_without_touch(h, key);
#endif
    }
    // For a question beside the work of a command: is a key that somebody watches there? It changes nothing. A key
    // whose lifetime is over stays in its place, for what the command does with it decides its event: a STORE
    // without a result deletes it.
    KvObj* find_and_leave(uint64_t h, Slice key) { return atomic_resolve(h, key, atomic_read_epoch_); }
#if TOMO_STRICT_BUILD
    // What a transaction that only reads has found on a key without versions, for the check at its end. find() has its
    // own copy of these lines. The mark is read after the lookup, including any reap that it performed.
    void strict_observe(uint64_t h, Slice key, const KvObj* found) const {
        if (__builtin_expect(!order::read_collect, true)) return;
        order::resolved_ticket = order::resolved_above = 0;
        order::resolved_versioned = false;
        order::observe_read(this, h, key, found, atomic_read_epoch_, 0, strict_key_mark(h));
    }
#endif
    // MEMORY USAGE asks what an entry costs, not whether it is readable. Redis answers it from a
    // raw dictionary lookup with no expire check, so an elapsed-but-unreaped key still reports its
    // footprint -- which is the honest answer, since those bytes are still resident.
    KvObj* find_resident(uint64_t h, Slice key) const {
#if TOMO_STRICT_BUILD
        strict_mark_lookup(h);
#endif
        if (KvObj* object = find_in(0, h, key)) return object;
        return rehashing() ? find_in(1, h, key) : nullptr;
    }
    // Owner-only deadline accessor. Each immutable object version carries its own deadline.
    int64_t deadline(uint64_t, const KvObj* object) const {
        if (!object || !object->has_ttl_slot()) return kNoTtlDeadline;
        const int64_t inline_deadline = object->expire_at_ms();
        return inline_deadline;
    }
    bool deadline_elapsed(uint64_t h, const KvObj* object, int64_t now_ms) const {
        const int64_t at = deadline(h, object);
        const bool gone = at >= 0 && at < now_ms;  // Redis keyIsExpired(): now > at; live at now == at
        if (!gone && now_ms == cached_now_ms_) judged_alive(object, at);  // not by the instant of a save
#if TOMO_STRICT_BUILD
        if (gone) const_cast<FlatStore*>(this)->strict_expired(now_ms);
#endif
        return gone;
    }
    // For the unit that runs on this thread, if any (LiveUntil). The rest is done for each earlier deadline.
    [[gnu::always_inline]] void judged_alive(const KvObj* value, int64_t deadline) const {
        if (__builtin_expect(LiveUntil::news(deadline), false)) note_deadline(value, deadline);
    }
    [[gnu::cold, gnu::noinline]] inline void note_deadline(const KvObj* value, int64_t deadline) const;
    // The deadline WATCH pins on an armed key. Redis probes the key with LOOKUP_NOTOUCH and does
    // not reap it, so an elapsed-but-unreaped key must stay physically counted here too. A key that
    // is ALREADY past its deadline when WATCH runs is redis's `wk->expired`: its later removal is
    // not a change the transaction should see, so it captures -1 exactly like a TTL-free key.
    int64_t watch_deadline(const KvObj* object) const {
        const int64_t at = deadline(0, object);
        return at >= cached_now_ms_ ? at : -1;
    }
    int64_t watch_deadline(uint64_t h, Slice key) const {
        return watch_deadline(find_resident(h, key));
    }
    void bind_expired_counter(uint64_t* counter) { expired_counter_ = counter; }
    // Where notify.inc registered this store's event sink, from 1. Private script stores and
    // plain test stores have none: there the notifying lookups report on their own.
    void bind_notify(uint16_t binding) { notify_binding_ = binding; }
    uint16_t notify_binding() const { return notify_binding_; }
    void bind_evicted_counter(uint64_t* counter) { evicted_counter_ = counter; }
    void shield_victims(VictimShield& shield) { shield.raise(storesize_state()->shields); }
    bool victim_shielded(uint64_t hash) const {
        const VictimShield* shield = storesize_state()->shields;
        if (__builtin_expect(!shield, true)) return false;
        for (; shield; shield = shield->next)
            if (shield->names(hash)) return true;
        return false;
    }
    // Table rebuilds started. Cold (once per resize, never on the hot path) and it exists so a
    // SCAN-correctness test can PROVE the hazard it guards actually occurred: a run in which this
    // does not move has not exercised resize-during-iteration at all, and its "0 keys missed"
    // would be vacuous.
    void bind_rehash_counter(uint64_t* counter) { rehash_counter_ = counter; }
    // The five bits in the object header are the only score. Only the owner writes them.
    uint8_t eviction_score(const KvObj* object) const { return object->eviction_meta(); }
    // Another worker answered a read of this key: count it for the victim selection.
    void apply_local_access(uint64_t hash, Slice key, uintptr_t identity, uint8_t policy,
                            int64_t instant) {
        if (!maxmemory_enabled_ || policy != local_touch_policy(score_policy())) return;
        auto* o = find_resident(hash, key);
        if (!o || reinterpret_cast<uintptr_t>(o) != identity) return;
        note_report(o, instant);
    }
    // Whether a use by another worker at this instant needs no report. `carried`: the bits of its header.
    bool silent_use(uint8_t carried, int64_t instant) const {
        const auto& said = read_local_store_state_armed();
        return said.silent_uses.load(std::memory_order_relaxed) >> carried & 1 &&
               instant <= said.silent_until.load(std::memory_order_relaxed);
    }
    // OBJECT IDLETIME, in seconds. Without a limit nobody notes a use: 0.
    uint32_t object_idle_seconds(const KvObj* object) const {
        if (open_use_ == kNoSteps) return 0;
        return uint32_t(
            std::min<int64_t>(idle_ms(object, cached_now_ms_) / UseSteps::kUnitMs, UINT32_MAX));
    }
    int64_t idle_ms(const KvObj* object, int64_t now) const {
        const auto& state = *storesize_state();
        const uint8_t carried = object->eviction_meta();
        if (__builtin_expect(!state.scores_given.empty(), false) &&
            state.uses.means(carried) == UseSteps::kUnrecorded)
            if (const auto it = state.scores_given.find(hash_key(object->key()));
                it != state.scores_given.end())
                return std::max<int64_t>(0, now - it->second);
        return state.uses.idle_ms(carried, now);
    }
    // The object that has the score of a key that a reader has found: the one in the table, not a version
    // that waits beside it (atomic_mvcc.h). None if the key is about to go.
    KvObj* scored(uint64_t h, Slice key, KvObj* found) const {
        return atomic_has_records() ? atomic_find_physical(h, key) : found;
    }
    // OBJECT FREQ. Until the walk for first counts has been everywhere, every key has that of a new one:
    // its bits are of another time or another kind.
    uint8_t object_frequency(const KvObj* object) const {
        return old_count(object) ? kFirstFrequency : object->eviction_meta();
    }
    bool old_count(const KvObj* object) const {
        const auto& state = *storesize_state();
        return state.score_walk && (state.scores_given.empty() ||
                                    !state.scores_given.contains(hash_key(object->key())));
    }
    static constexpr uint8_t kFirstFrequency = 5;

    // RESTORE names the idle time or the frequency of the key it has just stored. As in Redis only
    // the one that the policy uses counts. A frequency goes up to 31 (the counters grow alike below it).
    void set_restored_score(KvObj* object, int64_t idle_seconds, int64_t frequency) {
        if (!maxmemory_enabled_) return;
        if (open_use_ != kNoSteps) {
            if (idle_seconds < 0) return;
            const int64_t idle =
                std::min(idle_seconds, INT64_MAX / 4 / UseSteps::kUnitMs) * UseSteps::kUnitMs;
            // As long as the bits change their meaning no name is free for its step (walk_uses).
            if (idle < UseSteps::kUnitMs || !storesize_state()->uses.starting_over())
                return date_back(object, idle);
            if (object->eviction_meta() != UseSteps::kUnrecorded)
                date(object, UseSteps::kUnrecorded);
            keep_score(object, cached_now_ms_ - idle);
            return;
        }
        if (frequency < 0) return;
        write_score(object, static_cast<uint8_t>(std::min<int64_t>(frequency, 31)));
        if (storesize_state()->score_walk) keep_score(object, frequency);
    }
    [[gnu::cold, gnu::noinline]] void keep_score(const KvObj* object, int64_t given) {
        try {
            storesize_state()->scores_given.insert_or_assign(hash_key(object->key()), given);
        } catch (const std::bad_alloc&) {
        }  // then it gets a first one like the others
    }

    // Temporarily suspending victim selection for a script or precise write
    // must not take an LFU frequency for the name of a step.
    MaxmemoryPolicy score_policy() const { return storesize_state()->score_policy; }
    // A store outside any server (a unit fixture, a tool): its limit is a fixed figure of its own.
    bool configure_maxmemory(bool enabled, uint64_t limit, MaxmemoryPolicy policy,
                             uint32_t samples) {
        storesize_state()->lease.leave();
        configure_eviction(enabled, policy, samples);
        maxmemory_limit_ = limit;
        if (enabled && charged_bytes() > limit) hash_view_shed();
        if (enabled) (void)limit_spares(limit - std::min<uint64_t>(limit, charged_bytes()));
        return true;
    }
    // A shard of a server: the limit is the server's one budget and this store holds a lease on
    // it (memory_budget.h, docs/design/memory-and-eviction.md). What the store holds when the limit arrives comes
    // under it as it is. If the server then holds more than its limit, the owners work that off
    // at their next turns (lease_settle). Headroom from before a lower limit goes back at once:
    // CONFIG SET answers after every owner was here, and then no write may count on it.
    bool configure_maxmemory(bool enabled, MemoryBudget& budget, MaxmemoryPolicy policy,
                             uint32_t samples) {
        auto& lease = storesize_state()->lease;
        configure_eviction(enabled, policy, samples);
        if (!enabled) {
            lease.leave();
            maxmemory_limit_ = 0;
        } else if (lease.budget != &budget) {
            lease.leave();
            lease.join(budget, memory_use());
            maxmemory_limit_ = lease.bytes;
        } else if (budget.debt()) {
            if (const uint64_t slack = lease_surrender()) budget.give(slack);
        }
        return true;
    }

private:
    void configure_eviction(bool enabled, MaxmemoryPolicy policy, uint32_t samples) {
        auto& state = *storesize_state();
        const bool was = std::exchange(maxmemory_enabled_, enabled),
                   lfu = maxmemory_policy_is_lfu(policy);
        state.score_policy = policy;
        maxmemory_policy_ = policy;
        maxmemory_samples_ = samples == 0 ? 1 : (samples > 64 ? 64 : samples);
        any_use_counts_ = !maxmemory_policy_is_volatile(policy);
        slots_watched_ = enabled || copying();
        using Bits = StoreReclaimState::Bits;
        // The limit and the number of samples can change without a word to the keys, and so can the
        // policy as long as the bits in their headers mean the same. Between the steps of last uses
        // and the frequencies of LFU the owner's maintenance walks the keys, a few at a time
        // (calendar_steps). Until it has been to a key, the key is chosen as good as at random.
        const Bits meant =
            enabled ? std::exchange(state.bits, lfu ? Bits::Counts : Bits::Steps) : state.bits;
        if (enabled && !lfu) {
            if (meant == Bits::Counts)
                state.uses.start_over(cached_now_ms_, size(), use_choice());
            else if (!was)
                state.uses.start(cached_now_ms_, size(), use_choice());
            else
                state.uses.choose(cached_now_ms_, use_choice());
            if (state.uses.walking() && (!was || meant == Bits::Counts)) begin_use_walk();
        } else if (enabled) {
            state.uses.reset();
        }
        const bool count = enabled && lfu && (!was || meant != Bits::Counts);
        if (count) state.score_cursor = 0;
        if (count || !enabled || (!lfu && meant == Bits::Counts)) state.scores_given = {};
        state.score_walk = enabled && lfu && (count || state.score_walk) && size();
        publish_uses();
    }
    static void count_one(std::atomic<uint64_t>& counter) {
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    // A command needs `wanted` bytes under this store's limit and they are not there: ask the
    // budget (MemoryLease::extend). Off the path of every command that fits. True when the limit
    // covers `wanted` now, or, if readers hold what is leaving (`pinned`), all of it but that.
    [[gnu::cold, gnu::noinline]] bool lease_extend(size_t wanted, bool pinned) {
        auto& state = *storesize_state();
        const bool evicts = has_evictable();
        if (!state.lease.budget || memory_limit_lifted() || (evicts && wanted <= maxmemory_limit_))
            return wanted <= maxmemory_limit_;
        const bool covered = state.lease.extend(wanted, memory_use(), evicts, pinned);
        if (state.lease.bytes > maxmemory_limit_) count_one(state.lease_grants);
        maxmemory_limit_ = state.lease.bytes;
        return covered;
    }
    // Nothing is free, and this owner holds nothing it could free. One question for every write
    // and every policy: what do all stores together really use, and what of it may be evicted
    // (MemoryLook)? The write is lent the room (BasicMemoryLease::lend, up to `most`) unless it
    // would not fit after all of that is gone. `rest`: bytes of it that this store evicts itself.
    // `held`: the keys that are written, which may not be evicted.
    [[gnu::cold, gnu::noinline]] MemoryVerdict lease_lend(size_t wanted, size_t rest,
                                                          const HeldKeys& held, MemoryVerdict most,
                                                          size_t displaced = 0) {
        auto& state = *storesize_state();
        const OwnerMemoryHook hook = owner_memory_hook;
        if (!state.lease.budget || maxmemory_limit_ != state.lease.bytes || wanted == SIZE_MAX ||
            !hook.lend)
            return MemoryVerdict::Refuse;
        const StoreUse use = memory_use();
        const uint64_t used = use.all + displaced;
        const uint64_t ends =
            wanted - rest - std::min<uint64_t>(wanted - rest, use.leaving + displaced);
        const auto verdict = hook.lend(hook.owner, state.lease,
                                       {ends > maxmemory_limit_ ? ends - maxmemory_limit_ : 0,
                                        wanted > used ? wanted - used : 0, rest, held.bytes, use},
                                       most);
        maxmemory_limit_ = state.lease.bytes;
        if (verdict <= most) count_one(state.lease_loans);
        return verdict;
    }
    bool owner_memory_release(uint64_t need, bool wait) const {
        const OwnerMemoryHook hook = owner_memory_hook;
        return hook.release && hook.release(hook.owner, this, need, wait);
    }
    // May any key of this store go at all? A volatile policy without a key that has a deadline is
    // the same as no eviction.
    bool has_evictable() const {
        return size() && maxmemory_policy_ != MaxmemoryPolicy::NoEviction &&
               (!maxmemory_policy_is_volatile(maxmemory_policy_) || expire_count());
    }
    // What eviction can free here beside the keys in `held`. A policy that only takes keys with a
    // deadline has the share of the bytes that they are of the keys: the store does not add up
    // their sizes. Keys that a transaction or a reader holds count: they can go once it is done.
    // `now`: a capture lets go only what it has read; otherwise what it will have let go at its end.
    size_t evictable_bytes(const HeldKeys& held, bool now = true) const {
        const uint64_t others = size() - std::min(size(), held.keys);
        uint64_t may_go = others;
        if (maxmemory_policy_is_volatile(maxmemory_policy_))
            may_go = std::min<uint64_t>(others,
                                        expire_count() - std::min(expire_count(), held.deadlines));
        if (maxmemory_policy_ == MaxmemoryPolicy::NoEviction || !may_go) return 0;
        const size_t bytes = obj_bytes_ - std::min(obj_bytes_, held.bytes);
        const auto part = [](size_t whole, uint64_t some, uint64_t of) {
            return some == of
                       ? whole
                       : static_cast<size_t>(static_cast<unsigned __int128>(whole) * some / of);
        };
        // With a key goes its slot, and the entry of its deadline.
        const uint32_t deadlines = expire_count();
        const size_t can =
            part(bytes, may_go, others) + may_go * kSlotOverheadPerKey +
            (deadlines ? part(calendar_bytes(), deadlines - std::min(deadlines, held.deadlines),
                              deadlines)
                       : 0);
        return now ? capture_share(can) : can;
    }

public:
    // The owner's maintenance turn asks each store it holds whether there is anything to settle
    // (BasicMemoryLease::at_rest), and if so has it settled on what the store holds now. True: the
    // store is above its limit and eviction is due.
    bool memory_at_rest(const MemoryTurn& turn, size_t room) const {
        const auto& state = *storesize_state();
        return state.lease.at_rest(turn) && !spares_above(room) && !score_walk_due();
    }
    template <class InUse>
    bool lease_settle(MemoryTurn& turn, InUse in_use) {
        auto& lease = storesize_state()->lease;
        if (!lease.budget || memory_limit_lifted()) return eviction_due();
        const bool above =
            lease.settle(memory_use(), turn, in_use, [&] { return evictable_bytes({}); });
        maxmemory_limit_ = lease.bytes;
        return above;
    }
    // Before a store above its limit evicts in the owner's maintenance: the budget may have got
    // room since the turn began (another store gave back, a key was deleted elsewhere). In debt
    // the budget gives nothing. True when the limit covers the store's data now.
    bool lease_cover() {
        auto& lease = storesize_state()->lease;
        if (!lease.budget || maxmemory_limit_ != lease.bytes)
            return charged_bytes() <= maxmemory_limit_;
        const bool covered = lease.cover(memory_use());
        maxmemory_limit_ = lease.bytes;
        return covered;
    }
    // Another store of the same owner is short and the budget is empty: this one gives up all it
    // does not use. The caller gives the bytes to the budget.
    uint64_t lease_surrender() {
        auto& lease = storesize_state()->lease;
        if (!lease.budget || memory_limit_lifted()) return 0;
        const uint64_t slack = lease.surrender(memory_use());
        maxmemory_limit_ = lease.bytes;
        return slack;
    }
    // What this store could account right now without freeing anything: its limit and what the
    // budget has free. For work that is optional (a hash view) and asks before it grows.
    uint64_t memory_reach() const {
        const auto* budget = storesize_state()->lease.budget;
        const uint64_t free = budget ? budget->free_bytes() : 0;
        return free > UINT64_MAX - maxmemory_limit_ ? UINT64_MAX : maxmemory_limit_ + free;
    }
    // An owner begins a pass: BasicMemoryLease::hear. The caller gives `returned` to the budget.
    void lease_hear(uint64_t& returned) {
        auto& lease = storesize_state()->lease;
        if (memory_limit_lifted()) return;
        lease.hear(memory_use(), returned);
        if (lease.budget) maxmemory_limit_ = lease.bytes;
    }
    // With the figures of this shard (Shard::publish_size): what Server::memory_look reads.
    void lease_published() {
        if (__builtin_expect(maxmemory_enabled_, false)) publish_memory_figures();
    }
    // Something was freed outside a batch of commands on this shard: a turn did it, or a write to
    // another shard of this owner needed the room. INFO has to see it although no command follows.
    void memory_freed() {
        publish_retained_bytes();
        lease_published();
    }
    [[gnu::noinline]] void publish_memory_figures() {
        auto& state = *storesize_state();
        if (!state.lease.budget) return;
        state.lease.published(memory_use());
        // Others may lend on what a capture has not let go yet: it will before the debt matters.
        MemoryLease::set(state.published_evictable, evictable_bytes({}, false));
    }
    // What the store holds under the limit, and what of it is on its way out without anybody's doing:
    // unlinked objects that are destroyed row by row, or wait for local readers.
    StoreUse memory_use() const { return {charged_bytes(), storesize_state()->destroy_bytes}; }
    uint64_t published_unused() const {
        return storesize_state()->lease.unused.load(std::memory_order_seq_cst);
    }
    uint64_t published_leaving() const {
        return storesize_state()->lease.leaving.load(std::memory_order_seq_cst);
    }
    uint64_t published_evictable() const {
        return storesize_state()->published_evictable.load(std::memory_order_relaxed);
    }
    uint64_t lease_grants() const {
        return storesize_state()->lease_grants.load(std::memory_order_relaxed);
    }
    uint64_t lease_loans() const {
        return storesize_state()->lease_loans.load(std::memory_order_relaxed);
    }
    uint64_t lease_bytes() const { return storesize_state()->lease.bytes; }  // owner only

    // An atomic script can roll back every declared key, but an eviction victim is deliberately
    // outside that declaration. Keep maxmemory admission enabled while making it non-evicting for
    // the duration of the one owner task, so a failed script cannot leave an unrelated victim
    // behind. The owner restores the live policy before it takes another task.
    MaxmemoryPolicy script_suspend_eviction() {
        const MaxmemoryPolicy previous = maxmemory_policy_;
        if (maxmemory_enabled_) maxmemory_policy_ = MaxmemoryPolicy::NoEviction;
        return previous;
    }
    void script_restore_eviction(MaxmemoryPolicy policy) { maxmemory_policy_ = policy; }
    // Owner-task scope only: keep accounting/eviction metadata enabled while an admitted
    // FUNCTION may grow beyond the configured cap. No new state or per-operation branch.
    uint64_t script_exchange_memory_limit(uint64_t limit) {
        const uint64_t previous = maxmemory_limit_;
        maxmemory_limit_ = limit;
        return previous;
    }
    // What has begun runs to its end: replaced objects may then wait for their readers beyond the
    // owner's grant, too.
    bool memory_limit_lifted() const { return maxmemory_limit_ == UINT64_MAX; }

    enum class TtlResult : uint8_t { Missing, NoChange, Updated, Oom, MaxmemoryOom };
    // Called by the armed existing-slot deadline path; NoChange selects replacement.
    TtlResult try_publish_deadline(uint64_t h, KvObj* object, int64_t value);

    TtlResult set_expire(uint64_t h, Slice key, int64_t expire_at_ms) {
#if TOMO_STRICT_BUILD
        strict_mark_member(h);  // TTL membership (INFO keyspace expires)
#endif
        if (__builtin_expect(read_local_enabled_, false))
            return set_expire_read_local(h, key, expire_at_ms);
        KvObj* old = find(h, key);
        if (!old) return TtlResult::Missing;
        if (old->has_ttl_slot()) {
            // Register a key that becomes volatile before writing its deadline.
            const bool registers = register_new_deadline(h, old, expire_at_ms);
            if (registers) {
                if (!track_deadline(h, key, expire_at_ms)) return TtlResult::Oom;
                if (!budget_admit(key)) {
                    untrack_expire(h, key);
                    return TtlResult::MaxmemoryOom;
                }
            }
            if constexpr (!kSingleDatabase) storesize_deadline(old, expire_at_ms);
            old->set_expire_at_ms(expire_at_ms);
            if (!registers) (void)track_expire(h, old);
            return TtlResult::Updated;
        }
        return rewrite_expire(h, old, expire_at_ms);
    }

    TtlResult set_expire_notify(uint64_t h, Slice key, int64_t expire_at_ms, FlatNotifySink* sink) {
#if TOMO_STRICT_BUILD
        strict_mark_member(h);  // TTL membership (INFO keyspace expires)
#endif
        if (__builtin_expect(read_local_enabled_, false))
            return set_expire_notify_read_local(h, key, expire_at_ms, sink);
        KvObj* old = find_notify(h, key, sink);
        if (!old) return TtlResult::Missing;
        if (old->has_ttl_slot()) {
            // Register a key that becomes volatile before writing its deadline.
            const bool registers = register_new_deadline(h, old, expire_at_ms);
            if (registers) {
                if (!track_deadline(h, key, expire_at_ms)) return TtlResult::Oom;
                if (!budget_admit(key)) {
                    untrack_expire(h, key);
                    return TtlResult::MaxmemoryOom;
                }
            }
            if constexpr (!kSingleDatabase) storesize_deadline(old, expire_at_ms);
            old->set_expire_at_ms(expire_at_ms);
            if (!registers) (void)track_expire(h, old);
            return TtlResult::Updated;
        }
        return rewrite_expire(h, old, expire_at_ms);
    }

    TtlResult persist(uint64_t h, Slice key) {
#if TOMO_STRICT_BUILD
        strict_mark_member(h);  // TTL membership (INFO keyspace expires)
#endif
        KvObj* old = find(h, key);
        if (!old) return TtlResult::Missing;
        if (deadline(h, old) < 0) return TtlResult::NoChange;
        if (__builtin_expect(read_local_enabled_, false))
            return rewrite_expire_read_local(h, old, kNoTtlDeadline);
        if constexpr (!kSingleDatabase) storesize_deadline(old, kNoTtlDeadline);
        old->set_expire_at_ms(kNoTtlDeadline);
        untrack_expire(h, key);
        return TtlResult::Updated;
    }

    TtlResult persist_notify(uint64_t h, Slice key, FlatNotifySink* sink) {
#if TOMO_STRICT_BUILD
        strict_mark_member(h);  // TTL membership (INFO keyspace expires)
#endif
        KvObj* old = find_notify(h, key, sink);
        if (!old) return TtlResult::Missing;
        if (deadline(h, old) < 0) return TtlResult::NoChange;
        if (__builtin_expect(read_local_enabled_, false))
            return rewrite_expire_read_local(h, old, kNoTtlDeadline);
        if constexpr (!kSingleDatabase) storesize_deadline(old, kNoTtlDeadline);
        old->set_expire_at_ms(kNoTtlDeadline);
        untrack_expire(h, key);
        return TtlResult::Updated;
    }

    void note_maintenance_time(uint64_t action, uint64_t service) {
        auto& stats = *storesize_state();
        if (std::exchange(stats.use_walk.stepped, false)) note_walk_time(action);
        StoreSizeState::peak(stats.action_ns, action);
        StoreSizeState::peak(stats.service_ns, service);
        stats.actions.store(stats.actions.load(std::memory_order_relaxed) + 1,
                            std::memory_order_relaxed);
    }

    // A walk over the keys for the bits in their headers has something to do: for the names of the
    // steps, as far as the uses call for it, or for first LFU counts (configure_eviction).
    bool score_walk_due() const { return storesize_state()->score_walk || use_walk_due(); }
    bool use_walk_due() const {
        if (open_use_ == kNoSteps) return false;
        const auto& state = *storesize_state();
        if (state.uses.starting_over())
            return true;  // until then victims are chosen as good as at random
        if (!state.uses.walking()) return state.uses.walk_wanted();
        return double(state.use_walk.at) <=
               state.uses.walk_due(cached_now_ms_) * double(state.use_walk.all());
    }
    // One step of it, for an owner whose active expiry is switched off (active_expire takes it otherwise).
    uint32_t score_step() {
        if (!score_walk_due()) return 0;
        walk_scores();
        return 1;
    }
    // The earliest bucket is a service opportunity. A cascade need not
    // touch a resident key. INT64_MAX deadlines never wrap into the past.
    int64_t next_expiry_ms() const {
        // One test for both: every pass of the owner asks every shard.
        if (__builtin_expect(snapshot_active_ | collections_changing_, false))
            return snapshot_active_ ? capture_expiry_ms() : 0;
        if (rehashing() || expires_.migrating() || field_expires_.migrating()) return 0;
        return next_bucket_ms(std::min(expires_.next(), field_expires_.next()));
    }
    // During a capture the second table is the frozen image: no migration to work on, but there can be
    // a copy. A deadline that came up for a key ahead of the cursor is due when the cursor has passed it.
    [[gnu::noinline]] int64_t capture_expiry_ms() const {
        if (copying() || expires_.migrating() || field_expires_.migrating()) return 0;
        const uint64_t passed = capture_passed();
        return next_bucket_ms(std::min(expires_.next(passed), field_expires_.next(passed)));
    }
    int64_t next_bucket_ms(uint64_t at) const {
        if (at >= INT64_MAX || client_pause_expiry_held() || !read_retirement_available())
            return INT64_MAX;
#if TOMO_STRICT_BUILD
        if (strict_expiry_pinned_shard()) return INT64_MAX;
#endif
        return static_cast<int64_t>(at);
    }
    // The same time while a unit of strict order keeps every key of this shard (strict_expiry_pin). The unit
    // lets go when this owner clears its record away, and nobody announces that. So the owner looks when the
    // time has come, and then every ms, as it does for a single key that is kept (calendar_step).
    int64_t kept_expiry_ms() const {
#if TOMO_STRICT_BUILD
        if (__builtin_expect(strict_expiry_pinned_shard(), false) && !client_pause_expiry_held() &&
            read_retirement_available()) {
            const uint64_t at =
                snapshot_active_
                    ? std::min(expires_.next(capture_passed()), field_expires_.next(capture_passed()))
                    : std::min(expires_.next(), field_expires_.next());
            if (at < INT64_MAX) return static_cast<int64_t>(at);
        }
#endif
        return INT64_MAX;
    }

    uint32_t active_expire(uint32_t budget) {
        // A zero TTL budget still advances an existing primary resize.
        if (budget) return calendar_steps(budget, false);
        if (snapshot_active_ && !copying()) return 0;
        if (rehashing())
            maintain_rehash();
        else if (collections_changing())
            table_move_step();
        else
            return 0;
        return 1;
    }
    // One halving fits a population that fell a little. After a large fall the next one follows.
    void maintain_rehash() {
        rehash_step();
        if (!rehashing()) maybe_start_shrink();
    }
    // Keys left, whichever way: by a command, their deadline, eviction, a flush. The slot table
    // and the calendar follow the population down as they follow it up, so a walk over either
    // costs a bounded number of slots per key. One place asks for all of them: where the smaller
    // count is published (Shard::publish_size).
    void follow_population() {
        maybe_start_shrink();
        expires_.fit();
    }

    uint32_t active_expire_fields(uint32_t budget) {
        const auto before = field_expired_;
        calendar_steps(budget, true);
        return static_cast<uint32_t>(field_expired_ - before);
    }

    uint64_t field_expired() const { return field_expired_; }

    // Pre-execution budget gate for growth commands (CmdFlags::DenyOom), redis-style: over-budget
    // shards evict (policy permitting) until under, else the command is refused. The mutation is
    // NOT sized -- like redis, one op may overshoot and the next gated op pays it back.
    // Capture still enforces admission, but frozen keys cannot be evicted.
    bool budget_admit(Slice protected_key) {
        if (!__builtin_expect(maxmemory_enabled_, false)) return true;
        return budget_admit_over_limit(protected_key);
    }
    // Stream-retirement context belongs to the armed eviction path. Keep its
    // register saves behind the maxmemory gate for ordinary writes.
    [[gnu::noinline, gnu::cold]] bool budget_admit_over_limit(Slice protected_key) {
        // No replacement credit here. The protected key can grow in place.
        // As in Redis such a command is served unless the server is above its limit. In a full
        // server most stores use exactly their lease: nothing is missing then, but a store that
        // could not pay its part of a debt has to ask whether the others can.
        const size_t held = charged_bytes();
        if (held < maxmemory_limit_) return true;
        if (held == maxmemory_limit_) {
            const auto* const budget = storesize_state()->lease.budget;
            if (has_evictable() || !budget || !budget->debt()) return true;
        }
        return admit_over_lease(
            protected_key, [&](ViewCharge charge) { return charged_bytes(charge); }, nullptr, 0,
            held);
    }

    // A script takes its budget once, at its start, and then runs without a limit. An empty server is
    // never above its limit, so ask here what the first insert would ask: is there room for any key?
    // (Of the server's limit. An empty store has no lease yet, and that is no reason to refuse.)
    bool script_admit(Slice protected_key) {
        if (!__builtin_expect(maxmemory_enabled_, false)) return true;
        const auto* const budget = storesize_state()->lease.budget;
        const uint64_t cap =
            budget ? budget->limit.load(std::memory_order_relaxed) : maxmemory_limit_;
        if (cap < kSlotOverheadPerKey + sizeof(KvObj)) return let_in() || refuse_over_budget();
        return budget_admit_over_limit(protected_key);
    }

    // Cold owner maintenance, separate from per-command admission.
    bool eviction_due() const { return maxmemory_enabled_ && charged_bytes() > maxmemory_limit_; }
    uint32_t evict_over_limit(uint64_t* tour = nullptr);
    struct TurnEviction;

    // Owner insertion/replacement; takes ownership of o on Inserted and retires displaced
    // objects. The caller supplies matching hash/key and any required snapshot pre-image.
    // Armed calls delegate to release publication/QSBR. A refusal leaves o with the caller.
    // Price the real reservations before either slot publisher can displace
    // its predecessor. Snapshot and loan protections apply to both paths.
    // Inserted: everything is there, the caller may take the slot.
    InsertResult prepare_insert(uint64_t h, KvObj* o, bool moves_collection = false) {
        const bool filing = o->expire_at_ms() >= 0 || o->is_type(Type::Hash);
        if (filing && !prepare_expiries(h, o)) return InsertResult::Failed;
        if (__builtin_expect(maxmemory_enabled_, false) && !admit_insert(h, o, moves_collection)) {
            if (filing) restore_expiries(h, o->key());
            return InsertResult::MaxmemoryOom;
        }
        // A resize, shedding or eviction can spend the earlier preflight.
        if (__builtin_expect(read_local_enabled_, false)) {
            const auto* prior = find_resident(h, o->key());
            if (prior && !read_retirement_available(prior, moves_collection)) {
                if (filing) restore_expiries(h, o->key());
                return InsertResult::Failed;
            }
        }
        if (maxmemory_enabled_) install_meta(h, o);
        return InsertResult::Inserted;
    }

    // A reply sends the bytes of this value: it lives until the client has taken them.
    bool lent(const KvObj* value) const {
        return outstanding_borrows_ && value->is_type(Type::String) && !value->is_int() &&
               is_borrowed(value->str_data());
    }

    [[gnu::noinline]] bool admit_insert(uint64_t h, const KvObj* o, bool moves_collection) {
        const Slice key = o->key();
        size_t held = 0;       // of the resident: stays charged when it is replaced
        size_t displaced = 0;  // of that: only until local readers are done with it
        if (outstanding_borrows_ || read_local_enabled_) {
            const auto* old = find_resident(h, key);
            // With local readers the resident that is replaced stays charged to this store until
            // they are done with it (retire_read_local_value); a moved collection leaves only
            // its header behind.
            if (old && lent(old))
                held = kvobj_size(old);
            else if (old && read_local_enabled_ && !moves_collection)
                held = displaced = kvobj_charged_size(old);
        }
        // projected_bytes deducts the resident. Cancel that credit for a
        // loan, without transferring ownership until the actual retirement.
        size_t bytes;
        if (__builtin_add_overflow(kvobj_size(o), held, &bytes)) return false;
        return make_room_for(key, bytes, displaced);
    }

    InsertResult insert(uint64_t h, KvObj* o) {
#if TOMO_STRICT_BUILD
        StrictMemberMark strict_mark(*this, h);
#endif
        if (__builtin_expect(read_local_enabled_, false)) return insert_read_local(h, o);
        // Admission makes room in every state, a snapshot included. Without memory for that, a key
        // that already holds a slot is still replaced; its old-table copy was owed one.
        if (!maybe_start_grow() && !atomic_find_physical(h, o->key())) return InsertResult::Failed;
        if (const auto ready = prepare_insert(h, o); ready != InsertResult::Inserted) return ready;
        // Evict any copy still in the old table FIRST, or it outlives a later delete of the new one
        // and the key resurrects — see the header.
        if (rehashing()) {
            bool expired = false;
            if (erase_in(1, h, o->key(), &expired, o) && expired && expired_counter_)
                owner_increment(*expired_counter_);
            if (!insert_into(0, h, o, true)) return InsertResult::Failed;
            copy_new(h, o);
            return InsertResult::Inserted;
        }
        return insert_into(0, h, o, true) ? InsertResult::Inserted : InsertResult::Failed;
    }

    InsertResult insert_notify(uint64_t h, KvObj* o, FlatNotifySink* sink) {
        KvObj* candidate = find_in(0, h, o->key());
        if (!candidate && rehashing()) candidate = find_in(1, h, o->key());
        const bool expired = candidate && deadline_elapsed(h, candidate, cached_now_ms_);
        const bool report_new = !candidate || expired;
        if (expired) notify_emit(sink, NOTIFY_EXPIRED, NotifyEventId::Expired, candidate->key());
        const InsertResult result = insert(h, o);
        if (result == InsertResult::Inserted && report_new)
            notify_emit(sink, NOTIFY_NEW, NotifyEventId::New, o->key());
        return result;
    }

    bool erase(uint64_t h, Slice key) {
#if TOMO_STRICT_BUILD
        StrictMemberMark strict_mark(*this, h);
#endif
        if (__builtin_expect(read_local_enabled_, false)) return erase_read_local(h, key);
        if (rehashing() && !snapshot_active_) rehash_step();
        bool expired = false;
        if (erase_in(0, h, key, &expired)) {
            maybe_start_shrink();
            if (expired && expired_counter_) owner_increment(*expired_counter_);
            return !expired;
        }
        if (rehashing() && erase_in(1, h, key, &expired)) {
            maybe_start_shrink();
            if (expired && expired_counter_) owner_increment(*expired_counter_);
            return !expired;
        }
        return false;
    }

    // Redis dbDelete removes a resident regardless of its deadline. STORE and
    // FLUSH use this owner-only path: no expiry event, AOF DEL, or expiry count.
    // erase_in retains the ordinary snapshot/QSBR retirement rules.
    bool erase_resident(uint64_t h, Slice key) {
#if TOMO_STRICT_BUILD
        StrictMemberMark strict_mark(*this, h);
#endif
        if (erase_in(0, h, key) || (rehashing() && erase_in(1, h, key))) {
            maybe_start_shrink();
            return true;
        }
        return false;
    }

    // Delete every key of one database in this step, without events. No deletion here starts a
    // resize, so one walk meets them all.
    void erase_database(uint8_t physical) {
        const auto erase_key = [&](KvObj* object) {
            if (object->key_namespace() != physical) return;
            const Slice key = object->key();
            const uint64_t hash = hash_key(key);
            if (!erase_in(0, hash, key) && rehashing()) erase_in(1, hash, key);
        };
        uint64_t cursor = 0;
        do cursor = scan_database(physical, cursor, UINT32_MAX, erase_key, false);
        while (cursor);
        maybe_start_shrink();
    }

    bool erase_notify(uint64_t h, Slice key, FlatNotifySink* sink,
                      EraseEvent event = EraseEvent::Del) {
        KvObj* candidate = find_in(0, h, key);
        if (!candidate && rehashing()) candidate = find_in(1, h, key);
        if (candidate) {
            const bool expired = deadline_elapsed(h, candidate, cached_now_ms_);
            if (expired)
                notify_emit(sink, NOTIFY_EXPIRED, NotifyEventId::Expired, candidate->key());
            else if (event == EraseEvent::Del)
                notify_emit(sink, NOTIFY_GENERIC, NotifyEventId::Del, candidate->key());
            else if (event == EraseEvent::Evicted)
                notify_emit(sink, NOTIFY_EVICTED, NotifyEventId::Evicted, candidate->key());
        }
        return erase(h, key);
    }

    template <typename Fn>
    void for_each(Fn&& fn) const {
        for (int t = 0; t < 2; t++)
            if (tab_[t])
                for (uint32_t i = 0; i < cap_[t]; i++)
                    if (KvObj* o = visible_ptr(t, i, tab_[t][i])) fn(o);
    }

    // Every key is gone at once: the steps begin anew.
    void clear_uses() {
        auto& state = *storesize_state();
        state.uses.reset();
        if (open_use_ == kNoSteps) return;
        state.uses.start(cached_now_ms_, 0, use_choice());
        publish_uses();
    }

    // FLUSH is intentionally proportional to the table capacity it discards. Borrowed string
    // values move to the borrow retirement list, so a send already in flight remains valid.
    void clear() {
        if (atomic_pending_ && !read_local_enabled_) atomic_trim_spares(0);
#if TOMO_STRICT_BUILD
        strict_mark_epoch();
#endif
        if constexpr (kSingleDatabase)
            storesize_state()->expiry_cursor = 0;
        else
            storesize_clear();
        clear_flush_index();
        if (__builtin_expect(read_local_enabled_, false)) {
            clear_read_local();
            return;
        }
        // Allocate the small replacement (clear_capacity()) before touching either live table. If
        // that cold allocation fails, retain and zero table 0 after retiring its objects; FLUSH
        // still has a valid empty table and never exposes a half-demoted state.
        FlushIndex next;
        uint64_t* fresh = slot_promises() ? nullptr : allocate_table(clear_capacity(), next);
        expires_.clear();
        for (int t = 0; t < 2; t++) {
            if (!tab_[t]) continue;
            for (uint32_t i = 0; i < cap_[t]; i++)
                if (KvObj* o = ptr_of(tab_[t][i])) retire_obj(o);
            if (t == 0 && !fresh) {
                std::memset(tab_[0], 0,
                            static_cast<size_t>(static_cast<uint64_t>(cap_[0]) * sizeof(uint64_t)));
                live_[0] = tombs_[0] = 0;
                continue;
            }
            flush_index(t) = {};
            std::free(tab_[t]);
            tab_[t] = nullptr;
            cap_[t] = mask_[t] = live_[t] = tombs_[t] = 0;
        }
        field_expires_.clear();
        field_ttl_gate_ = 0;
        field_ttl_index_incomplete_ = false;
        rehash_pos_ = 0;
        clear_uses();
        if (fresh) {
            flush_index(0) = std::move(next);
            install_empty_table(0, fresh, clear_capacity());
        }
    }

    // FLUSH after its scatter gate has prepared every frozen pre-image.  Preserve both table
    // allocations and their slot numbering until the capture walker releases its cursor; turn all
    // live entries into ordinary tombstones instead of freeing the tables as clear() does.
    void clear_during_snapshot() {
#if TOMO_STRICT_BUILD
        strict_mark_epoch();
#endif
        if constexpr (kSingleDatabase)
            storesize_state()->expiry_cursor = 0;
        else
            storesize_clear();
        clear_flush_index();
        if (__builtin_expect(read_local_enabled_, false)) {
            clear_during_snapshot_read_local();
            return;
        }
        expires_.clear();
        for (int t = 0; t < 2; t++) {
            if (!tab_[t]) continue;
            for (uint32_t i = 0; i < cap_[t]; i++) {
                if (KvObj* object = ptr_of(tab_[t][i])) {
                    retire_obj(object);
                    tab_[t][i] = kTombBit;
                    live_[t]--;
                    tombs_[t]++;
                }
            }
        }
        field_expires_.clear();
        field_ttl_gate_ = 0;
        field_ttl_index_incomplete_ = false;
        clear_uses();
    }

#include "flatstore_random.inc"

    // The cursor is a bit-reversed HOME index (see scan_cursor_next above), not a physical slot and
    // not a table selector -- there is nothing left in it that a resize can invalidate. One step
    // covers a whole logical home bucket, which under linear probing is the run of non-EMPTY slots
    // starting at that home, so a key's probe displacement no longer decides whether it is seen.
    // While a rehash is draining, the step covers the smaller table's home AND every home in the
    // larger table that expands from it before the cursor moves, exactly as Redis does.
    // `count` bounds the HOMES of one step, and ten times as many examined SLOTS where tombstones
    // stretch the probe runs. That is a bound on work, not on what the step yields: a table can be
    // as good as empty (the first capacity of a shard, or the capacity a flush leaves), and then
    // `count` homes hold no key at all. A walker that has to deliver a number of KEYS, as the
    // SCAN command does, therefore says itself when it has enough: if the visitor has `full()`, it
    // is asked after every home, and the step ends at the first home where it answers true. A home
    // is always seen whole, so the cursor stays valid.
    // `expire_on_visit` distinguishes the two legitimate walkers. SCAN/KEYS keep redis semantics:
    // a visited dead key is logically expired on the spot (event, AOF delete, erase). ACCOUNTING
    // walks (the LB bucket-byte census) must pass false: they run from the executor loop at census
    // cadence, not inside any logical operation. Expiring there could physically delete a
    // key between MGET fan-out fragments, outside their pinned cut, and tear the logical read.
    template <typename Fn>
    uint64_t scan(uint64_t cursor, uint32_t count, Fn&& fn, bool expire_on_visit = true,
                  uint64_t* progress = nullptr) {
        if (!tab_[0]) return 0;
        const uint64_t slot_budget = static_cast<uint64_t>(count) * 10;
        uint64_t homes = progress ? progress[0] : 0;
        uint64_t slots = progress ? progress[1] : 0;
        do cursor = scan_step(cursor, fn, expire_on_visit, homes, slots);
        while (cursor && homes < count && slots < slot_budget && !scan_full(fn));
        if (progress) {
            progress[0] = homes;
            progress[1] = slots;
        }
        return cursor;
    }

    // The walk through ONE database, for every command that goes through its keys: scan() with the
    // same cursor and bounds, which goes from key to key by the index of the database. It looks
    // into the home that a position has in each table, so its cost follows the keys, whatever the
    // sizes of the tables are. The visitor still sees a key of another database that has the same
    // position. A database without a complete index is walked through the table. Both kinds of step
    // pass the positions in the same order, so a walk can change between them at any time.
    template <typename Fn>
    uint64_t scan_database(uint8_t physical, uint64_t cursor, uint32_t count, Fn&& fn,
                           bool expire_on_visit = true, uint64_t* progress = nullptr) {
        if constexpr (kSingleDatabase) {
            return scan(cursor, count, fn, expire_on_visit, progress);
        } else {
            // With no expiry a read cannot change the index or the population in this
            // turn. Check once for the ordinary dense table, instead of once per home.
            if (!expire_count() && dense_database(owner_database_keys(physical)) &&
                !database_index(physical))
                return scan(cursor, count, fn, expire_on_visit, progress);
            const uint64_t slot_budget = static_cast<uint64_t>(count) * 10;
            uint64_t homes = progress ? progress[0] : 0;
            uint64_t slots = progress ? progress[1] : 0, by_table = 0;
            do {
                if (!owner_database_keys(physical)) {  // a visit can delete the last key
                    cursor = 0;
                    break;
                }
                const DbIndex* const index = database_index(physical);
                if (!index || !index->complete()) {
                    const uint64_t before = slots;
                    cursor = scan_step(cursor, fn, expire_on_visit, homes, slots);
                    by_table += slots - before;
                    continue;
                }
                const uint64_t at = index->next(scan_cursor_position(cursor));
                if (at == DbIndex::kEnd) {
                    cursor = 0;
                    break;
                }
                const uint32_t position = static_cast<uint32_t>(at);
                for_each_at(position, [&](int t, uint32_t, uint64_t hash, KvObj* object) {
                    scan_visit(t, hash, object, fn, expire_on_visit);
                });
                homes += rehashing() ? 2 : 1;
                ++slots;
                cursor = scan_position_cursor(position + 1);  // 0 after the last position
            } while (cursor && homes < count && slots < slot_budget && !scan_full(fn));
            const uint32_t keys = owner_database_keys(physical);
            if (by_table && keys && !dense_database(keys)) see_slots(physical, by_table);
            if (progress) {
                progress[0] = homes;
                progress[1] = slots;
            }
            return cursor;
        }
    }

    // The place of a key in the order in which cursors pass the homes, and of a cursor in it. The
    // home of a key is the low bits of its mixed hash, as many as the table has; the position
    // takes 32 of them, more than any table has, in reversed order.
    static uint32_t scan_position(uint64_t hash) {
        return scan_cursor_position(static_cast<uint32_t>(mix64(hash)));
    }
    static uint32_t scan_cursor_position(uint64_t cursor) {
        return static_cast<uint32_t>(scan_cursor_reverse_bits(static_cast<uint32_t>(cursor)) >> 32);
    }
    static uint64_t scan_position_cursor(uint32_t position) {
        return scan_cursor_reverse_bits(position) >> 32;
    }

    // Every key at one position, by the run of slots that starts at its home in either table.
    // visit(table, slot, hash, object) may delete the object.
    template <typename Visit>
    void for_each_at(uint32_t position, Visit&& visit) {
        const uint32_t home = static_cast<uint32_t>(scan_position_cursor(position));
        for (int t = 0; t < 2; ++t) {
            if (!tab_[t]) continue;
            uint32_t i = home & mask_[t];
            for (uint32_t probes = 0; probes <= cap_[t] && tab_[t][i];
                 ++probes, i = (i + 1) & mask_[t]) {
                KvObj* const object = visible_ptr(t, i, tab_[t][i]);
                if (!object) continue;
                const uint64_t hash = hash_key(object->key());
                if (scan_position(hash) == position) visit(t, i, hash, object);
            }
        }
    }

    // One step of a walk: the homes that `cursor` stands for in both tables. Returns the next one.
    template <typename Fn>
    uint64_t scan_step(uint64_t cursor, Fn& fn, bool expire_on_visit, uint64_t& homes,
                       uint64_t& slots) {
        if (!rehashing()) {
            slots += scan_home(0, static_cast<uint32_t>(cursor) & mask_[0], fn, expire_on_visit);
            homes++;
            return scan_cursor_next(cursor, mask_[0]);
        }
        if (mask_[0] == mask_[1]) {
            // Same-size rebuild (tombstone reclaim): identical homes, so one visit each.
            const uint32_t home = static_cast<uint32_t>(cursor) & mask_[0];
            slots += scan_home(0, home, fn, expire_on_visit);  // separate statements: both
            slots += scan_home(1, home, fn, expire_on_visit);  // emit, order must be defined
            homes += 2;
            return scan_cursor_next(cursor, mask_[0]);
        }
        const int small = cap_[0] < cap_[1] ? 0 : 1;  // grow puts the old table in 1,
        const int large = small ^ 1;                  // shrink puts it in 0
        const uint64_t small_mask = mask_[small];
        const uint64_t large_mask = mask_[large];
        slots += scan_home(small, static_cast<uint32_t>(cursor & small_mask), fn, expire_on_visit);
        homes++;
        do {
            slots +=
                scan_home(large, static_cast<uint32_t>(cursor & large_mask), fn, expire_on_visit);
            homes++;
            cursor = scan_cursor_next(cursor, large_mask);
        } while (cursor & (small_mask ^ large_mask));
        return cursor;
    }
    template <typename Fn>
    static bool scan_full(const Fn& fn) {
        if constexpr (requires { fn.full(); })
            return fn.full();
        else
            return false;
    }

    // Warm the slots this key will probe, for a whole batch before any of it executes, so the DRAM
    // round trips overlap. A plain prefetch pass, not an AMAC-style interleaved state machine.
    void prefetch(uint64_t h) const {
        if (tab_[0]) __builtin_prefetch(&tab_[0][slot_start(0, h)], 0, 3);
        if (tab_[1]) __builtin_prefetch(&tab_[1][slot_start(1, h)], 0, 3);
    }

    // Then asks for the object that a key probably names (the first slot with its tag). Owner-only.
    // The pointer is a hint. It lives until a command, an expiry, a migration or a reclamation runs
    // on this owner.
    KvObj* prefetch_object(uint64_t h) const {
        for (int t = 0; t < 2; ++t) {
            if (!tab_[t]) continue;
            uint32_t i = slot_start(t, h);
            for (uint32_t probe = 0; probe < std::min(8u, cap_[t]); ++probe) {
                const uint64_t word = tab_[t][i];
                if (!word) break;
                KvObj* o = visible_ptr(t, i, word);
                if (o && tag_of_word(word) == tag_of(h)) {
                    __builtin_prefetch(o, 0, 3);
                    __builtin_prefetch(reinterpret_cast<const char*>(o) + kObjectHint / 2, 0, 3);
                    return o;  // A collision is still a live owner object; hints need no lookup.
                }
                i = (i + 1) & mask_[t];
            }
        }
        return nullptr;
    }

    // A write of a key with a deadline goes on to the key's entry in the calendar. So does probably the
    // write of a new key where most keys have a deadline.
    bool calendar_ahead(const KvObj* object) const {
        return object ? object->has_ttl() : expires_.size() > size() / 2;
    }
    bool ask_calendar(uint64_t h, uint32_t step, const void*& at) const {
        return expires_.ask(h, step, at);
    }

    static constexpr uint32_t kObjectHint = 128;  // what prefetch_object asks for
    // And of a value, whatever block it is in: the lines that come while the processor's own
    // prefetcher has not seen the copy yet. It fetches the rest of a longer value by itself.
    static constexpr uint32_t kValueHint = 1024;
    // And the rest of a value that lies in its object's block, to be read or to be written over.
    static void prefetch_embedded_value(const KvObj* o, bool write) {
        if (o->encoding() == Enc::Int || o->encoding() == Enc::Extern) return;
        const char* const line = reinterpret_cast<const char*>(o);
        const uint32_t bytes = sizeof(KvObj) + o->klen8 + std::min(o->vlen, kValueHint);
        for (uint32_t at = kObjectHint; at < bytes; at += 64)
            if (write)
                __builtin_prefetch(line + at, 1, 3);
            else
                __builtin_prefetch(line + at, 0, 3);
    }

#ifndef TOMO_RLWRITE_NO_SWEEP
    // A write under local reads builds a new object and retires the old one: it reads the
    // old header and key and never the old value. Kept out of line so that the ordinary
    // sweep below stays small enough to be inlined into the batch loop, as it was before
    // this arm existed (measured: inline in the caller it is 43 cycles per SET cheaper).
    __attribute__((noinline)) void prefetch_weave_armed_write(KvObj* o) const {
        if (!o) return;
        // Only the old header/key is consumed by immutable replacement. In
        // particular do not follow the old external value pointer here.
        const Slice old_key = o->key();
        const uintptr_t first = reinterpret_cast<uintptr_t>(old_key.p) & ~uintptr_t(63);
        const uintptr_t end = reinterpret_cast<uintptr_t>(old_key.p) + old_key.n;
        for (uintptr_t at = first; at < end; at += 64) {
            __builtin_prefetch(reinterpret_cast<const void*>(at), 0, 3);
#ifdef TOMO_RLWRITE_KEY_WITNESS
            TOMO_RLWRITE_KEY_WITNESS(reinterpret_cast<const void*>(at));
#endif
            read_local_store_state_armed().retire_sink.block_cache->count(KvBlockCache::KeyHints);
        }
    }
#endif

    void prefetch_weave_value(KvObj* o, Slice key, bool write, uint32_t replacement_length,
                              uint64_t& lines, uint64_t& writes) const {
#ifndef TOMO_RLWRITE_NO_SWEEP
        if (__builtin_expect(write && read_local_enabled_, 0)) {
            prefetch_weave_armed_write(o);
            return;
        }
#endif
        if (!o || !o->is_type(Type::String) || o->encoding() == Enc::Int) return;
        const bool intent =
            write && !read_local_enabled_ && o->encoding() == Enc::Extern &&
            (o->flags & KvObjFlags::OwnsExtern) && !o->has_ttl_slot() && replacement_length &&
            good_size(replacement_length) == good_size(o->vlen) && o->key().key_eq(key);
        const Slice value = o->str_value();
        // Bound the weave sweep independently of the boot prefix.
        const uintptr_t first = reinterpret_cast<uintptr_t>(value.p) & ~uintptr_t(63);
        const uintptr_t end = reinterpret_cast<uintptr_t>(value.p) + value.n;
        for (unsigned line = 0; line < (kValueHint + 63u) / 64u + 1u && first + line * 64 < end;
             ++line) {
            const void* address = reinterpret_cast<const void*>(first + line * 64);
            if (intent) {
                __builtin_prefetch(address, 1, 3);
                ++writes;
            } else
                __builtin_prefetch(address, 0, 3);
            ++lines;
        }
    }

    // One hash for the whole server: the router takes its bucket from the low bits and FlatStore
    // mixes for its index, so both must agree and it lives here. Word-at-a-time, because FNV-1a
    // costs one DEPENDENT multiply per byte and a 20-character key is then a 20-long chain.
    static uint64_t hash_key(Slice k) {
        if (g_hash_kind == HashKind::SipHash12)
            return siphash12(k.p, k.n) ^ (uint64_t{k.ns} * 0x9e3779b97f4a7c15ULL);
        return hash_key_mix(k);
    }

    static uint64_t hash_key_mix(Slice k) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(k.p);
        uint32_t n = k.n;
        uint64_t h = (0x9e3779b97f4a7c15ULL ^ (k.identity() * 0xff51afd7ed558ccdULL)) ^ g_hash_seed;
        auto rd8 = [](const uint8_t* q) {
            uint64_t v;
            std::memcpy(&v, q, 8);
            return v;
        };
        auto rd4 = [](const uint8_t* q) {
            uint32_t v;
            std::memcpy(&v, q, 4);
            return v;
        };
        while (n >= 8) {
            h = mix64(h ^ rd8(p));
            p += 8;
            n -= 8;
        }
        if (n >= 4) {
            h = mix64(h ^ ((static_cast<uint64_t>(rd4(p)) << 32) | rd4(p + n - 4)));
        } else if (n) {
            uint64_t t = p[0];
            t = (t << 16) | (static_cast<uint64_t>(p[n >> 1]) << 8) | p[n - 1];
            h = mix64(h ^ t);
        }
        return mix64(h);
    }

private:
    [[gnu::noinline, gnu::cold]] void destroy_storesize();
    StoreReclaimState* storesize_state() const;
    void publish_field_ttl_attention() const noexcept;
    // `t` and `slot`: where a key came into the table or leaves it. A value replaced in its slot
    // needs none.
    void storesize_replace(const KvObj* before, const KvObj* after, int t = 0, uint32_t slot = 0);
    void storesize_deadline(const KvObj* object, int64_t deadline);
    void storesize_clear(int physical = -1, bool detached = false);
    void refresh_field_ttl_gate() {
        // Once registration was lost, the count is no longer exact until FLUSH. Preserve a
        // positive gate without reporting an artificial UINT32_MAX population through INFO.
        field_ttl_gate_ = std::max(field_expires_.visible(), uint32_t{field_ttl_index_incomplete_});
    }
    static constexpr uint32_t kSnapshotRecordTag = 0x44434552;  // "RECD", little endian
    static constexpr uint32_t kSnapshotRecordHeader = 32;

    // Calendar membership follows logical volatility. A retained physical
    // slot on a persisted key carries no filing.
    enum Maintenance : unsigned {
        Key,
        Field,
        KeyMove,
        FieldMove,
        PrimaryMove,
        TableMove,
        Score,
        Classes
    };

    // One step for a collection between two tables, and its new size. False: it is done.
    bool table_change_step(TableStep step, KvObj* object) {
        const size_t before = kvobj_charged_size(object);
        const bool more = step(object);
        note_object_size_change(before, kvobj_charge(object));
        return more;
    }
    void table_move_step() {
        auto& names = storesize_state()->changing;
        if (!names.empty()) {
            const auto& name = names.back();
            const Slice key(name.key.data(), static_cast<uint32_t>(name.key.size()), name.ns);
            KvObj* object = atomic_find_physical(name.hash, key);
            if (object && table_change_step(name.step, object)) return;
            names.pop_back();
        }
        collections_changing_ = !names.empty();
    }
    uint32_t calendar_steps(uint32_t budget, bool fields_only) {
        const auto now = static_cast<uint64_t>(std::max<int64_t>(0, cached_now_ms_));
        bool held = client_pause_expiry_held();
#if TOMO_STRICT_BUILD
        held |= strict_expiry_pinned_shard();
#endif
        auto& cursor = storesize_state()->expiry_cursor;
        uint32_t work = 0;
        if (snapshot_active_) unpark_deadlines(capture_passed());
        while (work < budget) {
            const bool ready[] = {!fields_only && !held && expires_.next(0) <= now,
                                  !held && field_expires_.next(0) <= now,
                                  !fields_only && expires_.migrating(),
                                  field_expires_.migrating(),
                                  !fields_only && rehashing() && (!snapshot_active_ || copying()),
                                  !fields_only && collections_changing() && !snapshot_active_,
                                  !fields_only && score_walk_due()};
            unsigned action = cursor;
            while (!ready[action]) {
                action = (action + 1) % Classes;
                if (action == cursor) return work;
            }
            cursor = (action + 1) % Classes;
            ++work;
            switch (action) {
                case Score:
                    walk_scores();
                    break;
                case KeyMove:
                    expires_.maintain();
                    break;
                case FieldMove:
                    field_expires_.maintain();
                    break;
                case TableMove:
                    table_move_step();
                    break;
                case PrimaryMove: {
                    const auto before = rehash_pos_;
                    const auto from = cap_[1];
                    const bool copied = copying();  // it moves on whatever happens
                    maintain_rehash();
                    if (!copied && cap_[1] == from && before == rehash_pos_) return work - 1;
                    break;
                }
                default:
                    if (!read_retirement_available()) return work;
                    calendar_step(action == Field, now);
            }
        }
        return work;
    }

    void walk_scores() {
        auto& state = *storesize_state();
        if (!state.score_walk) return walk_uses();
        state.score_cursor = scan(
            state.score_cursor, 1,
            [&](KvObj* o) {
                if (old_count(o)) write_score(o, kFirstFrequency);
            },
            false);
        state.score_walk = state.score_cursor != 0;
        if (!state.score_walk && !state.scores_given.empty()) state.scores_given = {};
    }

    void calendar_step(bool fields, uint64_t now) {
        auto& calendar = fields ? field_expires_ : expires_;
        auto* e = calendar.step(now);
        if (!e) return;  // one cascade or an earlier appointment
        const uint64_t h = e->hash();
        const Slice name = e->key();
        const auto bound = reap_bound();
        if (e->reserved || atomic_needs_version(h, name) ||
#if TOMO_STRICT_BUILD
            strict_expiry_pinned(h) ||
#endif
            bound < 0 || e->when > static_cast<uint64_t>(bound)) {
            calendar.refile(e, now + 1);
            return;
        }
        if (!capture_done_with(h, name)) {  // until the cursor has passed its part of the table
            calendar.park(e, capture_part(h, name));
            return;
        }
        KvObj* o = atomic_find_physical(h, name);
        const int64_t at = fields ? field_deadline(o) : deadline(h, o);
        if (at < 0) {
            if (fields)
                untrack_fields(h, name);
            else
                untrack_expire(h, name);
            return;
        }
        if (!read_retirement_available(o)) {
            calendar.refile(e, now + 1);
            return;
        }
        const Slice key = o->key();
        if (uint64_t(at) + !fields != e->when) {
            if (fields)
                note_field_ttl(h, o);
            else
                (void)track_expire(h, o);
            return;
        }
        auto& stats = *storesize_state();
        StoreSizeState::peak(fields ? stats.field_overdue_ms : stats.key_overdue_ms, now - e->when);
        if (fields) {
            uint32_t reaped = 0;
            const size_t before = kvobj_charged_size(o);
            const bool empty = hash_ttl_active_reap(*this, o, bound, reaped);
            note_object_size_change(before, kvobj_charged_size(o));
            if (__builtin_expect(table_change_started != nullptr, false)) {
                if (empty)
                    table_change_started = nullptr;
                else
                    note_table_change(o);
            }
            if (!empty) {
                // A large hash with a coincident batch goes behind its peers.
                const auto next = field_deadline(o);
                if (next < 0)
                    untrack_fields(h, key);
                else
                    calendar.reschedule(e, next);
            }
            if (!reaped) return;
#if TOMO_STRICT_BUILD
            strict_mark_key(h);
#endif
            field_expired_ += reaped;
            notify_flat_store_emit(this, NOTIFY_HASH, NotifyEventId::Hexpired, key);
            if (!empty) {
                (void)aof_.record_post_image_buffered(*this, h, key);
                return;
            }
            (void)aof_.record_delete(key);
            notify_flat_store_emit(this, NOTIFY_GENERIC, NotifyEventId::Del, key);
        } else {
            notify_flat_store_emit(this, NOTIFY_EXPIRED, NotifyEventId::Expired, key);
            (void)aof_.record_delete(key);
        }
        if (erase_in(0, h, key) || (rehashing() && erase_in(1, h, key))) {
            if (!fields) {
                note_active_expire_reap(at);
                if (expired_counter_) owner_increment(*expired_counter_);
            }
        }
    }

    static int64_t field_deadline(const KvObj* o) {
        if (!o || !o->is_type(Type::Hash) || o->encoding() == Enc::Compact) return -1;
        const auto* ttls = static_cast<const HashVal*>(o->external_ptr())->ttls;
        return ttls && !ttls->empty() ? ttls->min_expire_ms() : -1;
    }
    bool track_deadline(uint64_t h, Slice key, int64_t at) {
        // Keys live through equality. Use unsigned arithmetic for INT64_MAX.
        return expires_.insert(h, key, uint64_t(at) + 1, cached_now_ms_);
    }
    bool track_expire(uint64_t h, const KvObj* object) {
        const auto at = object->expire_at_ms();
        if (at >= 0) return track_deadline(h, object->key(), at);
        untrack_expire(h, object->key());
        return true;
    }
    void untrack_expire(uint64_t h, Slice key) {
        if (expires_.size()) expires_.erase(h, key);
    }
    void untrack_fields(uint64_t h, Slice key) {
        if (field_expires_.size() && field_expires_.erase(h, key)) {
            refresh_field_ttl_gate();
            field_expires_.fit();
        }
    }

    // Both admissions and exchanges can happen in one owner pass. Withdraw
    // temporary registrations against the actual predecessor on failure.
    bool prepare_expiries(uint64_t h, const KvObj* object) {
        const int64_t field = field_deadline(object);
        if (field >= 0 && !reserve_field_ttl(h, object->key(), field)) return false;
        if (object->expire_at_ms() < 0 || track_expire(h, object)) return true;
        if (field >= 0) restore_expiries(h, object->key());
        return false;
    }
    void restore_expiries(uint64_t h, Slice key) {
        const auto* physical = atomic_find_physical(h, key);
        if (physical && physical->expire_at_ms() >= 0)
            (void)track_expire(h, physical);
        else
            untrack_expire(h, key);
        if (field_deadline(physical) >= 0)
            note_field_ttl(h, physical);
        else
            untrack_fields(h, key);
    }
    void displaced_expiries(uint64_t h, const KvObj* old, const KvObj* replacement) {
#if TOMO_STRICT_BUILD
        // Two exchanges that the number of keys does not show to a reader of the whole shard. Whether a key with
        // a deadline was still there depends on the clock of whoever looked: he may have found it gone, and now
        // it is back. And a SCAN with TYPE has judged the type.
        if (old->expire_at_ms() >= 0 || (replacement && old->type != replacement->type)) strict_mark_member(h);
#endif
        if (old->expire_at_ms() >= 0 && (!replacement || replacement->expire_at_ms() < 0))
            untrack_expire(h, old->key());
        if (old->is_type(Type::Hash) && field_expires_.size() && field_deadline(replacement) < 0)
            untrack_fields(h, old->key());
    }
    static bool register_new_deadline(uint64_t, const KvObj* object, int64_t deadline) {
        return deadline >= 0 && object->expire_at_ms() < 0;
    }

    // Owner-local resumable serializer state. value borrows the object until the write gate
    // or traversal finishes this record; header bytes and offsets belong to the cursor.
    // Hook/allocation errors set snapshot_failed_; budget or ready-chunk pressure pauses work.
    struct SnapshotRecordState {
        bool active = false;
        bool preimage = false;
        bool awaited = false;  // by a write: it does not stop for the file writer
        uint32_t slot = 0;
        uint8_t header[kSnapshotRecordHeader] = {};
        uint32_t header_offset = 0;
        uint32_t key_offset = 0;
        SnapshotSaveCursor value;
        SnapshotTypeHooks hooks{};
    };

    std::unique_ptr<SnapshotChunk> make_snapshot_chunk(uint32_t flags) {
        try {
            auto chunk = std::make_unique<SnapshotChunk>();
            chunk->sid = snapshot_shard_id_;
            chunk->sequence = snapshot_sequence_++;
            chunk->flags = flags;
            chunk->bytes.reserve(kSnapshotChunkBytes);
            return chunk;
        } catch (const std::bad_alloc&) {
            snapshot_failed_ = true;
            return nullptr;
        }
    }

    void snapshot_seal(uint32_t flags) {
        if (!snapshot_build_) return;
        snapshot_build_->flags |= flags;
        snapshot_charge(*snapshot_build_);
        snapshot_ready_.push(std::move(snapshot_build_));
    }

    uint32_t snapshot_emit(const uint8_t* source, uint32_t length, uint32_t& budget) {
        uint32_t emitted = 0;
        while (length && budget && !snapshot_paused() && !snapshot_failed_) {
            if (!snapshot_build_) snapshot_build_ = make_snapshot_chunk(0);
            if (!snapshot_build_) break;
            const uint32_t room =
                kSnapshotChunkBytes - static_cast<uint32_t>(snapshot_build_->bytes.size());
            const uint32_t take = std::min({length, budget, room});
            try {
                snapshot_build_->bytes.insert(snapshot_build_->bytes.end(), source, source + take);
            } catch (const std::bad_alloc&) {
                snapshot_failed_ = true;
                break;
            }
            source += take;
            length -= take;
            budget -= take;
            emitted += take;
            if (snapshot_build_->bytes.size() == kSnapshotChunkBytes) snapshot_seal(0);
        }
        return emitted;
    }

    bool snapshot_start_record(const KvObj* object, uint32_t slot, bool preimage) {
        SnapshotRecordState state;
        state.active = true;
        state.preimage = preimage;
        state.slot = slot;
        state.hooks = snapshot_type_hooks(static_cast<Type>(object->type));
        uint8_t encoding = 0;
        const SnapshotHookStatus status = state.hooks.begin_save(*object, state.value, encoding);
        if (status != SnapshotHookStatus::Ok) {
            snapshot_failed_ = true;
            return false;
        }
        snapshot_put_u32(state.header + 0, kSnapshotRecordTag);
        state.header[4] = object->type;
        state.header[5] = encoding;
        state.header[6] = object->key_namespace();
        state.header[7] = 0;
        snapshot_put_u32(state.header + 8, object->klen());
        snapshot_put_u32(state.header + 12, 0);
        snapshot_put_u64(state.header + 16, state.value.total);
        snapshot_put_u64(state.header + 24, static_cast<uint64_t>(object->expire_at_ms()));
        snapshot_record_ = std::move(state);
        return true;
    }

    // Owner-side continuation for snapshot_progress: emit header, key and value into the
    // owned chunk without file I/O. The active record must keep its borrowed object stable.
    // Budget exhaustion or a ready chunk pauses at saved offsets; invalid state, hook failure
    // or allocation failure sets snapshot_failed_. Completion marks the pre-image or advances
    // the cursor. Armed stores delegate to the release-store variant below.
    void snapshot_progress_record(uint32_t& budget) {
        if (__builtin_expect(read_local_enabled_, false)) {
            snapshot_progress_record_read_local(budget);
            return;
        }
        SnapshotRecordState& state = snapshot_record_;
        const KvObj* object = state.value.object;
        if (!state.active || !object) {
            snapshot_failed_ = true;
            return;
        }

        if (state.header_offset < kSnapshotRecordHeader) {
            const uint32_t emitted_bytes =
                snapshot_emit(state.header + state.header_offset,
                              kSnapshotRecordHeader - state.header_offset, budget);
            state.header_offset += emitted_bytes;
            if (state.header_offset != kSnapshotRecordHeader || snapshot_paused()) return;
        }
        if (state.key_offset < object->klen()) {
            const uint32_t emitted_bytes = snapshot_emit(
                reinterpret_cast<const uint8_t*>(object->key_ptr()) + state.key_offset,
                object->klen() - state.key_offset, budget);
            state.key_offset += emitted_bytes;
            if (state.key_offset != object->klen() || snapshot_paused()) return;
        }
        while (state.value.offset < state.value.total && budget && !snapshot_paused()) {
            if (!snapshot_build_) snapshot_build_ = make_snapshot_chunk(0);
            if (!snapshot_build_) return;
            const size_t room = kSnapshotChunkBytes - snapshot_build_->bytes.size();
            const size_t capacity = std::min<size_t>(room, budget);
            const size_t old_size = snapshot_build_->bytes.size();
            try {
                snapshot_build_->bytes.resize(old_size + capacity);
            } catch (const std::bad_alloc&) {
                snapshot_failed_ = true;
                return;
            }
            size_t written = 0;
            const SnapshotHookStatus status = state.hooks.read_save(
                state.value, snapshot_build_->bytes.data() + old_size, capacity, written);
            if (status != SnapshotHookStatus::Ok || written > capacity ||
                (written == 0 && state.value.offset < state.value.total)) {
                snapshot_build_->bytes.resize(old_size);
                snapshot_failed_ = true;
                return;
            }
            snapshot_build_->bytes.resize(old_size + written);
            budget -= static_cast<uint32_t>(written);
            if (snapshot_build_->bytes.size() == kSnapshotChunkBytes) snapshot_seal(0);
        }
        if (state.value.offset != state.value.total || snapshot_paused()) return;

        const bool preimage = state.preimage;
        const uint32_t slot = state.slot;
        snapshot_record_ = {};
        if (preimage)
            tab_[1][slot] |= kTombBit;
        else
            snapshot_pos_++;
    }

    void snapshot_finish_stream() {
        if (snapshot_finished_ || !snapshot_ready_.empty() || snapshot_record_.active) return;
        if (!snapshot_build_) snapshot_build_ = make_snapshot_chunk(0);
        if (!snapshot_build_) return;
        snapshot_seal(SnapshotFrameEnd);
        snapshot_finished_ = true;
    }

    // Owner-local wire borrow: ptr identifies bytes sent by IO; refs counts outstanding
    // releases. retired takes ownership after removal until unborrow drops the last ref.
    // The owner processes IO releases; this record itself provides no atomic publication.
    struct Borrow {
        const char* ptr;
        uint32_t refs;
        KvObj* retired;
        uint32_t readers = 0;          // of `refs`: paused readers (pin_text)
        TextVersions* text = nullptr;  // what writers keep for them
    };

    // borrows_ owns the reference registry; borrow, unborrow, overwrite checks and retirement
    // find entries by pointer identity. Repeated linear scans would make K registrations
    // quadratic and each lookup proportional to outstanding borrows.
    // borrow_idx_ optionally maps pointers to vector slots. borrows_ remains authoritative;
    // an unavailable/full index falls back to scanning. Below kBorrowIndexMin, no index is
    // built. Rebuild failure keeps a valid old index until insertion either succeeds or drops it.
    static constexpr uint32_t kNoBorrow = 0xffffffffu;  // also the empty-slot sentinel
    static constexpr uint32_t kBorrowTomb = 0xfffffffeu;
    static constexpr uint32_t kBorrowIndexMin = 32;

    static size_t borrow_hash(const char* ptr) {
        return static_cast<size_t>(mix64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr))));
    }

    uint32_t borrow_find(const char* ptr) const {
        if (borrow_idx_.empty()) {
            for (uint32_t i = 0; i < borrows_.size(); i++)
                if (borrows_[i].ptr == ptr) return i;
            return kNoBorrow;
        }
        const size_t mask = borrow_idx_.size() - 1;
        size_t pos = borrow_hash(ptr) & mask;
        for (size_t probes = 0; probes <= mask; probes++) {
            const uint32_t v = borrow_idx_[pos];
            if (v == kNoBorrow) return kNoBorrow;
            if (v != kBorrowTomb && borrows_[v].ptr == ptr) return v;
            pos = (pos + 1) & mask;
        }
        return kNoBorrow;
    }

    void borrow_index_release() {
        std::vector<uint32_t>().swap(borrow_idx_);
        borrow_tombs_ = 0;
    }

    void borrow_index_put(const char* ptr, uint32_t at) {
        if (borrow_idx_.empty()) return;
        const size_t cap = borrow_idx_.size();
        const size_t mask = cap - 1;
        size_t pos = borrow_hash(ptr) & mask;
        size_t first_tomb = cap;
        for (size_t probes = 0; probes < cap; probes++) {
            const uint32_t v = borrow_idx_[pos];
            if (v == kNoBorrow) {
                if (first_tomb != cap) {
                    pos = first_tomb;
                    borrow_tombs_--;
                }
                borrow_idx_[pos] = at;
                return;
            }
            if (v == kBorrowTomb) {
                if (first_tomb == cap) first_tomb = pos;
            } else if (borrows_[v].ptr == ptr) {
                borrow_idx_[pos] = at;
                return;
            }
            pos = (pos + 1) & mask;
        }
        borrow_index_release();  // full: cannot happen at the 70% rebuild trigger
    }

    void borrow_index_dropped(const char* ptr) {
        if (borrow_idx_.empty()) return;
        const size_t mask = borrow_idx_.size() - 1;
        size_t pos = borrow_hash(ptr) & mask;
        for (size_t probes = 0; probes <= mask; probes++) {
            const uint32_t v = borrow_idx_[pos];
            if (v == kNoBorrow) return;
            if (v != kBorrowTomb && borrows_[v].ptr == ptr) {
                borrow_idx_[pos] = kBorrowTomb;
                borrow_tombs_++;
                return;
            }
            pos = (pos + 1) & mask;
        }
    }

    bool borrow_index_rebuild() {
        uint64_t cap = 64;
        const uint64_t occupancy = static_cast<uint64_t>(borrows_.size());
        if (occupancy > UINT64_MAX / uint64_t{200}) return false;
        const uint64_t wanted = occupancy * uint64_t{200};
        for (;;) {  // land near 35% loaded
            if (cap > UINT64_MAX / uint64_t{70}) return false;
            if (cap * uint64_t{70} >= wanted) break;
            if (cap > static_cast<uint64_t>(borrow_idx_.max_size()) / 2) {
                return false;
            }
            cap *= uint64_t{2};
        }
        std::vector<uint32_t> fresh;
        try {
            fresh.assign(static_cast<size_t>(cap), kNoBorrow);
        } catch (const std::bad_alloc&) {
            return false;
        }
        const size_t mask = fresh.size() - 1;
        for (uint32_t i = 0; i < borrows_.size(); i++) {
            size_t pos = borrow_hash(borrows_[i].ptr) & mask;
            while (fresh[pos] != kNoBorrow) pos = (pos + 1) & mask;
            fresh[pos] = i;
        }
        borrow_idx_.swap(fresh);
        borrow_tombs_ = 0;
        return true;
    }

    void borrow_index_added(const char* ptr, uint32_t at) {
        if (borrow_idx_.empty()) {
            if (borrows_.size() < kBorrowIndexMin) return;  // short scan beats a hash
            (void)borrow_index_rebuild();                   // allocation failure stays scan mode
            return;
        }
        if ((static_cast<uint64_t>(borrows_.size()) + borrow_tombs_) * 100 >=
            static_cast<uint64_t>(borrow_idx_.size()) * 70) {
            if (borrow_index_rebuild()) return;
            // The old index remains valid on allocation failure and still has the trigger's 30%
            // headroom. Add this borrow there; borrow_index_put() falls back to scan mode if a
            // pathological tombstone layout nevertheless leaves no usable slot.
        }
        borrow_index_put(ptr, at);
    }

    static uint32_t round_pow2(uint32_t v) {
        uint32_t p = kMinCap;
        while (p < v) {
            const uint64_t next = static_cast<uint64_t>(p) * 2;
            if (next > UINT32_MAX) return 0;
            p = static_cast<uint32_t>(next);
        }
        return p;
    }
    static uint16_t tag_of(uint64_t h) { return static_cast<uint16_t>((h >> 49) & 0x7fff); }
    static uint16_t tag_of_word(uint64_t w) { return static_cast<uint16_t>((w >> 49) & 0x7fff); }
#include "flush_slots.inc"
    static KvObj* ptr_of(uint64_t w) { return reinterpret_cast<KvObj*>(w & kPtrMask); }
    static uint64_t /* TOMO_TOOL_BIND make_word */ make_word(uint16_t tag, KvObj* o) {
        const uint64_t pointer = reinterpret_cast<uint64_t>(o);
        if (pointer & ~kPtrMask) [[unlikely]]
            std::abort();
        return (static_cast<uint64_t>(tag) << 49) | pointer;
    }
    uint32_t slot_start(int t, uint64_t h) const {
        return static_cast<uint32_t>(mix64(h)) & mask_[t];
    }

    KvObj* find_without_touch(uint64_t h, Slice key) {
        // Like find(), this lookup never moves slots or retires a rehash table. This also preserves
        // the positional frozen image in tab_[1] during snapshot capture.
        if (KvObj* o = find_in(0, h, key)) return live_or_expire(0, h, key, o);
        if (rehashing())
            if (KvObj* o = find_in(1, h, key)) return live_or_expire(1, h, key, o);
        return nullptr;
    }

    uint64_t next_random() {
        // xorshift64*: shard-owner-only state used by cold random sampling paths.
        uint64_t x = random_state_;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        random_state_ = x;
        return x * 2685821657736338717ULL;
    }

    // ---- when keys were last used (use_steps.h, docs/design/memory-and-eviction.md) -------------------------------------
    // Under a limit and any policy but LFU the five bits in a header name the step of its last use.
    static constexpr uint8_t kNoSteps = UINT8_MAX;  // open_use_ otherwise
    UseSteps::Choice use_choice() const {
        const auto policy = score_policy();
        return {maxmemory_policy_is_volatile(policy) ? expire_count() : size(), maxmemory_samples_,
                maxmemory_policy_is_lru(policy), read_local_enabled_};
    }
    // Behind every change of the steps: what the next use compares with.
    void publish_uses() {
        const auto& state = *storesize_state();
        const bool steps = maxmemory_enabled_ && state.bits == StoreReclaimState::Bits::Steps;
        open_use_ = steps ? state.uses.open() : kNoSteps;
        if (!read_local_enabled_) return;
        // LFU counts every use. Without a limit nobody asks. Others read this line all the time: it is
        // written only when it says something new.
        const auto say = [](auto& word, auto value) {
            if (word.load(std::memory_order_relaxed) != value)
                word.store(value, std::memory_order_relaxed);
        };
        auto& others = read_local_store_state_armed();
        say(others.silent_uses, steps ? state.uses.silent() : maxmemory_enabled_ ? 0 : UINT32_MAX);
        say(others.silent_until, steps ? state.uses.silent_until() : INT64_MAX);
    }
    void write_score(KvObj* o, uint8_t score) {
        if (read_local_enabled_)
            o->set_eviction_meta_atomic(score);
        else
            o->set_eviction_meta(score);
    }
    // Every key that carries a name is counted in with it: a new object before it takes its place in the
    // table (install_meta, restore_meta), a resident when it gets another name (date). And counted out
    // behind that: when its object leaves its place (use_left), or when it has the other name.
    void date(KvObj* o, uint8_t step) {
        const uint8_t was = o->eviction_meta();
        write_score(o, step);
        use_entered(o, step);
        storesize_state()->uses.leave(was);
    }
    // For a key that has not been used for so long.
    void date_back(KvObj* o, int64_t idle) {
        const uint8_t step = storesize_state()->uses.idle_for(idle, cached_now_ms_);
        publish_uses();  // it can have taken a name that other workers still hear is silent
        if (step != o->eviction_meta()) date(o, step);
    }
    void use_entered(const KvObj* o, uint8_t step) {
        auto& uses = storesize_state()->uses;
        if (__builtin_expect(step != open_use_, false)) return uses.enter_closed(step);
        // A policy that takes only keys with a deadline divides those among the steps.
        if (__builtin_expect(uses.enter(any_use_counts_ || o->has_ttl_slot()), false))
            next_use_step();
    }
    void use_left(const KvObj* o) {
        if (open_use_ != kNoSteps) storesize_state()->uses.leave(o->eviction_meta());
    }
    [[gnu::noinline]] void next_use_step() {
        storesize_state()->uses.close(cached_now_ms_, use_choice());
        publish_uses();
    }
    [[gnu::noinline]] void time_uses(int64_t now_ms) {
        storesize_state()->uses.tick(now_ms, cached_now_ms_, use_choice());
        publish_uses();
    }
    void begin_use_walk() {
        storesize_state()->use_walk = {{tab_[0], tab_[1]}, {cap_[0], cap_[1]}};
    }
    // The keys in these slots carry the names that they have to (UseSteps::visited).
    void name_uses(int t, uint32_t from, uint32_t to);
    // Before a slot's key moves to another table: the walk will not meet it there.
    void name_moving(int t, uint32_t from, uint32_t to) {
        if (__builtin_expect(open_use_ != kNoSteps && storesize_state()->uses.walking(), false))
            name_uses(t, from, to);
    }
    [[gnu::noinline]] void walk_uses();
    [[gnu::noinline]] void note_walk_time(uint64_t ns);

    // Called on private objects before publication, including a cut or an atomic install. A NO-TOUCH
    // replacement inherits the score of its predecessor.
    void install_meta(uint64_t hash, KvObj* o) {
        const bool steps = open_use_ != kNoSteps;
        uint8_t score = steps                ? open_use_
                        : o->eviction_meta() ? o->eviction_meta()
                                             : kFirstFrequency;
        if (no_touch()) {
            const auto* old = find_resident(hash, o->key());
            if (old && !deadline_elapsed(hash, old, cached_now_ms_))
                score = steps ? storesize_state()->uses.means(old->eviction_meta())
                              : old->eviction_meta();
        }
        o->set_eviction_meta(score);
        if (steps) use_entered(o, score);
    }
    // A predecessor comes back into the table: the write that had taken its place was refused. Meanwhile
    // the name that it carries can have been given to another step.
    void restore_meta(KvObj* o) {
        if (!o || open_use_ == kNoSteps) return;
        const uint8_t step = open_use_;
        write_score(o, step);
        use_entered(o, step);
    }

    // The key is used: nothing to do when that is in its header already.
    void touch(KvObj* o) {
        if (no_touch() || o->eviction_meta() == open_use_) return;
        note_use(o);
    }
    [[gnu::noinline]] void note_use(KvObj* o) {
        if (__builtin_expect(open_use_ != kNoSteps, true)) return date(o, open_use_);
        uint8_t count = o->eviction_meta();
        if (count == 0) count = kFirstFrequency;
        // Redis-style logarithmic increment with its default factor 10, compressed to five bits.
        const uint32_t base = count > 5 ? static_cast<uint32_t>(count - 5) : 0;
        const uint32_t denominator = base * 10 + 1;
        if (count < 31 && next_random() % denominator == 0) count++;
        write_score(o, count);
    }
    // Another worker has read it, at an instant of its clock. The report can be late.
    void note_report(KvObj* o, int64_t instant) {
        if (open_use_ == kNoSteps) return note_use(o);
        auto& uses = storesize_state()->uses;
        if (instant >= uses.due())
            time_uses(instant);  // the owner has slept since, and not looked at its clock yet
        uses.reported();
        // From before the end of the step that the key is in: nothing new.
        if (idle_ms(o, instant)) date(o, uses.at(instant));
    }

    void note_deficit(uint64_t extra, uint64_t used) {
        auto& peak = storesize_state()->peak_deficit;
        const auto demand = used > UINT64_MAX - extra ? UINT64_MAX : used + extra;
        if (demand > maxmemory_limit_ &&
            demand - maxmemory_limit_ > peak.load(std::memory_order_relaxed))
            peak.store(demand - maxmemory_limit_, std::memory_order_relaxed);
    }
    // The slots in which a victim may lie: during a capture, of the frozen table only what is
    // behind the cursor (capture_done_with).
    uint64_t victim_span() const {
        return static_cast<uint64_t>(cap_[0]) + (snapshot_active_ ? snapshot_pos_ : cap_[1]);
    }
    KvObj* random_allkeys_candidate(uint64_t& examined) {
        const uint64_t total_cap = victim_span();
        if (total_cap == 0 || size() == 0) return nullptr;
        for (uint32_t attempt = 0; attempt < kSampleProbeAttempts; attempt++) {
            ++examined;
            uint64_t pos = next_random() % total_cap;
            const int table = pos < cap_[0] ? 0 : 1;
            if (table == 1) pos -= cap_[0];
            if (KvObj* o = visible_ptr(table, pos, tab_[table][pos])) return o;
        }
        return nullptr;
    }

    KvObj* random_allkeys_candidate() {
        uint64_t examined = 0;
        return random_allkeys_candidate(examined);
    }
    KvObj* random_volatile_candidate(uint64_t& examined) {
        return volatile_candidate(
            expires_.random_entry(next_random(), kSampleProbeAttempts, examined));
    }
    KvObj* volatile_candidate(const ExpireIndex::Entry* entry) const {
        if (!entry) return nullptr;
        const uint64_t hash = entry->hash();
        KvObj* o = atomic_find_physical(hash, entry->key());
        if (o && deadline(hash, o) < 0) {
            // Atomic admission can have pre-registered a replacement's deadline while this
            // persistent predecessor is still physical. Admission/unadmit owns that entry;
            // sampling must not erase it before the rest of the owner install pass finishes.
            return nullptr;
        }
        return o;
    }

    // Both owner paths use the same bounded sample and exclusions. Armed
    // stores age LFU in the owner index and preflight retirement before notify.
    template <bool ProtectKey = true, class Protected = Slice>
    [[gnu::noinline]] KvObj* choose_victim(Protected protected_key,
                                           const SlotPromise* pass = nullptr);

    bool evict_selected(KvObj* victim) {
        const Slice key = victim->key();
        const auto hash = hash_key(key);
        (void)aof_.record_delete(key);
        const uint32_t before = size();
        const bool live = erase(hash, key);
        if (live && evicted_counter_) owner_increment(*evicted_counter_);
        if (size() >= before) return false;
        // Evictions pay for the order of the uses.
        if (open_use_ != kNoSteps && storesize_state()->uses.evicted(cached_now_ms_, use_choice()))
            publish_uses();
        return true;
    }

    // `demand(charge)` is what the caller's write needs under this store's limit: its own
    // projection, evaluated again after each release. A write that fits the lease ends at the
    // first line and touches nothing but owner state.
    // `displaced`: bytes that the write displaces but that stay charged for a moment, until local
    // readers are done with them. The store has to hold both, the server is charged the
    // difference. What a reply still sends may stay for long, so it counts in full.
    template <class Protected, class Demand>
    bool admit_memory(Protected protected_key, Demand demand, const SlotPromise* pass = nullptr,
                      size_t displaced = 0) {
        const size_t wanted = demand(ViewCharge::Physical);
        if (wanted <= maxmemory_limit_) return true;
        return admit_over_lease(protected_key, demand, pass, displaced, wanted);
    }

    // What this store can do for a write that does not fit its lease, for memory_admit
    // (memory_budget.h). Only physical room permits admission. Pending grace can prevent an
    // unnecessary eviction.
    template <class Protected, class Demand>
    struct Admission {
        FlatStore& store;
        const Protected& protected_key;
        const Demand& demand;
        const SlotPromise* const pass;
        const size_t displaced;
        size_t wanted;  // demand(Physical), as of the last time that anything was freed
        HeldKeys held{};
        bool began = false;

        bool freed() {
            wanted = demand(ViewCharge::Physical);
            return true;
        }
        size_t after_grace() const {
            // Mostly nothing is on its way out, and then the two are the same.
            return store.read_local_enabled_ || store.storesize_state()->destroy_bytes
                       ? demand(ViewCharge::AfterGrace)
                       : wanted;
        }
        uint64_t over(size_t bytes) const {
            return bytes > store.maxmemory_limit_ ? bytes - store.maxmemory_limit_ : 0;
        }
        bool ask(bool pinned) {
            return store.lease_extend(wanted - (pinned ? displaced : 0), pinned);
        }
        uint64_t short_by() const { return over(after_grace() - displaced); }
        bool free_unused() {
            if (!std::exchange(began, true)) {
                store.note_deficit(0, wanted);
                if (store.hash_view_shed()) return freed();
            }
            // What the rest of this owner holds without using it, objects that were unlinked,
            // evicted or flushed and are destroyed row by row, whoever unlinked them, and with
            // local readers the objects that wait for them: those stay charged until then
            // (retire_read_local_value).
            const uint64_t need = over(wanted);
            return (store.owner_memory_release(need, false) || store.reclaim_bytes(need) ||
                    (store.read_local_enabled_ && store.owner_memory_release(need, true))) &&
                   freed();
        }
        uint64_t evictable() {
            if (store.atomic_pending_ && store.atomic_pending_->group_installing) return 0;
            if (pass)
                held = pass->displaced();
            else if constexpr (std::is_same_v<Protected, Slice>) {
                const uint64_t hash = hash_key(protected_key);
                const KvObj* object = store.find_in(0, hash, protected_key);
                if (!object && store.rehashing()) object = store.find_in(1, hash, protected_key);
                held.add(object);
            } else
                held = protected_key.held();
            // What a capture has not read yet goes later. The server can lend on it.
            return store.evictable_bytes(held, !store.storesize_state()->lease.budget);
        }
        // Without a budget the limit is this store's alone.
        uint64_t only_own() const {
            const auto* const budget = store.storesize_state()->lease.budget;
            const uint64_t cap =
                budget ? budget->limit.load(std::memory_order_relaxed) : store.maxmemory_limit_;
            const size_t leaving = store.storesize_state()->destroy_bytes + displaced;
            const size_t data = wanted - std::min(wanted, leaving);
            return data > cap ? data - cap : 0;
        }
        bool in_debt() {
            auto& lease = store.storesize_state()->lease;
            if (!lease.budget || !lease.budget->debt() || store.memory_limit_lifted()) return false;
            const bool debt = lease.in_debt(store.memory_use());
            store.maxmemory_limit_ = lease.bytes;
            return debt;
        }
        MemoryVerdict lend(uint64_t rest, MemoryVerdict most) {
            return store.lease_lend(wanted, rest, held, most, displaced);
        }
        bool look_due() { return store.storesize_state()->lease.look_due(); }
        bool evict_one() {
            if (after_grace() <= store.maxmemory_limit_) return false;
            KvObj* victim = store.choose_victim(protected_key, pass);
            return victim && store.evict_selected(victim) && freed();
        }
    };
    template <class Protected, class Demand>
    [[gnu::noinline]] bool admit_over_lease(Protected protected_key, Demand demand,
                                            const SlotPromise* pass, size_t displaced,
                                            size_t wanted) {
        Admission<Protected, Demand> means{*this, protected_key, demand, pass, displaced, wanted};
        return memory_admit(means) || let_in() || refuse_over_budget();
    }

    [[gnu::always_inline]] size_t projected_bytes(Slice key, size_t incoming_bytes,
                                                  ViewCharge charge = ViewCharge::Physical) const {
        const uint64_t hash = hash_key(key);
        KvObj* old = find_in(0, hash, key);
        if (!old && rehashing()) old = find_in(1, hash, key);

        size_t used = charged_bytes(charge);
        if (old) {
            const size_t old_bytes = kvobj_charged_size(old);
            used = used >= old_bytes ? used - old_bytes : 0;
        } else if (used > std::numeric_limits<size_t>::max() - kSlotOverheadPerKey) {
            return std::numeric_limits<size_t>::max();
        } else {
            used += kSlotOverheadPerKey;
        }
        if (incoming_bytes > std::numeric_limits<size_t>::max() - used)
            return std::numeric_limits<size_t>::max();
        return used + incoming_bytes;
    }

    // Admission refusal releases the armed owner's block cache before returning false.
    // Successful eviction keeps that bounded cache available for subsequent writes; trimming
    // on each over-budget write would force fresh allocations and a cache walk each time.
    [[gnu::cold, gnu::noinline]] bool refuse_over_budget() {
        read_local_cache_trim_on_pressure();
        return false;
    }

    bool make_room_for(Slice protected_key, size_t incoming_bytes, size_t displaced = 0) {
        return admit_memory(
            protected_key,
            [&](ViewCharge charge) {
                return projected_bytes(protected_key, incoming_bytes, charge);
            },
            nullptr, displaced);
    }

    uint64_t* allocate_table(uint32_t cap, FlushIndex& dest) {
        auto* words = static_cast<uint64_t*>(flatstore_table_calloc(cap, sizeof(uint64_t)));
        if (!words) return nullptr;
        FlushIndex fresh;
        if (!fresh.init(cap)) {
            std::free(words);
            return nullptr;
        }
        dest = std::move(fresh);
        return words;
    }

    // FLUSH starts small enough to fit the prepared destination. Subsequent writes
    // can still grow either table through make_prepared_slots().
    // clear() changes neither input, so it may ask again before installing.
    uint32_t clear_capacity() const {
        return snapshot_prepared_ ? std::min<uint32_t>(snapshot_new_cap_ / 2, 1024) : 1024;
    }

    void install_empty_table(int t, uint64_t* table, uint32_t cap) {
        if (__builtin_expect(read_local_enabled_, false)) {
            install_empty_table_read_local(t, table, cap);
            return;
        }
        tab_[t] = table;
        cap_[t] = cap;
        mask_[t] = cap - 1;
        live_[t] = 0;
        tombs_[t] = 0;
    }

    bool alloc_table(int t, uint32_t cap) {
        // Construction only. Published tables require an admitted retirement.
        if (read_local_enabled_) std::abort();
        uint64_t* fresh = allocate_table(cap, flush_index(t));
        if (!fresh) return false;
        std::free(tab_[t]);
        install_empty_table(t, fresh, cap);
        return true;
    }

    // Emit every key whose HOME slot is `home`, wherever linear probing actually put it. Those keys
    // all sit in the run of non-EMPTY words starting at `home`: an insert probes forward from the
    // home and stops at the first EMPTY, and nothing ever writes EMPTY back over an occupied word
    // (erase and rehash leave tombstones; whole-table clear discards the population), so a key
    // cannot be separated from its
    // home. Returns slots examined, charged against COUNT, and never zero -- an empty home must
    // still cost the caller one unit or a sparse table would walk itself out in a single call.
    template <typename Fn>
    uint32_t scan_home(int t, uint32_t home, Fn& fn, bool expire_on_visit) {
        uint32_t examined = 0;
        uint32_t i = home;
        for (uint32_t probes = 0; probes <= cap_[t]; probes++) {
            const uint64_t w = tab_[t][i];
            if (w == 0) break;  // EMPTY — the only stop
            examined++;
            KvObj* o = visible_ptr(t, i, w);
            if (o) {
                // Nothing could have probed past an EMPTY predecessor. A deadline
                // still needs the hash if this visit has to erase the key.
                if (!probes && !tab_[t][(home - 1) & mask_[t]] && !o->has_ttl_slot()) {
                    fn(o);
                } else {
                    const uint64_t h = hash_key(o->key());
                    if (slot_start(t, h) == home) scan_visit(t, h, o, fn, expire_on_visit);
                }
            }
            i = (i + 1) & mask_[t];
        }
        return examined ? examined : 1;
    }

    // Per-key scan visitation. A walker
    // with expire_on_visit=false sees the dead entry as-is: accounting walks must have no
    // logical side effects (see the scan() comment).
    template <typename Fn>
    void scan_visit(int t, uint64_t h, KvObj* o, Fn& fn, bool expire_on_visit) {
        if (!expire_on_visit) {
            fn(o);
            return;
        }
        if (deadline_elapsed(h, o, cached_now_ms_)) {
            // An epoch record, not this physical candidate, owns logical expiry and pointer
            // lifetime. The walker callback resolves it at its registered cut.
            if (atomic_has_record(h, o->key())) {
                fn(o);
                return;
            }
            if (client_pause_expiry_held()) return;
            // During capture the frozen table is the cut, not a normal mutable scan source.
            // Report the key logically absent but leave its slot for snapshot traversal, just
            // like find()/active_expire().  KEYS uses this bounded scan while capture runs.
            if (snapshot_active_ && t == 1) return;
            if (expiry_held(deadline(h, o))) return;
            // Logical expiry remains absent while a reader holds up reclamation.
            // Physical deletion can wait for owner maintenance, including SCAN.
            if (!read_retirement_available(o)) return;
            notify_flat_store_emit(this, NOTIFY_EXPIRED, NotifyEventId::Expired, o->key());
            (void)aof_.record_delete(o->key());
            erase_in(t, h, o->key());
            if (expired_counter_) owner_increment(*expired_counter_);
            return;
        }
        fn(o);
    }

    [[gnu::always_inline]] KvObj* find_in(int t, uint64_t h, Slice key) const {
        if (!tab_[t]) return nullptr;
        const uint16_t tag = tag_of(h);
        uint32_t i = slot_start(t, h);
        for (uint32_t probes = 0; probes <= cap_[t]; probes++) {
            const uint64_t w = tab_[t][i];
            if (w == 0) return nullptr;  // EMPTY — the only stop
            KvObj* o = visible_ptr(t, i, w);
            if (o && tag_of_word(w) == tag && o->key().key_eq(key)) return o;
            i = (i + 1) & mask_[t];
        }
        return nullptr;
    }

    KvObj* find_slot_in(int t, uint64_t h, Slice key, uint32_t& slot) const {
        if (!tab_[t]) return nullptr;
        const uint16_t tag = tag_of(h);
        uint32_t i = slot_start(t, h);
        for (uint32_t probes = 0; probes <= cap_[t]; probes++) {
            const uint64_t w = tab_[t][i];
            if (w == 0) return nullptr;
            KvObj* o = visible_ptr(t, i, w);
            if (o && tag_of_word(w) == tag && o->key().key_eq(key)) {
                slot = i;
                return o;
            }
            i = (i + 1) & mask_[t];
        }
        return nullptr;
    }

    [[gnu::always_inline]] KvObj* live_or_expire(int t, uint64_t h, Slice key, KvObj* o) {
        // This is the non-expiring-key tax: one flags branch after the ordinary lookup. No clock
        // read occurs here; the executor refreshed cached_now_ms_ once for its executed batch.
        if (!o->has_ttl_slot()) return o;
        const int64_t at = deadline(h, o);
        if (at < 0 || at >= cached_now_ms_) {  // Redis: still live at now == at
            judged_alive(o, at);
            return o;
        }
        return expire_found(t, h, key, at);
    }

    // Keep maintenance-only checks out of the non-expiring lookup's inline
    // body and register allocation. No pause clock is read for a live key.
    [[gnu::noinline]] inline KvObj* expire_found(int t, uint64_t h, Slice key, int64_t at);

public:
    // Set when a key leaves a store. A batch that ran reads only has changed no count unless one
    // of them met a lapsed key (ExLoop::publish_moved).
    inline static constinit thread_local bool key_left = false;

private:
    // `fresh` means a newly published object: charge its bytes and (re)register its deadline.
    // The one false caller is rehash_step(), moving an object that is already charged and already
    // indexed -- the slot word moves, nothing else does.
    bool insert_into(int t, uint64_t h, KvObj* o, bool fresh);

    static void notify_emit(FlatNotifySink* sink, uint32_t cls, NotifyEventId event, Slice key);

    bool erase_in(int t, uint64_t h, Slice key, bool* was_expired = nullptr,
                  const KvObj* replacement = nullptr);

    TtlResult rewrite_expire(uint64_t h, KvObj* old, int64_t expire_at_ms);

    OverwriteResult try_overwrite_read_local(uint64_t, Slice, Slice);

    bool snapshot_mark_read_local(int32_t shard_id, int64_t cut_ms);

    SnapshotWriteResult snapshot_prepare_write_read_local(uint64_t h, Slice key);

    uint32_t snapshot_progress_read_local(uint32_t byte_budget, uint32_t slot_budget);

    // Owner-side armed serializer continuation, with snapshot_progress_record's object and
    // budget preconditions. A ready chunk pauses emission; invalid state, hook or allocation
    // failure sets snapshot_failed_. On completion a pre-image mark uses a release slot store;
    // otherwise the owner cursor advances. It does not transfer object ownership.
    void snapshot_progress_record_read_local(uint32_t& budget);

    TtlResult set_expire_read_local(uint64_t h, Slice key, int64_t expire_at_ms);

    TtlResult set_expire_notify_read_local(uint64_t h, Slice key, int64_t expire_at_ms,
                                           FlatNotifySink* sink);

    InsertResult insert_read_local(uint64_t h, KvObj* o, bool moves_collection = false);

    bool erase_read_local(uint64_t h, Slice key);

    void clear_read_local();

    void clear_during_snapshot_read_local();

    void install_empty_table_read_local(int t, uint64_t* table, uint32_t cap);

    bool insert_into_read_local(int t, uint64_t h, KvObj* o, bool track_expire);

    bool erase_in_read_local(int t, uint64_t h, Slice key, bool* was_expired = nullptr,
                             const KvObj* replacement = nullptr);

    TtlResult rewrite_expire_read_local(uint64_t h, KvObj* old, int64_t expire_at_ms);

    // kvobj_external_bytes() is out of line and switches on type. One byte of the header (already
    // hot: the key compare loaded it) decides whether anything lives outside the block, so test it
    // here and pay the call only for Enc::Extern. Same value as kvobj_size(o) - kvobj_capacity(o).
    static size_t read_local_external_bytes(const KvObj* object);

    // Logical retirement, before QSBR destruction: only the external
    // stream type arm signals blocked group readers. String retirement retains
    // its ordinary encoding test and adds no waiter test or callback.
    size_t retiring_external_bytes(const KvObj* object, const KvObj* replacement = nullptr);

    // Retirements charge only the storage that survives until grace.
    // A collection reheader transfers its payload and retires just the header.
    void retire_obj_read_local(KvObj* object, const KvObj* replacement = nullptr);
    void retire_string_read_local(KvObj* object, size_t capacity, size_t external_bytes);

    bool start_rehash_read_local(uint32_t newcap);

    void rehash_step_read_local(uint32_t budget);

    bool prepare_resize_retirement();
    static bool prepare_resize_retirement(std::unique_ptr<ResizeRetirement>& record);

    void read_local_publish_topology();
    void read_local_retire_resize(uint64_t* table, std::unique_ptr<ResizeRetirement> record);
    bool read_local_snapshot_topology(ReadLocalTopology& topology) const;

    // Readers acquire the published pointer under QSBR.
    static void read_local_slot_store(uint64_t* location, uint64_t value);

    static uint64_t read_local_slot_load(const uint64_t* location);

    const KvObj* read_local_capture_in(const ReadLocalTable& table, uint64_t hash, Slice key,
                                       const uint64_t*& captured_slot) const;

    static void read_local_prefetch_object(const KvObj* object);

    // Post-grace callback on the retire sink's owner. The auxiliary word covers the full retained
    // footprint; the callback recomputes the allocation class from the immutable header. Foreign
    // QSBR readers have released the pointer; outstanding wire borrows can still retain it. Try
    // the owner's block cache, then let destroy_retired_obj preserve any wire borrow or destroy it.
    // A wire loan may end on either side of the QSBR callback. Keep the
    // displaced value charged across that gap. The normal callback transfers
    // it to the borrow registry if the final wire release is still pending.
    template <ReadLocalRetireSink::ReclaimFn Reclaim>
    void retire_read_local_value(KvObj* value, size_t auxiliary) {
        auto& sink = read_local_store_state_armed().retire_sink;
        // GCC's sanitizer instrumentation can make comparison of distinct
        // function addresses non-constant. Select the callback by type.
        using Callback = std::integral_constant<ReadLocalRetireSink::ReclaimFn, Reclaim>;
        using StringCallback = std::integral_constant<ReadLocalRetireSink::ReclaimFn,
                                                      &FlatStore::read_local_reclaim_string>;
        if constexpr (!std::is_same_v<Callback, StringCallback>) {
            // Keep the shard's maxmemory debit while the physical owner's
            // grace queue separately limits its own outstanding footprint.
            if (needs_destruction(value)) {
                pending_bytes_ += auxiliary;
                storesize_state()->destroy_bytes += auxiliary;
                sink.retire(this, value, auxiliary, [](void* owner, void* payload, size_t bytes) {
                    auto& store = *static_cast<FlatStore*>(owner);
                    store.pending_bytes_ -= bytes;
                    store.storesize_state()->destroy_bytes -= bytes;
                    Reclaim(owner, payload, bytes);
                });
                return;
            }
        }
        if (__builtin_expect(outstanding_borrows_ != 0, false) && value->is_type(Type::String) &&
            !value->is_int() && is_borrowed(value->str_data())) {
            pending_bytes_ += kvobj_size(value);
            sink.retire(this, value, auxiliary, [](void* owner, void* payload, size_t aux) {
                auto* store = static_cast<FlatStore*>(owner);
                store->pending_bytes_ -= kvobj_size(static_cast<KvObj*>(payload));
                Reclaim(owner, payload, aux);
            });
        } else if (__builtin_expect(maxmemory_enabled_, false)) {
            // Under a memory limit the bytes stay charged to this store until their readers are
            // done with them. The store's lease on the server's budget covers them, so what
            // waits for its readers is bounded by `maxmemory` like everything else, and no
            // separate allowance per worker can refuse the write (docs/design/memory-and-eviction.md). They are
            // on their way out by themselves, as a queued collection is: eviction must not
            // pick more victims for room that they will return (ViewCharge::AfterGrace).
            size_t bytes = auxiliary;
            if constexpr (std::is_same_v<Callback, StringCallback>) {
                const auto* record =
                    reinterpret_cast<const KvBlockCache::StringRetirement*>(auxiliary);
                bytes = record->capacity + record->external_bytes;
            }
            pending_bytes_ += bytes;
            storesize_state()->destroy_bytes += bytes;
            sink.retire(this, value, auxiliary, [](void* owner, void* payload, size_t aux) {
                size_t held = aux;
                if constexpr (std::is_same_v<Callback, StringCallback>) {
                    const auto* record =
                        reinterpret_cast<const KvBlockCache::StringRetirement*>(aux);
                    held = record->capacity + record->external_bytes;
                }
                auto& store = *static_cast<FlatStore*>(owner);
                store.pending_bytes_ -= held;
                store.storesize_state()->destroy_bytes -= held;
                Reclaim(owner, payload, aux);
            });
        } else {
            sink.retire(this, value, auxiliary, Reclaim);
        }
    }
    static void read_local_reclaim_object(void* owner, void* payload, size_t capacity);
    static void read_local_reclaim_string(void* owner, void* payload, size_t record);

    static void read_local_reclaim_atomic_object(void* owner, void* payload, size_t capacity);

    // Shard ownership supplies the only writer. Saturate instead of reusing
    // a generation that might still be held by a suspended reader.
    template <uint64_t Limit = kReadLocalGenerationMask>
    void read_local_advance_generation(uint64_t set = 0) {
        static_assert(Limit <= kReadLocalGenerationMask);
        auto& publication = read_local_store_state_required().publication;
        const uint64_t w = publication.load(std::memory_order_relaxed);
        const uint64_t gen = read_local_generation(w);
        const uint64_t next = gen < Limit ? gen + 1 : kReadLocalGenerationMask;
        publication.store(next | (w & kReadLocalPendingBit) | set, std::memory_order_release);
    }

    void read_local_exchanged(AtomicEntry& entry);

    void read_local_pending_publish(AtomicEntry& entry);

    void read_local_pending_unpublish(AtomicEntry& entry);

    void foreign_read_pending_witness_open(ReadLocalStoreState& state);

    void foreign_read_pending_witness_close(ReadLocalStoreState& state);

    void foreign_read_poison_open();

    void foreign_read_poison_close();

    bool is_borrowed(const char* ptr) const;

    // `capacity` is the allocation size captured when the owner retired the object.
    void free_retired_obj_now(KvObj* object, size_t capacity);

    // Post-grace destruction. Only the rare borrowed path needs the full footprint again, and it
    // rebuilds it from the retire-time capacity plus the external block (== kvobj_size).
    void destroy_retired_obj(KvObj* object, size_t capacity);

    // Logical removal updates the live-store footprint immediately. Physical destruction is the
    // common case and pays one branch; registry work exists only while some wire borrow is live.
    // The header is decoded once: the class computed for accounting is the sized-free length.
    // Keep replacement context inside the external-value branch. Outlining this
    // wrapper passes an otherwise unused extra argument for inline integers.
    static bool needs_destruction(const KvObj* object) {
        return !object->is_type(Type::String) && object->encoding() == Enc::Extern &&
               (object->flags & KvObjFlags::OwnsExtern);
    }
    void queue_destroy(KvObj* object, uint64_t* fence = nullptr) {
        auto& state = *storesize_state();
        auto* value = static_cast<CompactValue*>(object->external_ptr());
        // Post-grace, a moved backing belongs to the installed version.
        // Keeping an extra reference on the destroy queue would force the
        // next writer to clone it. A pinned row reader still owns its view.
        if (object->is_type(Type::Set)) {
            auto& set = *static_cast<SetVal*>(value);
            if (set.pinned && set.pinned.use_count() > 1 && set.pinned->can_release()) {
                set.pinned.reset();
                set.note_expanded_allocation(0);
                kvobj_charge(object);
            } else if (!set.pinned && set.table.leave_base()) {
                set.note_expanded_allocation(0);
                kvobj_charge(object);
            }
        } else if (object->is_type(Type::List)) {
            auto& list = *static_cast<ListVal*>(value);
            if (list.chain && list.chain.use_count() > 1 && !list.pins) {
                list.leave_chain();
                list.note_expanded_allocation(0);
                kvobj_charge(object);
            }
        }
        value->retire_rows();
        value->retire_link(nullptr);
        value->retire_fence(fence);
        if (state.destroy_tail)
            static_cast<CompactValue*>(state.destroy_tail->external_ptr())->retire_link(object);
        else
            state.destroy_head = object;
        state.destroy_tail = object;
        state.destroy_count.store(pending_destruction() + 1, std::memory_order_relaxed);
        const auto bytes = kvobj_charged_size(object);
        pending_bytes_ += bytes;
        state.destroy_bytes += bytes;
    }
    KvObj* pop_destroy() {
        auto& state = *storesize_state();
        auto* object = state.destroy_head;
        if (!object) return nullptr;
        auto* value = static_cast<CompactValue*>(object->external_ptr());
        state.destroy_head = static_cast<KvObj*>(value->retire_next());
        if (!state.destroy_head) state.destroy_tail = nullptr;
        state.destroy_count.store(pending_destruction() - 1, std::memory_order_relaxed);
        const auto bytes = kvobj_charged_size(object);
        pending_bytes_ -= bytes;
        state.destroy_bytes -= bytes;
        return object;
    }
    void retire_obj(KvObj* o);
    [[gnu::always_inline]] void retire_obj(KvObj* o, const KvObj* replacement);

    // ---- incremental resize -----------------------------------------------------------------
    bool insert_room_at_rest() const {
        return !rehashing() && !snapshot_prepared_ &&
               (uint64_t(live_[0]) + tombs_[0] + slot_promises() + 1) * 100 <
                   uint64_t(cap_[0]) * kLoadPct;
    }
    bool maybe_start_grow();

    void maybe_start_shrink();

    // ---- a larger table beside the current one (flatstore_impl.h, docs/design/tables-and-collections.md) ----------
    bool copying() const { return storesize_state()->copy.table != nullptr; }
    size_t copy_bytes() const {
        const auto& copy = storesize_state()->copy;
        return copy.table ? size_t(copy.cap) * sizeof(uint64_t) + copy.index.bytes() : 0;
    }
    [[gnu::noinline]] bool start_copy(uint64_t cap);
    [[gnu::noinline]] uint64_t copy_slots(uint64_t slots);
    void put_in_copy(uint64_t hash, uint64_t word, uint8_t ns, bool hidden);
    void install_copy();
    [[gnu::noinline]] void drop_copy();
    [[gnu::noinline]] void copy_follows(uint64_t hash, const KvObj* was, KvObj* is);
    // A key has come into the current table. For whoever found that there are two tables: one copy is
    // under way only then.
    void copy_new(uint64_t hash, KvObj* o) {
        if (copying() && TOMO_COPY_RULE(FollowNew)) copy_follows(hash, nullptr, o);
    }
    // The word of an object in the current table names another one now, or none. Asked for where
    // slots_watched_ says so.
    void slot_changed(uint64_t hash, const KvObj* was, KvObj* is) {
        if (maxmemory_enabled_) use_left(was);
        if (copying() && (is ? TOMO_COPY_RULE(FollowReplaced) : TOMO_COPY_RULE(FollowGone)))
            copy_follows(hash, was, is);
    }

    // Demote the current table to the old slot and install a fresh one. NOTHING is copied here —
    // that is the whole point; the slot-word migration is spread across later operations.
    bool start_rehash(uint32_t newcap);

    // Move a bounded number of slot words during mutations/owner maintenance, never lookup.
    // Armed completion hands off a preallocated retirement record without waiting for grace.
    void rehash_step();

    friend struct FlatStoreLayoutLock;
    friend class AofProducer;
#ifdef TOMO_CORE_CONCURRENCY_TEST
    friend struct CoreConcurrencyTest;
#endif
#ifdef TOMO_STORE_REGRESSION_TEST
    friend struct FlatStoreRegressionTest;
#endif

    // Reader topology is separated from two ranges of frequently written owner state.
    // Foreign captures load atomic_pending_ to reach the publication word, lookup
    // descriptor and filter, plus read_local_enabled_. Owner insert/delete updates live_, tombs_, rehash_pos_
    // and accounting; atomic operations update version bytes, scratch vectors and read context.
    // Sharing these words on a cache line would invalidate a foreign reader's topology loads.
    //
    // FlatStoreLayoutLock asserts at least 64 bytes between the named reader and owner
    // ranges. Offset separation holds for any allocation base; a compact range by itself
    // need not fit one cache line at every alignment. Fields outside those ranges, including
    // field_ttl_gate_, are not covered by the separation proof.
    //
    // atomic_pending_ is allocated lazily for unarmed MVCC and prepared before read-local
    // arming. The allocation remains as a pool after entries drain. Armed foreign probes
    // read this pointer; atomic_ensure_pending, ensure_read_local_store_state and shutdown
    // manage its lifetime, separately from per-operation atomic accounting.
    AtomicPendingState* atomic_pending_ = nullptr;
    uint64_t* tab_[2] = {nullptr, nullptr};
    // Capacities are power-of-two and intentionally stop at 2^31: slot/probe indices are uint32_t
    // and insert_into's tombstone sentinel is int32_t. A requested next doubling (2^32 slots,
    // already 32 GiB for one shard's slot words) returns InsertResult::Failed before any swap.
    // Tables beyond four billion slots are therefore outside this store's representation rather
    // than a legitimate reason to widen these hot fields.
    uint32_t cap_[2] = {0, 0};
    uint32_t mask_[2] = {0, 0};
    // Set during arming and cleared after foreign readers stop. The capture API tests this
    // before loading topology. The extended armed state lives in the pending-state sidecar.
    bool read_local_enabled_ = false;
    // Sticky on field-index allocation failure until clear; ordinary hash access consults
    // the derived field_ttl_gate_ rather than this bookkeeping byte.
    bool field_ttl_index_incomplete_ = false;

    // Configuration, snapshot preparation and counter bindings separate the main owner
    // counters from topology. These fields are outside the asserted owner counter range;
    // field_ttl_gate_ can change during key work and is not read-mostly.
    bool maxmemory_enabled_ = false;
    MaxmemoryPolicy maxmemory_policy_ = MaxmemoryPolicy::NoEviction;
    // Hash-field TTL access gate, kept near lookup topology. refresh_field_ttl_gate updates
    // it after attention changes; an incomplete index keeps it positive until clear.
    uint32_t field_ttl_gate_ = 0;
    uint32_t maxmemory_samples_ = 5;
    int32_t snapshot_shard_id_ = -1;
    uint64_t maxmemory_limit_ = 0;
    uint64_t* snapshot_new_tab_ = nullptr;
    uint64_t* evicted_counter_ = nullptr;
    uint64_t* rehash_counter_ = nullptr;
    uint64_t snapshot_epoch_ = 0;
    int64_t snapshot_cut_ms_ = 0;
    uint32_t snapshot_new_cap_ = 0;
    // Reserved separator storage keeps FlatStore at 944 bytes and the named ranges apart.
    // Bytes 0..3 count promised slots (slot_promises); owner-written inside an atomic pass and
    // more than a line past the reader topology.
    // Bytes 4..11 hold the storesize pointer via memcpy. Bytes 12..15 count detached slots.
    // Bytes 16..17 cache reserved namespaces (0 unknown, primary + 1, or UINT16_MAX for all).
    // Byte 18 says that spare blocks are to go back (spares_due).
    // Preserve these occupied bytes and FlatStoreLayoutLock when assigning spare storage.
    char reader_owner_gap_[28] = {};

    // Owner mutation counters: the range through borrow_tombs_ is 48 bytes. The offset
    // asserts separate this range from foreign topology regardless of base alignment.
    uint32_t live_[2] = {0, 0};
    uint32_t tombs_[2] = {0, 0};
    uint32_t rehash_pos_ = 0;
    uint32_t active_expire_reap_lag_ms_max_ = 0;
    size_t obj_bytes_ = 0;
    size_t pending_bytes_ = 0;
    uint32_t outstanding_borrows_ = 0;
    uint32_t borrow_tombs_ = 0;
    // The live snapshot cursor is owner-written under ordinary write traffic, so it belongs on this
    // side of the split even though the rest of the capture's scalars are latched once and sit in
    // the separator above.
    uint32_t snapshot_pos_ = 0;
    uint32_t snapshot_sequence_ = 0;
    // Owner clock, expiry binding and snapshot gates occupy a compact 64-byte window beside
    // the mutation counters so inserts can read them without touching cold sidecars.
    int64_t cached_now_ms_ = 0;
    uint8_t open_use_ = kNoSteps;  // the name of the open step (use_steps.h)
    static constexpr uint8_t kNoTouch = 1, kNeverRefused = 2, kAdmitted = 4;
    uint8_t task_flags_ = 0;  // per-task, owner-written; see set_no_touch, set_task
    // Owner snapshot state; lookup searches tab_[0] then tab_[1]. During capture these
    // represent the post-cut table and frozen slot layout respectively. Armed access still
    // uses the slot/topology publication protocol; snapshot cursor fields are owner-local.
    bool snapshot_prepared_ = false;
    bool snapshot_active_ : 1 = false;
    bool collections_changing_ : 1 = false;  // one waits between two tables (note_table_change)
    bool any_use_counts_ : 1 = true;         // no volatile policy (use_entered)
    bool slots_watched_ : 1 = false;  // a memory limit, or a copy of the table (slot_changed)
    bool snapshot_failed_ = false;
    bool snapshot_finished_ = false;
    uint16_t notify_binding_ = 0;  // former padding, see bind_notify
    uint64_t* expired_counter_ = nullptr;
    uint64_t random_state_ = 0x9e3779b97f4a7c15ULL;
    uint64_t sample_cursor_ = 0;
    uint64_t snapshot_preimages_ = 0;  // pre-images emitted ahead of the cursor (write-gate fired)
    std::vector<Borrow> borrows_;
    std::vector<uint32_t> borrow_idx_;  // empty == scan mode; see kBorrowIndexMin
    ExpireIndex expires_;
    SnapshotRecordState snapshot_record_;
    std::unique_ptr<SnapshotChunk> snapshot_build_;
    storage::Line<SnapshotChunk> snapshot_ready_;
    AofProducer aof_;
    // Cold hash-field attention follows the hot clock, maxmemory and snapshot fields to keep
    // their offsets compact. Its index allocates on the first registration, not construction.
    ExpireIndex field_expires_;
    OwnerCounter field_expired_{};
};

#include "flatstore_impl.h"

inline StoreReclaimState* FlatStore::storesize_state() const {
    StoreReclaimState* state;
    std::memcpy(&state, reader_owner_gap_ + 4, sizeof(state));
    return state;
}

// THE READER/OWNER LINE SPLIT, pinned in offsets so nothing about it depends on where a Shard
// happens to land in memory. `new Shard` promises 16-byte alignment, not 64, and the store sits at
// ShardLayoutLock::store_offset inside it; both are free to change. Two bytes whose OFFSETS differ
// by at least 64 are on different lines for every possible base address, which is the only form of
// this guarantee that a static_assert can actually make.
struct FlatStoreLayoutLock {
    // Every byte a foreign reader loads out of FlatStore on the GET path, and nothing else.
    // atomic_pending_ is the FIRST of them: read_local_probe() cannot reach publication, the
    // read-local filter without loading it; foreign probes do not access the retire sink.
    static constexpr size_t reader_first = offsetof(FlatStore, atomic_pending_);
    static constexpr size_t reader_last = offsetof(FlatStore, read_local_enabled_);
    // Every byte the owner writes on the ordinary insert-a-new-key / DEL path.
    static constexpr size_t owner_first = offsetof(FlatStore, live_);
    static constexpr size_t owner_last = offsetof(FlatStore, borrow_tombs_) + 3;
    // Every byte the owner writes on the ATOMIC path, declared ahead of the reader block:
    // atomic_version_bytes_ is the first word of the object, the three collapse scratch vectors and
    // the seen-key vector follow, and the per-operation read context closes the range.
    static constexpr size_t atomic_owner_first = offsetof(FlatStore, atomic_version_bytes_);
    static constexpr size_t atomic_owner_last =
        offsetof(FlatStore, atomic_read_origin_conn_id_) + 7;
    // First word of the bind-once separator that buys the distance below it.
    static constexpr size_t atomic_separator_first = offsetof(FlatStore, atomic_ticket_fn_);
    static constexpr size_t line = 64;
    static constexpr size_t gap_bytes = sizeof(FlatStore::reader_owner_gap_);
};

// The named reader range is separated from the owner counter range below and the atomic
// owner range above for every base address. Keep the range endpoints current when adding
// fields: these assertions do not infer access patterns or cover fields outside the ranges.
static_assert(FlatStoreLayoutLock::owner_first - FlatStoreLayoutLock::reader_last >=
                  FlatStoreLayoutLock::line,
              "owner-written counters may share a cache line with the reader topology words");
static_assert(FlatStoreLayoutLock::reader_first - FlatStoreLayoutLock::atomic_owner_last >=
                  FlatStoreLayoutLock::line,
              "atomic accounting words may share a cache line with the reader's probe words");
// These bounds keep each named range shorter than a cache line. Actual line occupancy
// also depends on the range's starting address; separation above is base-independent.
static_assert(FlatStoreLayoutLock::reader_last - FlatStoreLayoutLock::reader_first <
                  FlatStoreLayoutLock::line,
              "reader topology block no longer fits one line");
static_assert(FlatStoreLayoutLock::owner_last - FlatStoreLayoutLock::owner_first <
                  FlatStoreLayoutLock::line,
              "owner counter block no longer fits one line");
// The distance above is bought entirely by the bind-once bindings, which start where the atomic
// owner block ends. An owner-written field appended to that block would extend it PAST the assert's
// named last word and stay invisible to it; this is what refuses that edit. Widening the separator
// with more bind-once state is fine — move atomic_separator_first onto the new first field.
static_assert(FlatStoreLayoutLock::atomic_separator_first ==
                  FlatStoreLayoutLock::atomic_owner_last + 1,
              "a field slipped in between the atomic owner block and its read-mostly separator");
// The gap is padding on purpose; if a future field shrinks it below the line, say so here.
static_assert(FlatStoreLayoutLock::gap_bytes == 28);

// Read-local state lives in sidecars, so the unarmed FlatStore stays 944 bytes. The containing
// Shard stride is part of atomic_torn's gate geometry (shard.h); this pins the store's share.
static_assert(sizeof(FlatStore) == 944);

inline uint64_t ExpireIndex::key_hash(Slice key) { return FlatStore::hash_key(key); }

// The memory limit does not apply to this store while this lives, within one owner task. For what
// the limit has decided on before and must not refuse half way, and for data that was saved: a
// loader is no client, it neither asks for room nor waits for it. The owner's next turn has the
// budget cover what came, or evicts, and the next write is judged by it.
class MemoryLimitLift {
public:
    explicit MemoryLimitLift(FlatStore& store)
        : store_(store), previous_(store.script_exchange_memory_limit(UINT64_MAX)) {}
    ~MemoryLimitLift() { store_.script_exchange_memory_limit(previous_); }
    MemoryLimitLift(const MemoryLimitLift&) = delete;
    MemoryLimitLift& operator=(const MemoryLimitLift&) = delete;

private:
    FlatStore& store_;
    const uint64_t previous_;
};

// Refresh the resident charge after mutation. Cancel before erasing the
// object to avoid dereferencing freed storage. Retirement itself needs no
// measurement and is safe even when a mutation missed this bracket.
class ObjectSizeTracker {
public:
    ObjectSizeTracker(FlatStore& store, KvObj* object) : store_(store), object_(object) {}
    ~ObjectSizeTracker() { finish(); }
    ObjectSizeTracker(const ObjectSizeTracker&) = delete;
    ObjectSizeTracker& operator=(const ObjectSizeTracker&) = delete;

    void finish() {
        if (!object_) return;
        store_.recharge(object_);
        object_ = nullptr;
    }

    void cancel() { object_ = nullptr; }

private:
    FlatStore& store_;
    KvObj* object_;
};

inline uint64_t hash_view_field(Slice field) { return FlatStore::hash_key(field); }

}  // namespace tomo
