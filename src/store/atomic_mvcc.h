// atomic_mvcc.h — free-standing epoch-MVCC records and helpers used by FlatStore.
//
// Included normally by flatstore.h. Records and pools are manipulated under store ownership;
// shared group decisions use atomics. FlatStore's ordinary MVCC members are included inside its
// class from flatstore_atomic.inc; range-record implementations are in flush.cc.
#pragma once
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <utility>
#include <vector>
#include "kv_block_cache.h"
#include "kvobj.h"

#ifndef TOMO_EXECLIN_VISIT
#define TOMO_EXECLIN_VISIT(walk) ((void)0)
#endif

namespace tomo {

struct ScatterState;

// The connections that changed a plain version where it is, beside the one that made it. Such a
// connection has to read its own write also at a cut below the version's ticket: a pipelined read
// can have been stamped before that ticket was drawn. One word for each connection, however often
// it writes. Sorted; connection ids grow, so most go to the end. Owner only; goes with the record.
struct PlainWriters {
    std::vector<uint64_t> ids;
};

// FlatStore owns this record allocation and its trailing parked-value slots/key storage. The
// shard owner links, installs and collapses records; post-join teardown also releases them.
// group and decision/ref pointers refer to separately retained unit state. atomic_epoch acquires
// group_epoch; plain links/slots provide no cross-thread publication. Prepare can fail before
// installation; count must not exceed capacity, and release must balance the group's references.
struct AtomicEntry {
    AtomicEntry* next = nullptr;
    AtomicEntry* prev = nullptr;
    AtomicEntry* conn_next = nullptr;
    AtomicEntry* conn_prev = nullptr;
    // While linked, a run of private EXEC records in one connection bucket
    // uses the free-list word to pair its oldest and newest records.
    AtomicEntry* pool_next = nullptr;
    ScatterState* group = nullptr;
    std::atomic<uint64_t>* group_epoch = nullptr;
    std::atomic<uint32_t>* group_refs = nullptr;
    std::atomic<bool>* group_aborted = nullptr;
    union {
        uint32_t* owner_refs = nullptr;  // records that count for a unit (group_refs)
        PlainWriters* writers;           // the record of a plain command (plain_command())
    };
    uint64_t origin_conn_id = 0;
    // The ticket of a plain pseudo-entry; groups use group_epoch. In the record of an MSET without claims a
    // time: the lifetimes of its keys that were over before it have been told, though the MSET is not decided
    // yet (atomic_end_untold).
    uint64_t epoch = 0;
    uint64_t plain_hash = 0;
    uint64_t membership = 0;
    size_t allocation = 0;
    uint32_t begin = 0;  // key_order span in ScatterState
    uint32_t count = 0;  // installed prefix of the span
    uint32_t capacity = 0;
    uint32_t key_len = 0;
    bool linked = false;
    // Set after prepare publishes every key occurrence in the foreign-read safety filter (and the
    // whole-shard pending witness). It remains set through install, linking and collapse.
    bool foreign_read_unsafe_published = false;
    // DEL/UNLINK groups own packed key bytes in this allocation instead of one empty KvObj per
    // key. The flag fits in the locked 144-byte header.
    bool copied_group_keys = false;
    uint8_t key_ns = 0;
    bool namespace_range = false;
    bool range_all = false;
    uint16_t range_padding = 0;  // permits a combined store for tail initialization

    KvObj** parked() { return reinterpret_cast<KvObj**>(this + 1); }
    KvObj* const* parked() const { return reinterpret_cast<KvObj* const*>(this + 1); }
    char* plain_key_data() { return reinterpret_cast<char*>(parked() + capacity); }
    const char* plain_key_data() const {
        return reinterpret_cast<const char*>(parked() + capacity);
    }
    // A group whose keys lie in the state of its command keeps here what the exchange has seen of each
    // displaced object: its address and, above that, the size of its block in units of eight bytes. When
    // the record goes, the object has long left the caches, and with this word nobody has to look at it
    // again. 0, or the address of another object (a cleanup passes values on from record to record):
    // look at the object.
    static constexpr unsigned kSeenShift = 48;
    bool has_seen() const { return group && !copied_group_keys; }
    uint64_t* seen() { return reinterpret_cast<uint64_t*>(parked() + capacity); }
    static uint64_t seen_word(const KvObj* object, size_t block) {
        const uint64_t address = reinterpret_cast<uint64_t>(object), eights = block >> 3;
        return address >> kSeenShift || eights >> (64 - kSeenShift)
                   ? 0
                   : address | eights << kSeenShift;
    }
    size_t seen_block(uint32_t i, const KvObj* object) {
        const uint64_t word = has_seen() ? seen()[i] : 0;
        return word << (64 - kSeenShift) == reinterpret_cast<uint64_t>(object) << (64 - kSeenShift)
                   ? word >> kSeenShift << 3
                   : 0;
    }
    uint32_t* group_key_offsets() { return reinterpret_cast<uint32_t*>(parked() + capacity); }
    const uint32_t* group_key_offsets() const {
        return reinterpret_cast<const uint32_t*>(parked() + capacity);
    }
    char* group_key_data() { return reinterpret_cast<char*>(group_key_offsets() + capacity); }
    const char* group_key_data() const {
        return reinterpret_cast<const char*>(group_key_offsets() + capacity);
    }
    bool plain() const { return group == nullptr; }
    // Made by a command on its own: decided when it was installed. An EXEC's record is plain()
    // too, but shares the decision of its unit.
    bool plain_command() const { return !group && !group_epoch; }
    // Did this connection make the version, or change it where it is?
    bool written_by(uint64_t conn) const {
        return origin_conn_id == conn ||
               (plain_command() && writers &&
                std::binary_search(writers->ids.begin(), writers->ids.end(), conn));
    }
};

// The foreign-read lifetime marker occupies tail padding. Atomic entries are pooled by
// allocation class, so growing the header would change both the disabled allocation path and its
// cache geometry.
static_assert(sizeof(AtomicEntry) == 144);

// MKOPT3 item 1: the owner-local index of the pending list's keyed occurrences (FlatStore's
// atomic_index_* members; one per store, pointer in census word 0). One node per linked
// occurrence (record, index), chained per hash bucket in link order. Collapse removes a prefix of
// the list, so a key's occurrences leave its chain oldest first; growth re-chains every bucket in
// order, so the nodes of one hash keep their relative (list) order. Lookups filter a chain by the
// full hash, the record's membership word and the exact key: they visit exactly the occurrences
// the list walk visits, in the same order. A failed node allocation makes the index invalid
// (every reader walks the list, as before) until the list is empty again. FLUSH range records
// carry no keys and are never indexed (while one is linked the resolver takes the range path).
struct AtomicIndexNode {
    AtomicIndexNode* next = nullptr;
    AtomicIndexNode* prev = nullptr;  // questions about the present begin at the newest end
    AtomicEntry* entry = nullptr;
    uint64_t hash = 0;
    uint32_t index : 31 = 0;
    // This version is decided, and everything of its hash further back is refused or decided with no
    // higher ticket (FlatStore::atomic_from). That stays true: records are only added in front.
    uint32_t on_top : 1 = 0;
    // Negative filter in the node's former padding. Always verify the full ID.
    uint32_t origin_low = 0;
};
static_assert(sizeof(AtomicIndexNode) == 40);
struct AtomicPinIndex;
struct AtomicKeyIndex {
    struct Bucket {
        AtomicIndexNode* head = nullptr;
        AtomicIndexNode* tail = nullptr;
    };
    struct Slab {
        static constexpr uint32_t kNodes = 51;  // 2 KB
        Slab* next = nullptr;
        AtomicIndexNode nodes[kNodes];
    };
    static constexpr size_t kInline = 64 / sizeof(AtomicEntry*);
    static constexpr uint32_t kInitialBits = 6;
    static constexpr uint32_t kMaxBits = 24;
    Bucket* buckets = nullptr;
    uint32_t bits = 0;  // log2(bucket count); 0 while no bucket array exists
    bool valid = true;  // false: a node allocation failed; lookups walk until the list empties
    bool test_bypass = false;  // fixture images only (atomic_index_test_bypass)
    bool blocked = false, sweep_again = false;  // in the gap before nodes
    uint64_t nodes = 0;        // linked occurrences
    AtomicIndexNode* free = nullptr;
    Slab* slabs = nullptr;
    AtomicPinIndex* pins = nullptr;
    uint64_t lookups = 0;  // diagnostics (owner-local)
    uint64_t visited = 0;
    // The walk behind a stuck head (atomic_release_behind). Both cursors are predecessors,
    // valid only while the shard's count of freed records still matches. Of the records
    // already passed, remember the lowest ticket still waiting for a read or publication.
    const AtomicEntry* stuck = nullptr;
    AtomicEntry* sweep = nullptr;
    uint64_t sweep_freed = 0;
    uint64_t sweep_min = UINT64_MAX;
    uint64_t cleaned = 0;  // strict order: FlatStore::atomic_cleaned
    union {
        AtomicEntry* retry = nullptr;  // before the first undecided record
        uint64_t sweep_floor;          // blocked on a key or rollback: retry from the head
    };

    AtomicEntry* resume(AtomicEntry* head, uint64_t floor, uint64_t cutoff, bool valid_cursor) {
        if (valid_cursor && sweep) {
            if (sweep->next) return sweep;  // finish the visit, including appends, before a retry
            if (sweep_min >= floor || sweep_min > cutoff) {
                if (!blocked) {
                    sweep_again = false;
                    return retry ? std::exchange(retry, nullptr) : sweep;
                }
                if (!sweep_again && sweep_floor == floor) return sweep;
            }
        }
        blocked = sweep_again = false;
        retry = nullptr;
        sweep_min = UINT64_MAX;
        return head;
    }

    void keep(AtomicEntry* previous, uint64_t epoch, bool refused, uint64_t floor) {
        if (!epoch && !refused) {
            if (blocked)
                sweep_again = true;
            else if (!retry)
                retry = previous;
        } else if (!blocked) {
            // A handoff can depend on a later record, and a rollback can need space.
            // Keep the original full retry on a floor change, decision or later unlink.
            sweep_again |= retry != nullptr;
            blocked = true;
            sweep_floor = floor;
        }
    }
    uint32_t bucket_of(uint64_t hash) const {
        return static_cast<uint32_t>((hash * 0x9e3779b97f4a7c15ULL) >> (64 - bits));
    }
    const AtomicIndexNode* chain(uint64_t hash) const { return buckets[bucket_of(hash)].head; }
};

// Owner-local protection installed while a cross-owner script is staged.  It deliberately lives
// beside the cold MVCC list rather than in KvObj. Script PIN and unit-intent paths allocate it
// lazily; trailing key bytes do not borrow the IO request buffer. The shard owner maintains refs
// and links, with post-join cleanup for abandoned pins. Allocation failure is returned by the
// pin helpers; list publication is owner-local, with release updates to the activity counters.
struct AtomicScriptIntent {
    uint32_t key_ns = 0;
    uint32_t kind = 0;  // 0: script PIN; 1: unit key; 2: unit shard
    AtomicScriptIntent* next = nullptr;
    uint64_t hash = 0;
    uint32_t refs = 0;
    uint32_t key_len = 0;
    char* key_data() { return reinterpret_cast<char*>(this + 1); }
    const char* key_data() const { return reinterpret_cast<const char*>(this + 1); }
};
static_assert(sizeof(AtomicScriptIntent) == 32);
static_assert(offsetof(AtomicScriptIntent, kind) == 4);
static_assert(offsetof(AtomicScriptIntent, next) == 8);
static_assert(offsetof(AtomicScriptIntent, hash) == 16);
static_assert(offsetof(AtomicScriptIntent, refs) == 24);
static_assert(offsetof(AtomicScriptIntent, key_len) == 28);

// Only the kind-0 prefix participates. Its nodes own immutable key bytes.
// Store each predecessor link so UNPIN in declaration order stays constant
// work even though PIN inserted at the head. *end is the first unit intent.
struct AtomicPinIndex {
    struct Key {
        uint64_t hash;
        Slice bytes;
        bool operator==(const Key& other) const {
            TOMO_EXECLIN_VISIT(pin);
            return hash == other.hash && bytes.key_eq(other.bytes);
        }
    };
    struct Hash {
        size_t operator()(const Key& key) const noexcept { return key.hash; }
    };
    static Key name(const AtomicScriptIntent& pin) {
        return {pin.hash, Slice(pin.key_data(), pin.key_len, pin.key_ns)};
    }
    std::unordered_map<Key, AtomicScriptIntent**, Hash> links;
    AtomicScriptIntent** end = nullptr;
    void relink(AtomicScriptIntent** link) {
        if (*link && !(*link)->kind)
            links.at(name(**link)) = link;
        else
            end = link;
    }
};

// Prefix allocated before kind-1/2 intents by atomic_unit_pin; kind-0 PIN nodes have no prefix.
// The prefix preserves AtomicScriptIntent's offsets and key-matching predicates for both kinds.
// Borrows a transaction/group and its atomic decisions; the command layer must retain them.
// For group units atomic_free_unit_intent finishes watch claims and retire claims on the intent's
// shard, then release-decrements watch_refs. The shard owner accesses the prefix;
// atomic_intent_unit requires the prefixed allocation and does not validate that precondition.
struct UnitRef {
    enum class Kind : uint8_t { Txn, Group };
    std::atomic<uint64_t>* epoch = nullptr;
    std::atomic<bool>* aborted = nullptr;
    const void* unit = nullptr;
    Kind unit_kind = Kind::Txn;
    uint64_t age_ns = 0;
    uint32_t age_io = 0;
    uint32_t age_seq = 0;
};
static_assert(sizeof(UnitRef) % alignof(AtomicScriptIntent) == 0);
// A group already owns a stable slot for each participating shard. Its
// wildcard uses the same prefix as an allocated intent, but needs no
// allocation of its own. Only the owner touches it after publication.
struct GroupIntent {
    UnitRef unit;
    AtomicScriptIntent intent;
};
static_assert(offsetof(GroupIntent, intent) == sizeof(UnitRef));
inline UnitRef& atomic_intent_unit(AtomicScriptIntent& intent) {
    return *(reinterpret_cast<UnitRef*>(&intent) - 1);
}
inline const UnitRef& atomic_intent_unit(const AtomicScriptIntent& intent) {
    return *(reinterpret_cast<const UnitRef*>(&intent) - 1);
}
void atomic_cancel_unit_record(AtomicEntry&);
void atomic_cancel_unit_intent(AtomicScriptIntent&);
void atomic_shutdown_unit_intent(AtomicScriptIntent&);
// Out-of-line destruction keeps unit-specific reference release outside the owner unpin walk.
void atomic_free_unit_intent(UnitRef*);

// The keys of unfinished reads that take more than one step: those that an EXEC reads on this shard,
// and those that a SORT with BY or GET has read here and may come back from (sort_keep). A write to
// one of them leaves the old value behind as a version, and the read goes on at its cut. Counting
// cells and no list of keys, because many can read one hot key at once. A collision costs a version
// nobody needs. Owner-local. Default engine only: the strict engine claims the keys, and has another list
// for the moment between the end of a claim and that at which the unit can be seen (order::UnseenReads).
struct KeptReads {
    static constexpr uint32_t kCells = 1024;  // as order::KeyMarks::kPinCells
    uint32_t units = 0;
    uint32_t whole = 0;  // of these, EXECs that read the whole shard
    uint32_t cells[kCells] = {};
    // The low bits chose the shard.
    uint32_t& cell(uint64_t hash) { return cells[(hash * 0x9e3779b97f4a7c15ULL) >> 54]; }
};
static_assert(KeptReads::kCells == 1u << (64 - 54));

// What the commands of a connection have found on keys that they have not written: the source of a COPY, the
// keys of a script that only reads. Such a command looks at the newest state. A read of one of these keys
// that the connection has sent behind it can have an older cut, so it reads at the ticket of that look.
// (A key that a command writes has a version of the connection's own.) Owner only. In the default order only
// keys with versions get here. In strict order, only what a command on one shard has read whose ticket the
// prefix M has not reached yet (FlatStore::strict_note_unseen): every other one is over once M is there.
class Looks {
    struct Key {
        uint64_t conn, hash;
        bool operator==(const Key&) const = default;
    };
    struct Hash {
        size_t operator()(const Key& key) const {
            return (key.conn * 0x9e3779b97f4a7c15ULL) ^ key.hash;
        }
    };
    std::unordered_map<Key, uint64_t, Hash> tickets_;
    size_t full_ = 64;
    uint64_t lost_ = 0;  // no memory: every read of a key with versions reads at this ticket

public:
    // `seen`: every read under way or still to come has a cut at this ticket or above, so a look up to it is over.
    // False: no memory. In the default order it is lost then (lose), in strict order the command waits until M is there.
    [[nodiscard]] bool note(uint64_t conn, uint64_t hash, uint64_t ticket, uint64_t seen) {
        if (tickets_.size() >=
            full_) {  // twice what is left, so each look is visited twice at most
            std::erase_if(tickets_, [&](const auto& look) { return look.second <= seen; });
            full_ = std::max<size_t>(64, 2 * tickets_.size());
        }
        try {
            uint64_t& last = tickets_[{conn, hash}];
            last = std::max(last, ticket);
            return true;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    void lose(uint64_t ticket) { lost_ = std::max(lost_, ticket); }
    uint64_t at(uint64_t conn, uint64_t hash) const {
        const auto look = tickets_.find({conn, hash});
        return look == tickets_.end() ? lost_ : std::max(lost_, look->second);
    }
};

// FlatStore owns the pending lists, intent list and size-class pools. The shard owner mutates
// plain bookkeeping; shutdown drains it after workers join. Foreign read-local probes inspect
// the read_local_extended discriminator, initialized before arming and left fixed thereafter.
// Allocation failure is handled by FlatStore's prepare helpers, not this aggregate; no queue
// wait or publication barrier is implemented here.
struct AtomicPendingState {
    static constexpr uint32_t kPoolClasses = KvBlockCache::kClasses;
    AtomicEntry* head = nullptr;
    AtomicEntry* tail = nullptr;
    AtomicEntry* conn_heads[64] = {};
    uint32_t live = 0;
    // Keep the plain GET/SET no-record/no-intent check confined to live and this adjacent word:
    // atomic_has_records must not gain a second cache-line touch for script intents, nor for the
    // reads that EXECs keep (KeptReads, in strict order UnseenReads): those set the top bit. They are no activity of the
    // server's, so whatever counts that asks intents().
    static constexpr uint32_t kReadsKept = uint32_t{1} << 31;
    uint32_t script_intent_count = 0;
    uint32_t intents() const { return script_intent_count & ~kReadsKept; }
    AtomicScriptIntent* script_intents = nullptr;
    AtomicEntry* free_entries[kPoolClasses] = {};
    // The addresses of the value blocks of one size that wait for their next use, newest last. No chain
    // through the blocks: nobody has touched them since their values were displaced, so a look into one
    // waits for memory. How many there are and how much room: StoreReclaimState::spare_values.
    void** free_values[kPoolClasses] = {};
    uint32_t cached_entries = 0;
    // Read-local uses an extended allocation whose first member is this state. The discriminator
    // shares the four-byte gap before cleanup_fast with the flags/counts below; offsets are locked.
    bool read_local_extended = false;
    // Owner-task-only: an install span has physical candidates but is not linked yet. Eviction
    // cannot resolve their ownership until publication. Stored in the gap before cleanup_fast.
    bool group_installing = false;
    // Modulo-256 grouped-record count. finish_group_install updates it with group_installing;
    // range installs increment it alone, and atomic_unlink_conn decrements it alone.
    uint8_t group_records = 0;
    // FLUSH-only count, saturated at 255. A saturated release recounts before
    // publishing a smaller value, so arbitrarily many live ranges cannot wrap.
    uint8_t ranges = 0;
    uint64_t cleanup_fast = 0;
    uint64_t cleanup_slow = 0;
    size_t cached_entry_bytes = 0;
    size_t cached_value_bytes = 0;
    // Conservative cancellation census: script/EXEC entries and transaction intents,
    // retained through decision until owner unlink. AtomicEntry::range_padding bit 0
    // records membership; no published object or locked layout grows.
    uint64_t cancel_targets = 0;
    uint64_t cancel_walks_skipped = 0;
    uint64_t cancel_walks_taken = 0;
    // The census grows this state by exactly one cache line (24 bytes used, 40 reserved). The
    // read-local extension that follows it (ReadLocalStoreState) is cache-line aligned, so every
    // one of its fields moves by 64 bytes and keeps v1.0's line sharing; and the owner's
    // per-key census counters stay off the line that holds the publication word, which foreign
    // readers load. Do not use the reserve without re-deriving those offsets.
    // In the default engine: word 1 the KeptReads block, once an EXEC has kept a read here; word 2 the Looks;
    // word 3 the ticket up to which versions have left (atomic_cleaned).
    uint64_t census_reserved[5] = {};

    __attribute__((always_inline)) void finish_group_install() {
        // These two bytes are owner-only. Never widen this update over
        // read_local_extended: foreign readers inspect that immutable byte.
        group_installing = false;
        ++group_records;
    }
};

static_assert(sizeof(AtomicPendingState) == 1416);
// Ordinary owner writes check these adjacent words before choosing the versioned path.
static_assert(offsetof(AtomicPendingState, live) == 528);
static_assert(offsetof(AtomicPendingState, script_intent_count) == 532);
static_assert(std::endian::native == std::endian::little);
static_assert(offsetof(AtomicPendingState, group_installing) ==
              offsetof(AtomicPendingState, read_local_extended) + 1);
static_assert(offsetof(AtomicPendingState, group_records) ==
              offsetof(AtomicPendingState, read_local_extended) + 2);

static_assert(offsetof(AtomicPendingState, read_local_extended) == 1316);
static_assert(offsetof(AtomicPendingState, ranges) == 1319);

// Process-wide range-operation counters, separate for each compiled database namespace. Command
// decision and owner paths update atomics; INFO samples them. Relaxed operations supply counts, not a fence
// or an internally consistent snapshot of all fields. They own no per-store memory.
struct AtomicFlushCounters {
    std::atomic<uint64_t> units{0}, range_reads{0}, post_versions{0};
    std::atomic<uint64_t> script_conflicts{0}, collapses{0}, slow_collapses{0};
    std::atomic<uint64_t> slow_work{0};
};
inline AtomicFlushCounters atomic_flush_counters;
// Keep the cold clock helper outside the scatter translation unit to isolate its inlining
// budget from ordinary-command expiry work.
int64_t atomic_flush_now_ms();
[[gnu::cold, gnu::noinline]] bool atomic_flush_covers(const AtomicEntry&, Slice);
inline bool atomic_range_covers(const AtomicEntry& entry, Slice key) {
    return entry.namespace_range && (entry.range_all || entry.key_ns == key.ns);
}

// Borrowed resolver result for the store owner: value is not retained or freed by this wrapper.
// matched means some range or key record matched. physical is true when nothing matched or the
// physical candidate won; an invisible range-only match returns the physical object with physical
// false. Only value is read by current callers.
struct AtomicResolved {
    KvObj* value = nullptr;
    bool matched = false;
    bool physical = true;
};

// Owner-local scratch for one key's collapse. Keys and object/record pointers borrow storage
// retained by FlatStore until the collapse transfers or retires it. No independent publication
// or cleanup occurs here; the caller maintains those lifetimes through the entire walk.
struct AtomicCollapseKey {
    uint64_t hash = 0;
    Slice key;
    KvObj* base = nullptr;
    AtomicEntry* previous = nullptr;
    KvObj* winner = nullptr;
    KvObj* physical = nullptr;
    KvObj* physical_loser = nullptr;
    AtomicEntry* boundary = nullptr;
    uint32_t boundary_index = 0;
    uint64_t winner_epoch = 0;
    bool winner_set = false;
    // Program-order repair state for this key, carried along the collapse walk. `prev_epoch` is
    // the EFFECTIVE epoch assigned to the previous record for the key and `prev_conn_id` is the
    // connection that owned it; a following record from the same connection may never rank below
    // it, because one connection's records reach an owner in the order the client sent them.
    uint64_t prev_conn_id = 0;
    uint64_t prev_epoch = 0;
    bool prev_set = false;
};

// Owner-local scratch index into the collapse-key vector; zero marks an unoccupied slot.
struct AtomicCollapseSlot {
    uint64_t hash = 0;
    uint32_t index = 0;  // collapse_keys_ index + 1; zero is empty
};

// Owner-local duplicate-key scratch; the Slice borrows record key bytes for the traversal.
struct AtomicSeenKey {
    uint64_t hash;
    Slice key;
};

// An applied script and a conflicting writer arbitrate on its shared decision
// word. The abort sentinel is never a visible version, including in newest-write
// contexts whose cut is UINT64_MAX. No reader retries or waits on that decision.
inline constexpr uint64_t kAtomicCancelledEpoch = UINT64_MAX;
static uint64_t atomic_epoch(const AtomicEntry& entry) {
    const uint64_t epoch =
        entry.group_epoch ? entry.group_epoch->load(std::memory_order_acquire) : entry.epoch;
    return epoch == kAtomicCancelledEpoch ? 0 : epoch;
}

static uint64_t atomic_membership_bit(uint64_t hash) { return uint64_t{1} << (hash & 63); }

// One definition, shared with the owner's block cache so the two size-class tables cannot drift.
static uint32_t atomic_pool_class(size_t allocation) { return kv_block_class(allocation); }

}  // namespace tomo
