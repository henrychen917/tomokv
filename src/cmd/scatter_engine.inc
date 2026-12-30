#include "client_pause.h"
#include "command_keys.h"
// scatter_engine.inc — arena-backed scatter/gather state and execution engine.
//
// This file is textually included by xshard.cc. It deliberately remains part of that one
// translation unit and shares its anonymous namespace; there are no new external symbols or
// build-system inputs.

#include <bitset>
#include <type_traits>

namespace tomo {
namespace {
// How a cross-owner unit holds on to what its one expiry instant sees (core/expiry_cut.h). The
// strict engine pins the keys of its broad readers besides; a later attempt of a unit has a later
// instant, and the first one goes on covering it.
static_assert(ExpiryCuts::kLanes == kMaxThreads);
#if TOMO_STRICT_BUILD
static_assert(CommandClock::kLanes == kMaxThreads);
#endif
// On the unit's IO, before its first fragment can run.
int64_t expiry_instant_open(SnapshotCut& unit, uint32_t io) {
    return ExpiryCuts::enter(io, unit.expiry_ticket, CommandClock::now);
}
// On the owner that completes the unit. The IO repeats it for a unit that never ran.
void expiry_instant_close(SnapshotCut& unit) { ExpiryCuts::leave(unit.expiry_ticket); }

// Nothing reads at this cut any more: tell the IO that holds it, so that its floor moves on. Idempotent.
void read_cut_done(Server& server, SnapshotCut& unit, uint32_t io) {
    if (unit.snapshot_registered &&
        !unit.snapshot_complete.exchange(true, std::memory_order_acq_rel))
        server.note_atomic_snapshot_complete(io);
}

#if !TOMO_STRICT_BUILD
// The newest moment a unit can read at. The commit cut and the instant belong together: the clock
// did not move while the cut was drawn. Everything that is over by now is in the cut, but tickets
// up to it can still be undecided, and whoever reads at it has to see to that.
struct ReadMoment {
    uint64_t cut;
    int64_t instant_ms;
};
ReadMoment read_moment_draw(Server& server) {
    for (int64_t before = now_realtime_ms();;) {
        const uint64_t cut = server.atomic_commit_drawn();
        const int64_t after = now_realtime_ms();
        if (before == after) return {cut, after};
        before = after;
    }
}
#endif
enum class Kind : uint8_t {
    AllShards,
    RandomKey,
    DatabaseInfo,
    Swapdb,
    DebugReload,
    DebugLoadAof,
    DebugBorrowCount,
    DbsizeExact,
    Mget,
    Mset,
    Del,
    Unlink,
    Exists,
    Touch,
    Keys,
    Pfcount,
    Xread,
    Xreadgroup,
    Lcs,
    Msetnx,
    Rename,
    Renamenx,
    Copy,
    Smove,
    Lmove,
    Rpoplpush,
    Sinter,
    Sunion,
    Sdiff,
    Sintercard,
    Sinterstore,
    Sunionstore,
    Sdiffstore,
    Zunion,
    Zinter,
    Zdiff,
    Zintercard,
    Zunionstore,
    Zinterstore,
    Zdiffstore,
    Bitop,
    Pfmerge,
    Lmpop,
    Zmpop,
    Zrangestore,
    Sort,
    Geosearchstore,
    Georadius,
    Georadiusbymember,
    Script,
    Flush,
};
static_assert(static_cast<unsigned>(Kind::Flush) == static_cast<unsigned>(Kind::Script) + 1);

// Place: an escalated attempt's first wave (placement in timestamp order, then the read at UINT64_MAX).
enum class ScriptPhase : uint8_t { None, Pin, Read, Run, Validate, Apply, Unpin, Place };
#if TOMO_STRICT_BUILD
void strict_collect_enter(order::ReadCollect&, Shard&, uint64_t, int64_t, bool);
bool strict_collect_validate(order::ReadCollect&, Shard&, Server&, uint64_t);
void strict_collect_covered(order::ReadCollect&, Server&);
#endif

enum class BitOperation : uint8_t { And, Or, Xor, Not };
enum class ZAggregate : uint8_t { Sum, Min, Max };

enum class WorkError : uint8_t {
    None,
    WrongType,
    BadHll,
    CorruptHll,
    Oom,
    Maxmemory,
    InsertFailed,
    Corrupt,
    GeoMember,
    LogClosed  // the append-only log cannot take this group
};
enum class FinalReply : uint8_t {
    None,
    Ok,
    Integer,
    Nil,
    NullArray,
    Bulk,
    Array,
    Lmpop,
    Zmpop,
    SortConversion,
    Work,
    NoSuchKey,
    SameObject,
    QueueFull,
    Internal,
    Lcs,
    LcsError,
    Prepared
};
enum class PopReplyShape : uint8_t { Mpop, ListPair, ZsetTriple };
enum class ValueKind : uint8_t { Nil, Inline, Borrow, Owned };

struct ObjectImage {
    bool present = false;
    // In-memory rewrites carry the physical deadline reservation separately from logical TTL.
    // Persistence/reload starts a new lifetime and does not serialize this field.
    bool reserve_ttl_slot = false;
    // Collections only: the source key was in the EXPANDED (skiplist/hashtable/deque) encoding
    // rather than the compact one. The image interface retains source encoding independently
    // of the encoding-free payload. `encoding` below is the SNAPSHOT type byte, 0 for zsets.
    bool expanded = false;
    Type type = Type::String;
    uint8_t encoding = 0;
    // GEO STORE replaces the value like Redis setKey: retain the destination's LRU/LFU.
    // Read it only on the applying owner, never from a coordinator snapshot.
    bool preserve_eviction_meta = false;
    // An atomic-0 RENAME/RENAMENX/MOVE destination; its source may already be erased.
    bool mover_install = false;
    bool member_present = false;
    uint32_t entries = 0;
    int64_t expire_at_ms = -1;
    std::vector<uint8_t> payload;
};

// A copied value either fits in the pointer itself or names bytes packed by
// the owning shard. Only Borrow transfers a store reference to the send path.
struct ValueSlot {
    static constexpr uint32_t kInline = sizeof(const char*);
    union {
        const char* ptr;
        char small[kInline];
    };
    uint32_t len;
    int16_t shard;
    ValueKind kind = ValueKind::Nil;
};
static_assert(sizeof(ValueSlot) == 2 * sizeof(void*));
static_assert(INT16_MAX >= UINT8_MAX);

struct GroupAux {
    std::vector<std::string> keys_result;
    AtomicEntry* flush_range = nullptr;
    bool flush_changed = false;
    bool flush_waiting = false;
    std::unique_ptr<DatabaseStatsTable> database_stats;
    FlatStore::RandomKeyCursor randomkey;
};

// Groups are dense (one record per touched shard), and each owns one range in key_order[].
// No per-group vector exists on the common path.
struct alignas(64) ShardGroup {
    int32_t shard = -1;
    uint32_t begin = 0;
    uint32_t count = 0;
    uint32_t snapshot_waits =
        0;  // the key that the gate of a save asks first (snapshot_prepare_keys)
    uint64_t membership = 0;
    union {
        uint64_t scan_cursor = 0;  // KEYS and its like: a shard in many steps
        uint64_t random_weight;    // RANDOMKEY in a writing EXEC, before the draw
        // A command that is cut by worker (ScatterState::units): its groups are the parts, and those of
        // one worker form a chain in the order of the shards. The first ones come first in the table.
        struct {
            uint16_t first;  // index of the first part of this worker
            uint16_t next;   // index of the next part. 0: none, for that one is always a first part
            uint16_t parts;  // in the first part: how many there are
            uint16_t
                left;  // in the first part, owner only: how many are not done. 0: not opened yet
        } unit;
    };
    bool swap_ready = false;
    WorkError error = WorkError::None;
    uint8_t wb_done = 0;  // former padding: policy-2 per-fragment release/acquire via atomic_ref
    bool reload_installed = false;  // former padding: a DEBUG loader's owner step, owner-only
    uint8_t cut_released = 0;       // KEYS owner release, IO acquire
    bool filled = false;            // MGET owner initialized every slot, even on a later error
    uint16_t extra_lines = 0;       // for values, behind the slots of `cell`
    GroupAux* aux = nullptr;        // KEYS / capture-safe FLUSH only
    ValueSlot* cell = nullptr;
    ScatterBlock* spill = nullptr;
};
static_assert(sizeof(ShardGroup) == 64 && alignof(ShardGroup) == 64);
static_assert(std::atomic_ref<uint8_t>::is_always_lock_free);

struct KeyRef {
    uint64_t hash = 0;
    uint32_t arg = 0;
    int32_t shard = -1;
    KvObj* stable_object = nullptr;  // value-backed entry key identity
    KvObj* key_anchor = nullptr;     // uninstalled value ownership, freed with ScatterState
};

struct ResultHeap {
    std::string bulk;
    std::vector<std::string> members;
    std::vector<double> scores;
    // SORT's GET projection: one flag per row in `members`, 0 = the pattern resolved to nothing and
    // the row is a RESP null (an empty element under STORE). Empty for every other command.
    std::vector<uint8_t> present;
    // LCS's answer. The heap sidecar already exists for computed results, and growing it costs
    // the arena nothing -- it is allocated only by commands that reach ensure_result().
    LcsResult lcs;
};

struct RouteKey {
    uint64_t hash = 0;
    uint32_t arg = 0;
    int32_t shard = -1;
};

// xshard_prepare has already parsed these values for execution. Passing that result into the key
// oracle avoids parsing option grammars or allocating parser scratch a second time on IO.
struct XshardKeyHints {
    uint32_t first = 0;
    uint32_t count = 0;
    uint32_t source = 1;
    uint32_t destination = 0;
    bool store = false;
};

enum class ImageRangeKind : uint8_t { Rank, Score, Lex };

struct ImageRangeOptions {
    ImageRangeKind kind = ImageRangeKind::Rank;
    bool reverse = false;
    bool limit_seen = false;
    int64_t offset = 0;
    int64_t limit = -1;
};

struct SortOptions {
    // Both preparation instantiations must retain PRE's inline copy.
    [[gnu::always_inline]] SortOptions& operator=(const SortOptions&) = default;
    bool alpha = false;
    bool descending = false;
    bool store = false;
    uint32_t store_arg = 0;
    int64_t offset = 0;
    int64_t count = -1;
    // BY/GET dereference (src/cmd/t_sort.cc).  by_arg == 0 means no BY was given; get_args holds
    // the argv index of each GET pattern in order.  Both stay empty for every SORT that does not
    // use them, so the ordinary form allocates nothing extra.
    uint32_t by_arg = 0;
    std::vector<uint32_t> get_args;
    // True once a pattern will actually READ a derived key: a '*'-bearing BY, or a GET that is
    // neither `#` nor globless. These forms take a source wave followed by owner-grouped BY
    // and page GET waves and therefore always carry the cross-shard engine's read/time cuts.
    bool deref = false;
    // True once the command needs the general path: any BY (including a `BY nosort`, which
    // suppresses ordering) or any GET (including `GET #`, which changes the reply shape).
    bool general() const { return by_arg != 0 || !get_args.empty(); }
};

enum class SortDerefWave : uint8_t { Source, Weights, Projection, Resolved };

struct SortDerefRequest {
    uint8_t ns = 0;
    std::string key;
    std::string field;
    std::string value;
    uint64_t hash = 0;
    size_t output = 0;
    int32_t shard = -1;
    bool present = false;
};

// Cold SORT-only state. The object itself is placement-constructed in the scatter arena; its
// vectors own the dynamic plan whose size cannot be known until the source image has been decoded.
struct SortDerefState {
    SortSpec spec;
    SortResolved resolved;
    std::vector<std::string> elements;
    std::vector<SortDerefRequest> requests;
    std::vector<uint32_t> key_order;
    SortDerefWave wave = SortDerefWave::Source;
#if !TOMO_STRICT_BUILD
    // Outside of a transaction (sort_keep): what it has read on a shard that a later wave can come to, by
    // shard. Only the shard's owner touches a row while a wave is under way.
    std::vector<std::vector<uint64_t>> kept;
    std::bitset<UINT8_MAX + 1u> later;  // of the shards seen by then, those that GET can lead to
    std::atomic<uint64_t> point{UINT64_MAX};  // its cut, for the writers (FlatStore::atomic_unseen)
    WorkError failed = WorkError::None;       // the answer when the last wave only lets go
    bool keeping() const {
        return std::any_of(kept.begin(), kept.end(), [](const auto& row) { return !row.empty(); });
    }
#else
    static constexpr bool keeping() { return false; }
#endif

    bool gathering() const {
        return wave == SortDerefWave::Weights || wave == SortDerefWave::Projection;
    }
};

struct ImageScoreRange {
    double min = 0;
    double max = 0;
    bool min_exclusive = false;
    bool max_exclusive = false;
};

enum class ImageInfinity : int8_t { Minus = -1, Finite = 0, Plus = 1 };
struct ImageLexBound {
    ImageInfinity infinity = ImageInfinity::Finite;
    Slice value;
    bool exclusive = false;
};
struct ImageLexRange {
    ImageLexBound min, max;
};

struct ImageRangeSpec {
    int64_t rank_start = 0;
    int64_t rank_stop = 0;
    ImageScoreRange score;
    ImageLexRange lex;
};

bool is_two_hop(Kind kind) { return kind >= Kind::Msetnx; }
bool is_store_setop(Kind kind) {
    return kind == Kind::Sinterstore || kind == Kind::Sunionstore || kind == Kind::Sdiffstore;
}
bool is_plain_setop(Kind kind) {
    return kind == Kind::Sinter || kind == Kind::Sunion || kind == Kind::Sdiff;
}
bool is_store_zsetop(Kind kind) {
    return kind == Kind::Zunionstore || kind == Kind::Zinterstore || kind == Kind::Zdiffstore;
}
bool is_plain_zsetop(Kind kind) {
    return kind == Kind::Zunion || kind == Kind::Zinter || kind == Kind::Zdiff;
}
bool is_any_zsetop(Kind kind) {
    return is_plain_zsetop(kind) || is_store_zsetop(kind) || kind == Kind::Zintercard;
}
bool is_geo_kind(Kind kind) {
    return kind == Kind::Geosearchstore || kind == Kind::Georadius ||
           kind == Kind::Georadiusbymember;
}
// One wave: all that it has to do on one worker can travel as one task. (Of MSETNX only with atomic 1.)
bool cuts_by_worker(Kind kind) {
    switch (kind) {
        case Kind::Mget:
        case Kind::Mset:
        case Kind::Exists:
        case Kind::Touch:
        case Kind::Pfcount:
        case Kind::Lcs:
        case Kind::Sintercard:
        case Kind::Zintercard:
        case Kind::Del:
        case Kind::Unlink:
        case Kind::Msetnx:
            return true;
        default:
            return is_plain_setop(kind) || is_plain_zsetop(kind);
    }
}
bool is_atomic_write_kind(Kind kind) {
    return kind == Kind::Mset || kind == Kind::Msetnx || kind == Kind::Del || kind == Kind::Unlink;
}

bool is_atomic_apply_kind(Kind kind, bool sort_store, bool geo_store = false) {
    return kind == Kind::Bitop || kind == Kind::Pfmerge || kind == Kind::Rename ||
           kind == Kind::Renamenx || kind == Kind::Copy || kind == Kind::Smove ||
           kind == Kind::Lmove || kind == Kind::Rpoplpush || is_store_setop(kind) ||
           is_store_zsetop(kind) || kind == Kind::Zrangestore ||
           (kind == Kind::Sort && sort_store) || (is_geo_kind(kind) && geo_store);
}

bool is_atomic_pop_kind(Kind kind) { return kind == Kind::Lmpop || kind == Kind::Zmpop; }

template <typename T>
[[gnu::always_inline]] inline size_t carve_size(size_t& offset, uint32_t count) {
    if (!count) return offset;
    const size_t align = alignof(T);
    offset = (offset + align - 1) & ~(align - 1);
    const size_t at = offset;
    if (count > (std::numeric_limits<size_t>::max() - offset) / sizeof(T)) {
        offset = std::numeric_limits<size_t>::max();
        return offset;
    }
    offset += sizeof(T) * static_cast<size_t>(count);
    return at;
}

// `admit` sees the payload's size before any memory is taken for it, and may refuse it.
template <typename Admit>
bool serialize_object(KvObj* object, ObjectImage& image, Admit&& admit) {
    image = ObjectImage{};
    if (!object) return true;
    image.present = true;
    image.type = static_cast<Type>(object->type);
    if (image.type != Type::String) {
        const CollectionRef ref(object);
        image.entries = ref.entries();
        image.expanded = ref.encoding() != CollectionEncoding::Compact;
    }
    image.expire_at_ms = object->expire_at_ms();
    image.reserve_ttl_slot = object->has_ttl_slot();
    const SnapshotTypeHooks& hooks = snapshot_type_hooks(image.type);
    SnapshotSaveCursor cursor;
    if (!hooks.begin_save || !hooks.read_save ||
        hooks.begin_save(*object, cursor, image.encoding) != SnapshotHookStatus::Ok ||
        cursor.total > UINT32_MAX || !admit(uint64_t{cursor.total}))
        return false;
    try {
        image.payload.resize(static_cast<size_t>(cursor.total));
    } catch (const std::bad_alloc&) {
        return false;
    }
    while (cursor.offset < cursor.total) {
        size_t written = 0;
        if (hooks.read_save(cursor, image.payload.data() + cursor.offset,
                            image.payload.size() - static_cast<size_t>(cursor.offset),
                            written) != SnapshotHookStatus::Ok ||
            !written)
            return false;
    }
    return true;
}

bool serialize_object(KvObj* object, ObjectImage& image) {
    return serialize_object(object, image, [](uint64_t) { return true; });
}

SnapshotHookStatus load_object_image(Slice key, const ObjectImage& image, const TypeLimits& limits,
                                     KvObj*& object, FlatStore& store) {
    object = nullptr;
    const SnapshotTypeHooks& hooks = snapshot_type_hooks(image.type);
    if (!hooks.load || image.payload.size() > UINT32_MAX) return SnapshotHookStatus::Corrupt;
    const Slice payload(reinterpret_cast<const char*>(image.payload.data()),
                        static_cast<uint32_t>(image.payload.size()));

    // Snapshot hooks intentionally know only logical deadlines because persistence starts a new
    // in-memory lifetime. Internal images additionally need to retain a PERSISTed physical slot.
    // Give those loaders a private, immediately-expired deadline to allocate the slot, then clear
    // it before publication. A hash loader may replace 0 with its own expired-key marker when all
    // field TTLs elapsed; preserve that marker instead of resurrecting an empty hash.
    constexpr int64_t kReserveSlotDeadline = 0;
    const bool materialize_slot = image.reserve_ttl_slot && image.expire_at_ms < 0;
    const int64_t construction_deadline =
        materialize_slot ? kReserveSlotDeadline : image.expire_at_ms;
    SnapshotHookStatus loaded;
    if (store.can_load_fit_string(image.type, image.encoding)) {
        object = store.make_set_string(key, payload, image.expire_at_ms, image.reserve_ttl_slot);
        return object ? SnapshotHookStatus::Ok : SnapshotHookStatus::Oom;
    }
    // A unit judges the fields of its copies, too, by its own instant.
    loaded = hooks.load(key, image.encoding, construction_deadline, payload, limits,
                        store.cached_now_ms(), object);
    if (loaded != SnapshotHookStatus::Ok || !object || !materialize_slot) return loaded;
    if (!object->has_ttl_slot()) {
        kvobj_free(object);
        object = nullptr;
        return SnapshotHookStatus::Corrupt;
    }
    if (object->expire_at_ms() == kReserveSlotDeadline) object->set_expire_at_ms(kNoTtlDeadline);
    return SnapshotHookStatus::Ok;
}

// Redis takes the OOM decision once, before a command changes anything (DENYOOM), and
// never refuses a running command half way; SMOVE, RENAME, RENAMENX and MOVE have no DENYOOM at
// all. A two-key mover's owner task therefore installs with this shard's budget lifted, so a
// refused destination can never follow an applied source change. The eviction cycle and the
// next gated write pay any overshoot back, exactly as for an admitted FUNCTION.
using MoverMemoryScope = MemoryLimitLift;

template <bool kNotify>
WorkError apply_image(Shard& shard, Slice key, uint64_t hash, const ObjectImage& image,
                      bool suppress_del = false) {
    if (!image.present) {
        if constexpr (kNotify)
            notify_erase_image(shard, hash, key, suppress_del);
        else if (suppress_del)
            shard.store().erase_resident(hash, key);
        else
            shard.store().erase(hash, key);
        return WorkError::None;
    }
    std::optional<MoverMemoryScope> mover_memory;
    if (image.mover_install) mover_memory.emplace(shard.store());
    KvObj* object = nullptr;
    const SnapshotHookStatus loaded =
        load_object_image(key, image, shard.type_limits(), object, shard.store());
    if (loaded == SnapshotHookStatus::Oom) return WorkError::Oom;
    if (loaded != SnapshotHookStatus::Ok || !object) return WorkError::Corrupt;
    if (image.preserve_eviction_meta) geo_store_preserve_metadata(shard, key, hash, object);
    const FlatStore::InsertResult result = shard.store_insert<kNotify>(hash, object);
    if (result == FlatStore::InsertResult::Inserted) {
        shard.store().note_loaded_object(hash, object);
        return WorkError::None;
    }
    kvobj_free(object);
    return result == FlatStore::InsertResult::MaxmemoryOom ? WorkError::Maxmemory
                                                           : WorkError::InsertFailed;
}

template <bool kNotify>
WorkError store_xstring(Shard& shard, Slice key, uint64_t hash, Slice value,
                        int64_t expire_at_ms = -1, bool integer_encode = true,
                        bool reserve_ttl_slot = false) {
    const XshardStringStoreResult stored =
        kNotify ? xshard_store_string_notify(shard, key, hash, value, expire_at_ms, integer_encode,
                                             reserve_ttl_slot)
                : xshard_store_string(shard, key, hash, value, expire_at_ms, integer_encode,
                                      reserve_ttl_slot);
    switch (stored) {
        case XshardStringStoreResult::Stored:
            return WorkError::None;
        case XshardStringStoreResult::Oom:
            return WorkError::Oom;
        case XshardStringStoreResult::Maxmemory:
            return WorkError::Maxmemory;
        case XshardStringStoreResult::InsertFailed:
            return WorkError::InsertFailed;
    }
    return WorkError::InsertFailed;
}

WorkError apply_image_selected(bool notify, Shard& shard, Slice key, uint64_t hash,
                               const ObjectImage& image, bool suppress_del = false) {
    return notify ? apply_image<true>(shard, key, hash, image, suppress_del)
                  : apply_image<false>(shard, key, hash, image, suppress_del);
}

WorkError store_xstring_selected(bool notify, Shard& shard, Slice key, uint64_t hash, Slice value,
                                 int64_t expire_at_ms = -1, bool integer_encode = true,
                                 bool reserve_ttl_slot = false) {
    return notify ? store_xstring<true>(shard, key, hash, value, expire_at_ms, integer_encode,
                                        reserve_ttl_slot)
                  : store_xstring<false>(shard, key, hash, value, expire_at_ms, integer_encode,
                                         reserve_ttl_slot);
}

bool is_element_mover(Kind kind) {
    return kind == Kind::Smove || kind == Kind::Lmove || kind == Kind::Rpoplpush;
}

bool is_two_key_mover(Kind kind) {
    return is_element_mover(kind) || kind == Kind::Rename || kind == Kind::Renamenx;
}

// Phase-two kinds with an out-of-line atomic-0 owner apply: RENAME, RENAMENX (and MOVE), COPY
// and the element movers. One contiguous range, so the phase-two dispatch keeps its shape.
bool is_plain_hop_kind(Kind kind) {
    static_assert(static_cast<unsigned>(Kind::Rpoplpush) - static_cast<unsigned>(Kind::Rename) ==
                  5);
    return static_cast<unsigned>(kind) - static_cast<unsigned>(Kind::Rename) <= 5;
}

WorkError element_work_error(XshardElementResult result) {
    switch (result) {
        case XshardElementResult::Ok:
        case XshardElementResult::Missing:
            return WorkError::None;
        case XshardElementResult::WrongType:
            return WorkError::WrongType;
        case XshardElementResult::Oom:
            return WorkError::Oom;
        case XshardElementResult::Maxmemory:
            return WorkError::Maxmemory;
        case XshardElementResult::InsertFailed:
            return WorkError::InsertFailed;
    }
    return WorkError::InsertFailed;
}

}  // namespace

struct alignas(64) OwnerRecordRefs {
    // A slot is touched only by its executor: every shard mapped to one owner is serialized there.
    // A shard transfer first moves its pending records off the slot (atomic_rehome_owner_refs,
    // every executor quiesced), so a record's new owner never writes its old owner's slot.
    // Cache-line spacing prevents cleanup on distinct owners from bouncing a shared counter line.
    // A pre-counted standalone wave starts nodes at one. That completion sentinel prevents cleanup
    // of an early-aborted entry from taking the count to zero before the owner's last task runs.
    uint32_t nodes = 0;
    uint32_t remaining = 0;
    uint32_t group_count = 0;
};

// The read cut lives in the shared SnapshotCut base so a transaction can hold one through the
// same per-IO-thread floor arithmetic (see xshard.h).  Member names are unchanged, so every
// state->snapshot / state->snapshot_registered reference below still resolves.
// Each slot is exclusively written by its shard owner. The dispatcher's map and
// allocation metadata are immutable after publication, on separate lines.
struct alignas(64) TxnGroupSlot {
    uint8_t arrived = 0;
    bool absent = false;
    TxnPlaceBlocker place_blocker;
    GroupIntent anchor;
    std::span<TxnClaim> packed;
    std::vector<TxnClaim> claims;
    std::vector<TxnClaim> retire_claims;
    std::span<TxnClaim> local() {
        return packed.empty() ? std::span<TxnClaim>(claims) : packed;
    }
};
static_assert(alignof(TxnGroupSlot) == 64 && sizeof(TxnGroupSlot) % 64 == 0);

struct TxnGroupSlots {
    std::array<uint16_t, 256> index{};
    std::unique_ptr<TxnGroupSlot[]> data;
    uint32_t count = 0;
    void init(uint32_t n, const ShardGroup* groups = nullptr, const bool* participating = nullptr) {
        index.fill(UINT16_MAX);
        data = std::make_unique<TxnGroupSlot[]>(n);
        count = n;
        if (participating) {
            uint16_t slot = 0;
            for (uint32_t sid = 0; sid < index.size(); ++sid)
                if (participating[sid]) index[sid] = slot++;
        } else {
            for (uint32_t i = 0; i < n; ++i) index[groups ? groups[i].shard : i] = i;
        }
    }
    TxnGroupSlot& at(uint32_t sid) const {
        if (sid >= index.size() || index[sid] == UINT16_MAX) std::abort();
        return data[index[sid]];
    }
};
// Preserve the shard-indexed access surface used by the conflict visitor. It
// resolves through an immutable compact map, never an owner-written index.
template <auto Member>
struct TxnGroupField {
    TxnGroupSlots* slots;
    decltype(auto) operator[](uint32_t sid) const { return slots->at(sid).*Member; }
};

struct TxnGroupAttempt {
    alignas(64) std::atomic<TxnPhase> phase{TxnPhase::Placing};
    alignas(64) uint64_t age_ns = 0;
    uint32_t age_io = 0;
    uint32_t age_seq = 0;
    uint32_t attempt = 0;
    uint32_t lapses = 0;  // attempts that ended because a key had ended (LiveUntil)
    alignas(64) MultiRetryNode retry{nullptr, nullptr, MultiRetryNode::Kind::Group};
    alignas(64) std::atomic<uint32_t> arrivals{0};
    alignas(64) std::atomic<uint32_t> placements{0};
    alignas(64) uint32_t participants = 0;
    // Declared before slots so bytes also outlive every claim's destructor.
    std::unique_ptr<char[]> claim_bytes;
    std::vector<Slice> claim_keys;
    std::unique_ptr<TxnClaim[]> packed;
    TxnGroupSlots slots;
    TxnGroupField<&TxnGroupSlot::arrived> arrived{&slots};
    TxnGroupField<&TxnGroupSlot::place_blocker> place_blockers{&slots};
    TxnGroupField<&TxnGroupSlot::claims> claims{&slots};
    TxnGroupField<&TxnGroupSlot::retire_claims> retire_claims{&slots};
    std::unique_ptr<ShardGroup[]> placement_groups;
    alignas(64) TxnRefusal refusal;  // written by any owner that a blind group refuses
    // A pop over keys of several shards (txn_pop.inc).
    std::atomic<uint64_t> pop_empty{
        0};  // positions that are empty and claimed (such a pop has 64 at most)
    std::atomic<bool> pop_done{
        false};  // an owner has the outcome: popped, or the first key is of another type
    bool pop_changed = false;  // popped
    bool pop_logged = false;   // and that is in the log
    bool pop_light = false;    // claims only what it finds empty
    bool pop_alone = false;    // only the owner of the first key is asked so far
    std::atomic<int64_t> live_until{
        LiveUntil::kNoDeadline};  // of the keys found alive so far (LiveUntil)
    // Preserve the c1 alignment, stride and position of flush_barrier.
    unsigned char reserved_[75];
    // BUGS15: a FLUSH group's count of the admission barrier (Server::census_barrier_raise), held
    // from its first refused arrival/placement until it completes (flush_complete) or its state is
    // destroyed; a retry's new attempt takes it over (txn_group_redispatch). Cold sidecar only.
    std::atomic<bool> flush_barrier{false};
};

#if TOMO_STRICT_BUILD
// MKOPT lean optimistic strict reader (MGET, EXISTS, TOUCH): one scatter round whose fragments
// record each key's change mark, then a coordinator check (strict_lean_round2). Written by the IO
// before publication and by the coordinating owner between waves; every wave's tasks are posted
// after those writes, and the fragments' acq_rel decrements of `pending` order all of a wave
// before its coordinator. Never written concurrently.
struct StrictLeanState {
    order::LeanKey* keys = nullptr;      // arena, key_count
    order::LeanGroup* groups = nullptr;  // arena, group_cap
    Client* client = nullptr;            // the public Op, for retries and the claim fallback
    uint64_t op = 0;
    MultiRetryNode node;              // claim-fallback hand-off to the owning IO
    uint32_t map_epoch = 0;           // the database map the keys were routed with
    uint8_t attempt = 0;              // optimistic attempts started
    uint8_t wave = 0;                 // 0: gather wave, 1: owner validation wave
    std::atomic<bool> failed{false};  // an owner validation fragment failed
    // STRICT14 LEANWIN: the reader's admission-only slot in its IO's window. window_slot: a slot is
    // held (written by the IO before the first wave is published, and by the IO alone afterwards,
    // only while no fragment of the reader runs); window_index: its place in the IO's
    // ScatterArenaPool::lean_slots_ (IO-private); window_done: an owner accepted the reader (the
    // IO frees the slot at its next refresh_snapshot_floor, as it frees a completed cut).
    bool window_slot = false;
    uint32_t window_index = UINT32_MAX;
    std::atomic<bool> window_done{false};
#if defined(TOMO_STRICT14_NC_R2IO_EARLY)
    // Negative-control image only: 3 = the early check is queued, 1 = it accepted, 2 = it failed.
    uint8_t nc_early = 0;
#endif
};
#endif
struct ScatterState : SnapshotCut {
    ~ScatterState() { notify_discard_batch(notify.exchange(nullptr)); }
    // IO-only, in the gap before pending. The retired ring uses no allocation.
    uint64_t arena_generation = 0;
    ScatterState* retired_next;
    // MGET owns spill and collection state. A short MSET can use the
    // same space for its immutable order without adding an arena line.
    struct MgetLifetime {
        ScatterCache* cache;
        bool cells_pending;
        bool has_spills;
    };
    struct WriteOrder {
        uint32_t
            slots[(64 - sizeof(SnapshotCut) - sizeof(arena_generation) - sizeof(retired_next)) /
                  sizeof(uint32_t)];
    };
    union {
        MgetLifetime mget{};
        WriteOrder write_order;
    };
    alignas(64) std::atomic<uint32_t> pending{0};
    // Pending group entries may retain this state after reply retirement, hence record_refs.
    alignas(64) std::atomic<uint32_t> record_refs{0};
    // A watched-key reservation names the group decision too.  It holds this second lifetime pin
    // until its owner shard consumes the published decision, including groups that install no
    // MVCC record (for example a failed conditional write).
    std::atomic<uint32_t> watch_refs{0};
    std::atomic<bool> conditional_failed{false};
    std::atomic<bool> script_conflict{false};
    std::atomic<uint8_t> direct_ready{0};  // 0=source pending, 1=image ready, 2=terminal
    std::atomic<uint64_t> exact_sum{0};
    std::atomic<uint32_t> swap_ready_count{0};
    bool swap_succeeded = false;  // published by swap_done
    std::atomic<bool> swap_done{false};
    Kind kind = Kind::AllShards;
    FinalReply final_reply = FinalReply::None;
    WorkError final_error = WorkError::None;
    uint8_t phase = 1;
    ScriptPhase script_phase = ScriptPhase::None;
    // Set when a wave could not find task slots and the poster is holding its own `pending`
    // reference across the requeue. While it is set no owner task may execute a phase body: the
    // phase word already names the wave that is still being published.
    bool script_resume_post = false;
    bool script_pins_live = false;
    uint8_t spare_flags[3] = {};  // so that no member behind them moves
    bool script_has_writes = false;
    std::atomic<bool> script_stage_limit{false};
    // Shares the line of kind. Only a direct transfer or a DEBUG delay can park
    // before the ordinary own-write check. Set before publishing the wave and
    // leave set across retries and later phases, even when a deadline expires.
    bool check_dispatch = false;
    void arm_delay(uint64_t& deadline, uint64_t value) {
        check_dispatch = true;
        deadline = value;
    }
    bool runtime_loading = false;
    // Set for a child lowered inside EXEC. It is decided with its parent (publish_epoch).
    bool multi_child = false;
    // One byte of the padding before multi_parent (offset 61), so no established member
    // moves and MGET/MSET keep their field displacements. Both flags share that byte, which the
    // constructor's existing store of multi_child (offset 60) widens to cover: the constructor
    // executes PRE's instruction count. Never written concurrently: the IO writes slot_live
    // before publication or after Done; the driving EX writes both inside the state machine.
    bool script_slot_live : 1 = false;
    bool script_escalate_after_unpin : 1 = false;
    bool script_claim_first : 1 = false;
    bool script_hint_live : 1 = false;
    bool script_workbench_limit : 1 = false;  // written by the one thread that runs the body
    const void* multi_parent = nullptr;       // WATCH readiness uses the enclosing EXEC's token
    bool barrier = false;
    bool pooled = false;
    bool copy_replace = false;
    bool from_left = false;
    bool to_left = false;
    bool pop_edge = false;  // RIGHT for LMPOP, MAX for ZMPOP
    PopReplyShape pop_reply_shape = PopReplyShape::Mpop;
    bool atomic_write = false;
    bool atomic_apply = false;
    bool atomic_pop = false;
    bool atomic_group = false;
    bool atomic_direct = false;
    // SORT's general form is computed on an executor. Dereferencing forms set this only after the
    // last owner-grouped gather task has returned; non-dereferencing forms may set it in the source
    // task. Completion consumes the one result in either case.
    bool sort_general_done = false;
    bool sort_conversion_error = false;
    bool admitted = false;
    // True between admission and the moment this group's records are installed on every owner.
    // See Server::atomic_apply_inflight() for why the snapshot cut waits on this and not on the
    // admission lease.
    std::atomic<bool> apply_open{false};
    // A MULTI child's records deliberately point at the abort word of the CHILD: a runtime error
    // cancels that one queued command without turning the whole EXEC into EXECABORT. The word with
    // their ticket is the parent's, for all of them (publish_epoch).
    bool contents_freed = false;
    bool retired = false;
    bool two_hop = false;
    bool arena_charged = false;  // to the connection, IO only
    uint32_t owner_io = 0;
    uint32_t owner_slots = 0;
    uint64_t admission_generation = 0;
    uint64_t origin_conn_id = 0;
    Server* server = nullptr;
    uint32_t arena_bytes = 0;
    uint32_t key_count = 0;
    uint32_t nsub = 0;
    uint32_t group_cap = 0;
    uint32_t shard_slots = 0;
    uint32_t phase1_first = 0;
    uint32_t set_first = 0;
    uint32_t set_count = 0;
    uint32_t hop2_count = 0;
    uint32_t selected = std::numeric_limits<uint32_t>::max();
    uint32_t probe_retries = 0;  // RANDOMKEY: owners that had no key
    int32_t script_coordinator_shard = -1;
    // TEST HOOK budget copied from Server::debug_atomic_direct_defer() when this group takes the
    // direct-RENAME path. Touched only by the destination task's owner. Zero in production.
    uint32_t debug_direct_defer = 0;
    uint32_t units = 0;  // one task for each worker, or 0: one for each shard
    // TEST HOOK deadline copied from Server::debug_atomic_fanout_defer() when this state is a
    // cross-shard READ. Written once at prepare, before the tasks are posted; read by the owners
    // through the task handoff's release/acquire pair. Zero in production, and the field lives in
    // the arena, not in Op or Client.
    uint64_t debug_fanout_deadline = 0;
    int32_t debug_fanout_lead = -1;  // the one shard that is never parked
    // TEST HOOK for the cross-owner script GATHER window (DEBUG SCRIPT-STAGE-DEFER). The budget is
    // copied at prepare; the deadline is stamped when the cut is chosen, so the park covers exactly
    // the interval between reservation and gather. Both zero in production.
    uint32_t debug_script_defer_us = 0;
    uint64_t debug_script_defer_deadline = 0;
    uint64_t sinter_limit = 0;
    uint64_t zset_limit = 0;
    LcsOptions lcs_options;
    uint64_t pop_count = 1;
    uint64_t xread_count = 0;
    std::atomic<uint64_t> script_cut{
        FlatStore::kNoPoint};  // the owners of its keys look at it too (FlatStore::atomic_unseen)
#if TOMO_STRICT_BUILD
    std::unique_ptr<order::ReadCollect[]> strict_script_reads;
    std::atomic<uint32_t> strict_script_ready{0};
    std::atomic<bool> strict_script_cut_ready{false};
    uint64_t strict_script_claim_cut = 0;
    int64_t strict_script_claim_now = 0;
#endif
    uint64_t spare_word = 0;
    // IO-prepared advisory identity survives owner execution and escalation to retirement.
    uint64_t script_hint_identity = 0;
    std::atomic<uint64_t> script_staged_bytes{0};  // of Server::script_copy_bytes()
    // THE OPERATION'S EXPIRY CUT. A cross-shard command pins a commit cut so it cannot straddle a
    // foreign write; without this it could still straddle a DEADLINE, because expiry is time-driven
    // and each owner otherwise answers against its own executor's per-pass clock. Absolute
    // CLOCK_REALTIME milliseconds, stamped once at prepare in the connection's program order and
    // installed on every participating owner by xshard_execute. Zero means "no cut stamped", which
    // is a safety net only: a zero cut would read as 1970 and hide the whole keyspace.
    int64_t now_cut_ms = 0;
    long long final_integer = 0;
    ImageRangeOptions range_options;
    ImageRangeSpec range_spec;
    SortOptions sort_options;
    ZAggregate zset_aggregate = ZAggregate::Sum;
    bool zset_withscores = false;
    std::vector<double> zset_weights;
    bool geo_store = false;
    bool geo_store_distance = false;
    uint32_t geo_source_arg = 1;
    uint32_t geo_destination_arg = 0;
    uint32_t xread_first_key = 0;
    uint32_t xread_first_id = 0;
    ShardGroup* groups = nullptr;
    KeyRef* keys = nullptr;
    uint32_t* key_order = nullptr;
    ValueSlot* values = nullptr;
    uint8_t* status = nullptr;
    uint8_t* script_pinned = nullptr;
    ObjectImage* images = nullptr;
    ObjectImage* apply = nullptr;
    uint32_t* hop2 = nullptr;
    uint16_t* shard_groups = nullptr;
    OwnerRecordRefs* owner_record_refs = nullptr;
    ResultHeap* result = nullptr;
    std::unique_ptr<SnapshotLoadPlan> reload_plan;
    std::unique_ptr<SnapshotLoadPlan> aof_reload_base;
    std::vector<std::unique_ptr<AofReplayPlan>> aof_reload_increments;
    std::shared_ptr<AofGroupDecision> aof_group;
    AofReads aof_reads;
    // Non-null only after a parked BLMOVE/BRPOPLPUSH is resumed by its owning IO. The blocking
    // context remains independently refcounted while this ordinary scatter owns the Op marker.
    BlockingState* blocking_origin = nullptr;
    std::atomic<NotifyBatch*> notify{nullptr};
    // Successful last-owner completions link themselves here until this executor's pass boundary.
    // The input Task is retired as soon as execute() returns, so retain its stable ROB identity by
    // value. No allocation is permitted after the group has installed records and reached pending
    // zero: failure to enqueue at that point would leave an epoch-zero group alive forever.
    ScatterState* commit_next = nullptr;
    Client* commit_client = nullptr;
    uint64_t commit_op_id = 0;
    int32_t commit_shard = -1;
    // COLD TAIL: only a SORT with an actual `*` dereference carves and constructs this arena object.
    SortDerefState* sort_deref = nullptr;
    // Appended test-only state: do not move any production ScatterState member. The destination
    // shard is keys[1].shard; parking that phase-one validation leaves its executor available.
    // The hop delay is armed only for the first non-atomic mutation wave spanning multiple owners.
    // Every group on the lead owner may publish; other owners park in the existing deferred queue.
    uint64_t debug_hop_deadline = 0;
    uint32_t debug_hop_lead_owner = std::numeric_limits<uint32_t>::max();
    uint64_t debug_conditional_deadline = 0;
    // Consumes existing padding before the decision line. Bare dependency-bearing
    // atomic groups alone allocate this cold state; EXEC children use their parent.
    // The pointer is initialized only on the group path. Its ownership bit
    // shares the existing watch_refs destruction predicate, so an ordinary
    // scatter neither initializes nor tests this padding.
    static constexpr uint32_t kGroupAttemptRef = uint32_t{1} << 31;
    TxnGroupAttempt* group_attempt_storage;
#if TOMO_STRICT_BUILD
    // MKOPT: a lean strict reader's state, carved after the ordinary arena arrays (null for every
    // other scatter). It occupies 8 of the 16 hole bytes before the decision line: no member
    // moves and sizeof(ScatterState) stays 1024.
    StrictLeanState* strict_lean = nullptr;
#endif
#if TOMO_STRICT_BUILD
    // BUGS15: a standalone strict RANDOMKEY's one-owner probe attempt (xshard_prepare sets it from
    // order::strict_random_probe_shard). One of the remaining hole bytes: no member moves.
    bool strict_random_probe = false;
#endif
    TxnGroupAttempt* group_attempt() const {
        return (watch_refs.load(std::memory_order_relaxed) & kGroupAttemptRef)
                   ? group_attempt_storage
                   : nullptr;
    }
    // READ-MOSTLY DECISION LINE. Zero means installs are still private; the last owner
    // release-publishes a ticket here. Resolvers load epoch and aborted for every candidate, so
    // isolate them from pending/record_refs/watch_refs RMWs and pad the line completely.
    alignas(64) std::atomic<uint64_t> epoch{0};
    std::atomic<bool> aborted{false};
    char decision_line_pad[64 - sizeof(std::atomic<uint64_t>) - sizeof(std::atomic<bool>)];
};

static_assert(sizeof(std::atomic<uint64_t>) + sizeof(std::atomic<bool>) <= 64 &&
                  sizeof(std::atomic<uint64_t>) % alignof(std::atomic<bool>) == 0,
              "ScatterState decision words no longer pack contiguously");
static_assert(alignof(ScatterState) == 64 && sizeof(ScatterState) % 64 == 0,
              "ScatterState decision line lost cache-line isolation");
namespace {

#include "randomkey.inc"

#if TOMO_SINGLE_DATABASE
[[gnu::noinline]]
#else
[[gnu::cold, gnu::noinline]]
#endif
bool txn_scatter_write_ready(const Task&, Shard&, Op&);
[[gnu::noinline]] bool txn_group_prepare(ScatterState&, Server&, uint32_t,
                                         ScatterArenaPool* = nullptr, Op* = nullptr);
[[gnu::cold, gnu::noinline]] bool txn_keys_refused(const Server&, const RouteKey*, uint32_t);
enum class TxnGroupRead : uint8_t { Ready, Done, Wait };
[[gnu::noinline]] TxnGroupRead txn_group_read_prepare(ScatterState&, Shard&, Op&);
template <bool IofusedPrivateQueue>
[[gnu::noinline]] ScatterFinish txn_group_complete(Server&, ThreadCtx&, Ring&, const Task&, Op&);
[[gnu::noinline]] bool txn_group_release(ScatterState&);
[[gnu::noinline]] void txn_group_barrier_witness(ScatterState&, Client&);
[[gnu::noinline]] bool txn_group_touch(ScatterState&, Shard&, uint64_t, Slice, bool intent = true);
[[gnu::noinline]] void txn_group_cancel(ScatterState&, uint32_t);
// The last step of an atomic unit wakes the blocked clients that its writes made ready. The fence
// comes before the first look at a waiter count: a client that registers meanwhile is seen here or
// sees the data itself. Every caller has joined or decided the unit with a locked instruction
// or a full fence after the last store that matters, and that is all the order x86 needs.
[[gnu::always_inline]] inline void blocking_wake_published(Server& server, ThreadCtx& self,
                                                           Ring& ring, ScatterState& state) {
    fence_beside_rmw();
    if (__builtin_expect(server.blocking_waiters() != 0, false))
        blocking_atomic_published(server, self, ring, state);
}
[[gnu::noinline]] ScatterFinish txn_group_retry(Server&, ThreadCtx&, Ring&, const Task&);
[[gnu::noinline]] bool txn_group_decide(ScatterState&, uint64_t);
bool txn_group_judges_by_step(const ScatterState&);
bool txn_group_judges(const ScatterState&);
void txn_group_check_lifetimes(ScatterState&, CommandClock::Deciding&, uint32_t worker);
[[gnu::noinline]] bool txn_group_ready(ScatterState&, Shard&, Op&);
[[gnu::noinline]] bool txn_group_arrive(ScatterState&, Shard&, Op&);
template <bool IofusedPrivateQueue>
void txn_group_redispatch(Server&, ThreadCtx&, Ring&, ScatterArenaPool&, ScatterState&);
void txn_group_shutdown(ScatterState&, ScatterArenaPool&);
[[gnu::noinline]] bool cut_window_wait(Server&, ScatterArenaPool&, uint32_t, Client*);
[[gnu::noinline]] bool cut_window_admits(Server&, ScatterArenaPool&, uint32_t, Client*, const Op&);
[[gnu::noinline]] bool script_group_prepare(ScatterState&, Server&, uint32_t, Op&);

// IO-only, fixed storage. Identity collisions affect prediction only.
bool script_readonly_hint(Server& server, uint32_t io, uint64_t identity) {
    const auto& hint = server.script_claim_first_lane(io).hints[identity % 64];
    return hint.valid && hint.identity == identity && !hint.wrote;
}
void script_record_hint(Server& server, uint32_t io, const ScatterState& state) {
    if (!state.script_hint_live || state.aborted.load(std::memory_order_acquire)) return;
    auto& hint = server.script_claim_first_lane(io).hints[state.script_hint_identity % 64];
    hint = {state.script_hint_identity, state.script_has_writes, true};
}
[[gnu::noinline]] bool script_window_wait(Server&, uint32_t, Client&);
[[gnu::noinline]] bool script_window_admissible(Server&, uint32_t, Client*, bool);
[[gnu::noinline]] bool script_window_admit(ScatterState&);
[[gnu::noinline]] void script_window_release(ScatterState&);
[[gnu::noinline]] void script_window_refresh(Server&, uint32_t);
[[gnu::noinline]] void script_window_retire(ScatterState&);
// Cold: the call sits in execute_script_phase, which GCC inlines into xshard_execute (MGET/MSET).
[[gnu::noinline, gnu::cold]] ScatterTaskResult script_group_read(ScatterState&, Shard&, Op&);
[[gnu::noinline]] ScatterFinish script_escalate_handoff(Server&, ThreadCtx&, Ring&, const Task&,
                                                        Op&);
[[gnu::noinline]] ScatterFinish script_group_final(Server&, ThreadCtx&, Ring&, const Task&, Op&,
                                                   WorkError);
template <bool IofusedPrivateQueue>
void script_escalate_redispatch(Server&, ThreadCtx&, Ring&, ScatterArenaPool&, ScatterState&);
void multi_post_node(Server&, ThreadCtx& from, Ring*, uint32_t io, MultiRetryNode&);

struct XshardCommitBatch {
    ScatterState* head = nullptr;
    ScatterState* tail = nullptr;
    uint64_t count = 0;
    Server* server = nullptr;
    uint32_t owner = UINT32_MAX;
};

thread_local XshardCommitBatch xshard_commit_batch;

ShardGroup* group_for(ScatterState& state, int32_t shard) {
    if (state.shard_groups) {
        if (shard < 0 || static_cast<uint32_t>(shard) >= state.shard_slots) return nullptr;
        const uint16_t index = state.shard_groups[static_cast<uint32_t>(shard)];
        return index == UINT16_MAX || index >= state.nsub ? nullptr : &state.groups[index];
    }
    for (uint32_t i = 0; i < state.nsub; i++)
        if (state.groups[i].shard == shard) return &state.groups[i];
    return nullptr;
}

// The word that decides this command: its own, or that of the EXEC around it. One word decides an EXEC and all
// its children. Whoever sees that it is over (its claims have ended) finds all that it wrote decided, and the
// watchers of it told.
std::atomic<uint64_t>* multi_decision_word(const void* exec);  // multi.inc
#if TOMO_STRICT_BUILD
BlockingState* multi_blocking_origin(const void* exec);
#endif
std::atomic<uint64_t>* publish_epoch(ScatterState& state) {
    return state.multi_child ? multi_decision_word(state.multi_parent) : &state.epoch;
}

std::atomic<bool>* publish_aborted(ScatterState& state) { return &state.aborted; }

ResultHeap* ensure_result(ScatterState& state) {
    if (!state.result) state.result = new (std::nothrow) ResultHeap;
    return state.result;
}

[[gnu::cold, gnu::noinline]] ScatterTaskResult execute_flush(const Task&, Shard&, Op&);

// Multi-key reads whose two long steps go on in slices (long_reads.inc).
struct GatherPart {
    PinnedReadPtr rows;
    ObjectImage* image = nullptr;
};
bool long_read_kind(const ScatterState& state);
bool may_go_on_in_slices(const ScatterState& state);
bool pin_for_gather(Kind kind, KvObj* object, ObjectImage& image, std::vector<GatherPart>& parts);
void long_gather_request(ShardGroup& group, std::vector<GatherPart>&& parts);
ScatterFinish long_answer(ScatterState& state, Op& op);
bool compute_setop(ScatterState& state);
bool compute_zsetop(ScatterState& state);
[[gnu::cold, gnu::noinline]] void flush_after_decision(Server&, ThreadCtx&, Ring&, ScatterState&);
[[gnu::cold, gnu::noinline]] void flush_aof_emit(ScatterState&, Shard&, Op&);

bool aof_prepare_scatter_group(ScatterState& state) {
    if (!state.atomic_group || !state.server || !state.server->aof().recording()) return true;
    std::vector<uint32_t> participants;
    try {
        participants.reserve(state.nsub);
        for (uint32_t index = 0; index < state.nsub; index++)
            participants.push_back(static_cast<uint32_t>(state.groups[index].shard));
    } catch (const std::bad_alloc&) {
        state.server->aof().fail("out of memory collecting AOF group participants");
        return false;
    }
    state.aof_group = aof_create_group(state.server->aof(), participants, state.origin_conn_id);
    return state.aof_group != nullptr;
}

void aof_abort_scatter_group(ScatterState& state) { aof_abort_group(state.aof_group); }

// An owner that cannot stage its fragment votes against the group. It joins the same barrier as
// any other work error, before the one decision, so no candidate of the group becomes visible, is
// acknowledged or is replayed. The log is closed by then: a refusal is never transient.
void aof_refuse_scatter_group(ScatterState& state, const Shard& shard) {
    ShardGroup* group = group_for(state, shard.id());
    if (group && group->error == WorkError::None) group->error = WorkError::LogClosed;
    state.aborted.store(true, std::memory_order_release);
    aof_abort_scatter_group(state);
}

void aof_commit_scatter_group(ScatterState& state, ThreadCtx& owner, Ring& ring, uint64_t ticket) {
    if (!state.aof_group) return;
    AofOwnerContext context{owner.id(), &ring, &owner.sig()};
    state.aof_reads.give_to(*state.aof_group);
    (void)aof_commit_group(state.server->aof(), state.aof_group, ticket, context);
}

// Whole-function moves put the engine before command and atomic helpers in the concatenation.
// These internal declarations preserve the original signatures and anonymous-namespace linkage.
bool name_is(const Op& op, const char* name);
bool parse_u64(Slice s, uint64_t& value);
bool parse_i64(Slice s, int64_t& out);
struct PopArgs {
    uint32_t first = 0;  // argument of the first key
    uint32_t keys = 0;
    bool edge = false;  // RIGHT or MAX
    uint64_t count = 1;
    PopReplyShape shape = PopReplyShape::Mpop;
};
bool parse_pop(Op& op, Kind kind, PopArgs& pop);
bool parse_zrangestore_options(Op& op, ImageRangeOptions& options);
bool parse_zrangestore_range(Op& op, const ImageRangeOptions& options, ImageRangeSpec& range);
bool parse_sort_options(Op& op, SortOptions& options);
WorkError sort_image(const ObjectImage& image, const Op& op, const SortOptions& options,
                     SortResolved* resolved, std::vector<std::string>& values,
                     std::vector<uint8_t>& present, bool& conversion_error);
WorkError sort_image_prepare(const ObjectImage& image, const Op& op, const SortOptions& options,
                             SortSpec& spec, std::vector<std::string>& elements);
WorkError sort_image_finish(const SortSpec& spec, SortResolved* resolved,
                            std::vector<std::string>& elements, std::vector<std::string>& values,
                            std::vector<uint8_t>& present, bool& conversion_error);
bool sort_encode_store(const std::vector<std::string>& values, const std::vector<uint8_t>& present,
                       ObjectImage& image);
void sort_reply_rows(Op& op, const std::vector<std::string>& values,
                     const std::vector<uint8_t>& present);
bool parse_zset_operation(Op& op, Kind kind, uint32_t& count, std::vector<double>& weights,
                          ZAggregate& aggregate, bool& withscores, uint64_t& limit);
void finish_lcs(ScatterState& state);
void set_oom(Op& op);
void reply_work_error(Op& op, WorkError error);
bool classify(const Op& op, Kind& kind);
bool classify_keys(const Op& op, Kind kind, const XshardKeyHints& hints, XshardKeyPlan& keys);
bool classify_keys(Op& op, Kind kind, XshardKeyPlan& keys);
bool bitop_operation(Slice name, BitOperation& operation);
WorkError begin_plain_version(Server& server, Shard& shard, Slice key, uint64_t hash,
                              uint64_t snapshot, uint64_t origin_conn_id, Op* op = nullptr);
void cancel_applied_scripts(FlatStore& store, uint64_t hash, Slice key,
                            const ScatterState* self = nullptr);
ScatterTaskResult execute_atomic_apply(const Task& task, Shard& shard, Op& op,
                                       uint32_t owner_thread_id);
ScatterTaskResult execute_atomic_direct_rename(const Task& task, Shard& shard, Op& op,
                                               uint32_t owner_thread_id);
bool xshard_owner_mutation_phase(const ScatterState& state, const Op& op);
void finish_pfcount(ScatterState& state);
[[gnu::noinline]] ScatterTaskResult execute_plain_element_mover(const Task&, Shard&, Op&);
[[gnu::noinline, gnu::cold]] void admit_denyoom_mover(Shard&, Op&, ScatterState&,
                                                      const ShardGroup&);
XshardPopResult live_pop(ScatterState&, Shard&, Op&, uint32_t pos);
[[gnu::noinline]] ScatterTaskResult execute_pop(const Task&, Shard&, Op&);
[[gnu::noinline]] ScatterFinish pop_complete(Server&, ThreadCtx&, Ring&, const Task&);
bool finish_phase1(ScatterState& state, Op& op);
bool finish_phase2(ScatterState& state);
void assemble_final(Client& client, Op& op, ScatterState& state, void* release_ctx,
                    void (*release_fn)(void*, int32_t, const char*), void (*suppressed_fn)(void*));

bool first_error(const ScatterState& state, WorkError& error) {
    for (uint32_t gi = 0; gi < state.nsub; gi++) {
        const ShardGroup& group = state.groups[gi];
        if (group.error != WorkError::None) {
            error = group.error;
            return true;
        }
        // The gather wave's ranges index SortDerefState::key_order, not the fixed argv-key order.
        // Gather tasks report allocation failures in group.error above and have no per-key status,
        // so a terminal OOM/queue-full path must not scan state.key_order before source groups are
        // restored.
        if (state.sort_deref && state.sort_deref->gathering()) continue;
        if (!state.status ||
            !(state.kind == Kind::Mset || state.kind == Kind::Pfcount ||
              state.kind == Kind::Xread || state.kind == Kind::Lcs || is_two_hop(state.kind)))
            continue;
        for (uint32_t i = 0; i < group.count; i++) {
            const WorkError value =
                static_cast<WorkError>(state.status[state.key_order[group.begin + i]]);
            if (value != WorkError::None) {
                error = value;
                return true;
            }
        }
    }
    return false;
}

uint32_t key_count_for(const XshardKeyPlan& keys, bool snapshot_writes_only = false) {
    if (!snapshot_writes_only) return keys.key_count;
    uint32_t count = 0;
    for (uint32_t i = 0; i < keys.span_count; i++)
        if (keys.spans[i].use == XshardKeyUse::SnapshotWrite) count += keys.spans[i].count;
    return count;
}

bool has_values(Kind kind, bool atomic_write) {
    // Keep the kind check ahead of the atomic-write spill in the db0 image.
    // Cold AOF receipt plumbing otherwise makes GCC test atomic_write for an
    // ordinary MSET too (+2 executed instructions in the rootcore census).
    if constexpr (kSingleDatabase)
        return kind == Kind::Mget ||
               (__builtin_expect(kind == Kind::Msetnx, false) && !atomic_write);
    return kind == Kind::Mget || (kind == Kind::Msetnx && !atomic_write);
}
bool has_status(Kind kind, bool atomic_write) {
    if (atomic_write && (kind == Kind::Mset || kind == Kind::Msetnx)) return false;
    return kind == Kind::Mset || kind == Kind::Del || kind == Kind::Unlink ||
           kind == Kind::Exists || kind == Kind::Touch || kind == Kind::Pfcount ||
           kind == Kind::Xread || kind == Kind::Lcs || is_two_hop(kind);
}
[[gnu::always_inline]] inline bool has_images(Kind kind) {
    return kind == Kind::Pfcount || kind == Kind::Xread || kind == Kind::Lcs ||
           (is_two_hop(kind) && kind != Kind::Msetnx);
}

inline bool inline_write_order(Kind kind, uint32_t count) {
    return kind == Kind::Mset && count &&
           count <= std::extent_v<decltype(ScatterState::WriteOrder::slots)>;
}

[[gnu::always_inline]] inline size_t arena_layout_bytes(Kind kind, uint32_t key_count,
                                                        uint32_t group_cap, uint32_t shard_slots,
                                                        bool atomic_write, bool atomic_apply,
                                                        uint32_t owner_slots, bool sort_deref) {
    const bool atomic_install = atomic_write || atomic_apply;
    size_t off = sizeof(ScatterState);
    carve_size<ShardGroup>(off, group_cap);
    carve_size<KeyRef>(off, key_count);
    if (!inline_write_order(kind, key_count)) carve_size<uint32_t>(off, key_count);  // key_order
    if (has_values(kind, atomic_write)) carve_size<ValueSlot>(off, key_count);
    if (has_status(kind, atomic_write)) carve_size<uint8_t>(off, key_count);
    if (kind == Kind::Script) carve_size<uint8_t>(off, key_count);
    if (has_images(kind)) {
        carve_size<ObjectImage>(off, key_count);
        carve_size<ObjectImage>(off, key_count);
    }
    if (is_two_hop(kind) && !atomic_write)
        carve_size<uint32_t>(off, key_count);  // complete hop-2 plan
    if (atomic_install)
        carve_size<uint16_t>(off, shard_slots);  // direct shard -> dense group lookup
    if (atomic_install) carve_size<OwnerRecordRefs>(off, owner_slots);
    if (sort_deref) carve_size<SortDerefState>(off, 1);
    return off;
}

template <typename T>
T* carve_at(char* base, size_t& off, uint32_t count) {
    if (!count) return nullptr;
    const size_t align = alignof(T);
    off = (off + align - 1) & ~(align - 1);
    T* result = reinterpret_cast<T*>(base + off);
    off += sizeof(T) * static_cast<size_t>(count);
    return result;
}

[[gnu::always_inline]] inline void init_arena_arrays(ScatterState& state) {
    char* base = reinterpret_cast<char*>(&state);
    size_t off = sizeof(ScatterState);
    state.groups = carve_at<ShardGroup>(base, off, state.group_cap);
    state.keys = carve_at<KeyRef>(base, off, state.key_count);
    if (inline_write_order(state.kind, state.key_count))
        state.key_order = (new (&state.write_order) ScatterState::WriteOrder)->slots;
    else
        state.key_order = carve_at<uint32_t>(base, off, state.key_count);
    if (has_values(state.kind, state.atomic_write))
        state.values = carve_at<ValueSlot>(base, off, state.key_count);
    if (has_status(state.kind, state.atomic_write))
        state.status = carve_at<uint8_t>(base, off, state.key_count);
    if (state.kind == Kind::Script)
        state.script_pinned = carve_at<uint8_t>(base, off, state.key_count);
    if (has_images(state.kind)) {
        state.images = carve_at<ObjectImage>(base, off, state.key_count);
        state.apply = carve_at<ObjectImage>(base, off, state.key_count);
    }
    if (state.two_hop) state.hop2 = carve_at<uint32_t>(base, off, state.key_count);
    if (state.atomic_write || state.atomic_apply)
        state.shard_groups = carve_at<uint16_t>(base, off, state.shard_slots);
    if (state.atomic_write || state.atomic_apply)
        state.owner_record_refs = carve_at<OwnerRecordRefs>(base, off, state.owner_slots);
    if (state.kind == Kind::Sort && state.sort_options.deref)
        state.sort_deref = carve_at<SortDerefState>(base, off, 1);

    for (uint32_t i = 0; state.groups && i < state.group_cap; i++)
        new (&state.groups[i]) ShardGroup;
    for (uint32_t i = 0; state.keys && i < state.key_count; i++) new (&state.keys[i]) KeyRef;
    if (state.key_order) std::memset(state.key_order, 0, sizeof(uint32_t) * state.key_count);
    for (uint32_t i = 0; state.values && i < state.key_count; i++) new (&state.values[i]) ValueSlot;
    if (state.status) std::memset(state.status, 0, state.key_count);
    if (state.script_pinned) std::memset(state.script_pinned, 0, state.key_count);
    if (state.hop2) std::memset(state.hop2, 0, sizeof(uint32_t) * state.key_count);
    if (state.shard_groups) std::fill_n(state.shard_groups, state.shard_slots, UINT16_MAX);
    // owner_record_refs is deliberately NOT constructed here. Each slot is its own cache line
    // (alignas(64)) and there is one per server thread, so value-initializing all of them wrote
    // nthreads lines per atomic group -- 64 on the 64-thread box -- for a group that typically has
    // eight owners. initialize_owner_completion() constructs exactly the participating slots, and
    // every later reader (xshard_execute, execute_atomic_apply, xshard_complete_impl,
    // xshard_multi_child_complete) indexes by the executor that is running, which is by
    // construction a participant.
    if (state.sort_deref) new (state.sort_deref) SortDerefState;
    for (uint32_t i = 0; state.images && i < state.key_count; i++)
        new (&state.images[i]) ObjectImage;
    for (uint32_t i = 0; state.apply && i < state.key_count; i++) new (&state.apply[i]) ObjectImage;
}

void reset_groups(ScatterState& state) {
    for (uint32_t i = 0; i < state.group_cap; i++) {
        ShardGroup& group = state.groups[i];
        delete group.aux;
        group = ShardGroup{};
    }
    if (state.shard_groups) std::fill_n(state.shard_groups, state.shard_slots, UINT16_MAX);
    state.nsub = 0;
    state.units = 0;
}

// The bit is also the initialization tag for this invocation's count. Only touched
// entries are read. The same scratch becomes the write cursor after the prefix sum.
// A nested preparation or a last-completer wave has its own table.
struct ShardGrouping {
    static constexpr unsigned shards = UINT8_MAX + 1u;
    static constexpr unsigned width = std::numeric_limits<uint64_t>::digits;
    uint64_t seen[shards / width] = {};
    uint32_t cursor[shards];
    uint32_t extra_lines = 0;  // beyond the first four ValueSlots in each group

    bool add(uint32_t sid) {
        auto& word = seen[sid / width];
        const uint64_t bit = uint64_t{1} << (sid % width);
        const bool first = !(word & bit);
        word |= bit;
        if (first)
            cursor[sid] = 1;
        else {
            extra_lines += (cursor[sid] % (64 / sizeof(ValueSlot))) == 0;
            ++cursor[sid];
        }
        return first;
    }

    // The wave comes to this shard also without a key there.
    void visit(uint32_t sid) {
        auto& word = seen[sid / width];
        const uint64_t bit = uint64_t{1} << (sid % width);
        if (!(word & bit)) cursor[sid] = 0;
        word |= bit;
    }

    void emit(ScatterState& state) {
        uint32_t begin = 0;
        // Preserve the ascending fan-out lead and stable order within each shard.
        for (unsigned w = 0; w < std::size(seen); ++w) {
            for (auto bits = seen[w]; bits; bits &= bits - 1) {
                const uint32_t sid = w * width + std::countr_zero(bits);
                const auto index = state.nsub++;
                auto& group = state.groups[index];
                group.shard = sid;
                group.begin = begin;
                group.count = std::exchange(cursor[sid], begin);
                if (state.shard_groups) state.shard_groups[sid] = static_cast<uint16_t>(index);
                begin += group.count;
            }
        }
    }

    // The same with one task per worker (ShardGroup::unit). First parts fill the table from its
    // beginning, all others from its end.
    void emit_units(ScatterState& state) {
        uint16_t first[kMaxThreads], last[kMaxThreads];
        uint64_t known[(kMaxThreads + width - 1) / width] = {};
        uint32_t end = 0, begin = 0, units = 0;
        for (const auto bits : seen) end += std::popcount(bits);
        state.nsub = end;
        for (unsigned w = 0; w < std::size(seen); ++w)
            for (auto bits = seen[w]; bits; bits &= bits - 1) {
                const uint32_t sid = w * width + std::countr_zero(bits);
                const uint32_t worker = state.server->worker_of_shard(static_cast<int32_t>(sid));
                const uint64_t bit = uint64_t{1} << (worker % width);
                const bool more = known[worker / width] & bit;
                const uint16_t index = more ? --end : units++;
                auto& group = state.groups[index];
                if (more) {
                    group.unit = {first[worker], 0, 0, 0};
                    state.groups[last[worker]].unit.next = index;
                    ++state.groups[first[worker]].unit.parts;
                } else {
                    known[worker / width] |= bit;
                    first[worker] = index;
                    group.unit = {index, 0, 1, 0};
                }
                last[worker] = index;
                group.shard = static_cast<int32_t>(sid);
                group.begin = begin;
                group.count = std::exchange(cursor[sid], begin);
                if (state.shard_groups) state.shard_groups[sid] = index;
                begin += group.count;
            }
        state.units = units;
    }

    template <bool Membership>
    void put(ScatterState& state, uint32_t pos) {
        const auto& key = state.keys[pos];
        if constexpr (Membership)
            state.groups[state.shard_groups[key.shard]].membership |=
                atomic_membership_bit(key.hash);
        state.key_order[cursor[key.shard]++] = pos;
    }
};

void build_groups(ScatterState& state, const uint32_t* positions, uint32_t count) {
    ShardGrouping grouping;
    for (uint32_t i = 0; i < count; ++i) grouping.add(state.keys[positions[i]].shard);
    grouping.emit(state);
    for (uint32_t i = 0; i < count; ++i) {
        if (state.atomic_apply)
            grouping.put<true>(state, positions[i]);
        else
            grouping.put<false>(state, positions[i]);
    }
}

void build_initial_groups(ScatterState& state, ShardGrouping& grouping, bool by_worker = false) {
    if (state.atomic_direct) {
        // Direct movers may defer the destination task until the source image is ready. Preserve
        // source-before-destination order on an executor that owns both shards so its retry queue
        // can never sit ahead of the task that satisfies the dependency.
        for (uint32_t pos = state.phase1_first; pos < state.key_count; pos++) {
            ShardGroup& group = state.groups[state.nsub];
            group.shard = state.keys[pos].shard;
            group.begin = pos - state.phase1_first;
            group.count = 1;
            group.membership = atomic_membership_bit(state.keys[pos].hash);
            state.key_order[group.begin] = pos;
            state.shard_groups[group.shard] = static_cast<uint16_t>(state.nsub++);
        }
        return;
    }
    if (by_worker)
        grouping.emit_units(state);
    else
        grouping.emit(state);
    if (state.atomic_write) {
        for (uint32_t pos = state.phase1_first; pos < state.key_count; ++pos)
            grouping.put<true>(state, pos);
    } else {
        for (uint32_t pos = state.phase1_first; pos < state.key_count; ++pos)
            grouping.put<false>(state, pos);
    }
}

// The required slot lines and the room for values were included in arena_bytes. What is left behind
// the optional shard map goes to the values, up to `value_lines` for each key.
void init_mget_cells(ScatterState& state, size_t arrays_end, uint32_t slot_lines,
                     uint32_t value_lines) {
    const size_t capacity = std::bit_ceil(size_t(state.arena_bytes));
    size_t spare = (capacity - arrays_end) / 64 - slot_lines;
    char* top = reinterpret_cast<char*>(&state) + capacity;
    for (uint32_t i = 0; i < state.nsub; ++i) {
        auto& group = state.groups[i];
        const auto extra = std::min<size_t>(
            spare, std::min<uint64_t>(uint64_t{group.count} * value_lines, UINT16_MAX));
        spare -= extra;
        group.extra_lines = static_cast<uint16_t>(extra);
        top -= ((group.count * sizeof(ValueSlot) + 63) / 64 + extra) * 64;
        group.cell = reinterpret_cast<ValueSlot*>(top);
    }
    if (top < reinterpret_cast<char*>(&state) + arrays_end) std::abort();
    state.mget.cells_pending = true;
}

// Only after the wave joins (including EXEC's child coordinator). Never
// replay a loan already transferred to the connection by an earlier call.
// Unposted groups leave their argument-order slots at the initial Nil.
void collect_mget(ScatterState& state) {
    if (!state.mget.cells_pending) return;
    bool spills = false;
    for (uint32_t i = 0; i < state.nsub; ++i) {
        const auto& group = state.groups[i];
        // A strict reset leaves the chain for reuse even if this group
        // never runs again. Its slots are invalid, its chain is still live.
        spills |= group.spill != nullptr;
        if (!group.filled) continue;
        for (uint32_t j = 0; j < group.count; ++j)
            state.values[state.key_order[group.begin + j]] = group.cell[j];
    }
    state.mget.has_spills = spills;
    state.mget.cells_pending = false;
}

bool sort_deref_gathering(const ScatterState& state) {
    return state.sort_deref && state.sort_deref->gathering();
}

Slice sort_deref_key(const SortDerefRequest& request) {
    return Slice(request.key.data(), static_cast<uint32_t>(request.key.size()), request.ns);
}

// A scatter task runs on the one owner of `group.shard`, and the group's dense range contains only
// hashes routed to that shard. Warm every local home bucket before the first per-key storage touch;
// singleton groups have no independent miss to overlap. The hint carries no lookup result, so the
// command loops below remain authoritative and retain their original order.
void prefetch_owner_group(FlatStore& store, const ScatterState& state, const ShardGroup& group) {
    if (group.count < 2) return;
    if (sort_deref_gathering(state)) {
        const SortDerefState& sort = *state.sort_deref;
        for (uint32_t i = 0; i < group.count; i++) {
            const SortDerefRequest& request = sort.requests[sort.key_order[group.begin + i]];
            store.prefetch(request.hash);
        }
        return;
    }
    for (uint32_t i = 0; i < group.count; i++) {
        const uint32_t pos = state.key_order[group.begin + i];
        store.prefetch(state.keys[pos].hash);
    }
}

// Replace the explicit-key source groups with the dynamically discovered request groups. The
// generic ShardGroup table remains the dispatch index; only its begin/count ranges point into the
// SORT sidecar's key_order during this wave.
void build_sort_deref_groups(ScatterState& state) {
    SortDerefState& sort = *state.sort_deref;
    reset_groups(state);
    ShardGrouping grouping;
    for (const auto& request : sort.requests) grouping.add(request.shard);
#if !TOMO_STRICT_BUILD
    if (sort.wave == SortDerefWave::Projection)  // the last one: whatever is kept goes with it
        for (uint32_t sid = 0; sid < sort.kept.size(); ++sid)
            if (!sort.kept[sid].empty()) grouping.visit(sid);
#endif
    grouping.emit(state);
    for (uint32_t pos = 0; pos < sort.requests.size(); ++pos)
        sort.key_order[grouping.cursor[sort.requests[pos].shard]++] = pos;
    // Non-atomic SORT has no shard_groups map. Walk each dense range once.
    for (uint32_t i = 0; i < state.nsub; ++i) {
        auto& group = state.groups[i];
        for (uint32_t j = group.begin; j < group.begin + group.count; ++j)
            group.membership |= atomic_membership_bit(sort.requests[sort.key_order[j]].hash);
    }
}

#if !TOMO_STRICT_BUILD
// SORT with BY or GET reads in waves: the source says where the weights are, and they say which rows are
// wanted. Outside of a transaction such a read may look at each key at a moment of its own, but it sees all
// of a command that changes several keys, or nothing of it. Over several shards that command has versions,
// and the cut decides. On one shard it changes the keys where they are. Then it must not touch a key that
// this read has seen if the read comes back to the shard, for it could find another key of the command
// changed. So the read keeps what it has read there until its last visit, in the same way as an EXEC that
// only reads (KeptReads): the command leaves the old value of all its keys, and the later waves read at the cut.
//
// A shard that no later wave comes to keeps nothing. A STORE under claims and a child of EXEC need none of this.
void sort_let_go(ScatterState& state, Shard& shard) {
    SortDerefState& sort = *state.sort_deref;
    const auto sid = static_cast<uint32_t>(shard.id());
    if (sid >= sort.kept.size() || sort.kept[sid].empty()) return;
    std::vector<uint64_t> row;
    row.swap(sort.kept[sid]);
    shard.store().atomic_release_reads(
        false,
        [&](auto&& count) {
            for (const uint64_t hash : row) count(hash);
        },
        &sort.point);
}
// On the owner, in the call that reads the keys. No memory: throws, and what was kept before stays.
void sort_keep(ScatterState& state, Shard& shard, std::vector<uint64_t>&& hashes) {
    SortDerefState& sort = *state.sort_deref;
    const auto& before = sort.kept[static_cast<uint32_t>(shard.id())];
    hashes.insert(hashes.end(), before.begin(), before.end());
    if (!shard.store().atomic_keep_reads(
            false,
            [&](auto&& count) {
                for (const uint64_t hash : hashes) count(hash);
            },
            &sort.point))
        throw std::bad_alloc();
    sort_let_go(state, shard);
    sort.kept[static_cast<uint32_t>(shard.id())] = std::move(hashes);
}
void sort_keep_source(ScatterState& state, Shard& shard, uint64_t hash) {
    if (!state.sort_deref || state.multi_child || state.atomic_apply) return;
    state.sort_deref->point.store(state.snapshot);
    state.sort_deref->kept.resize(state.server->nshards());
    sort_keep(state, shard, {hash});
}
// As a later wave comes to one of its shards.
void sort_visit(ScatterState& state, Shard& shard, const ShardGroup& group) {
    SortDerefState& sort = *state.sort_deref;
    if (sort.wave != SortDerefWave::Weights || !sort.later.test(static_cast<uint32_t>(shard.id())))
        return sort_let_go(state, shard);
    std::vector<uint64_t> hashes;
    hashes.reserve(group.count + 1);
    for (uint32_t i = 0; i < group.count; ++i)
        hashes.push_back(sort.requests[sort.key_order[group.begin + i]].hash);
    sort_keep(state, shard, std::move(hashes));
}
// The source has been read, and this is still its owner: the shard is not given away while a read on it goes
// on. The requests are those of the next wave.
void sort_leave_source(ScatterState& state, const Op& op) {
    SortDerefState& sort = *state.sort_deref;
    if (!sort.keeping()) return;
    const auto home = static_cast<uint32_t>(state.keys[state.sort_options.store ? 1 : 0].shard);
    std::bitset<UINT8_MAX + 1u> next, open;
    for (const auto& request : sort.requests) next.set(static_cast<uint32_t>(request.shard));
    // Weights come before the values of GET. Which of the shards that have been seen by then can those be on?
    if (sort.spec.by.has_star) {
        open = next;
        open.set(home);
        std::string name;
        for (const auto& get : sort.spec.gets)
            for (size_t i = 0; get.has_star && open.any() && i < sort.elements.size(); ++i) {
                sort_pattern_key(get, Slice(sort.elements[i]), name);
                const Slice key(name.data(), static_cast<uint32_t>(name.size()), op.physical_db);
                const auto sid = static_cast<uint32_t>(
                    state.server->router().shard_of(FlatStore::hash_key(key)));
                if (open.test(sid)) sort.later.set(sid), open.reset(sid);
            }
    }
    if (!next.test(home) && !sort.later.test(home)) sort_let_go(state, state.server->shard(home));
}
#endif

void restore_sort_source_groups(ScatterState& state) {
    reset_groups(state);
    ShardGrouping grouping;
    for (uint32_t i = state.phase1_first; i < state.key_count; ++i)
        grouping.add(state.keys[i].shard);
    build_initial_groups(state, grouping);
}

// The last owner of each read wave builds the next one. The same state,
// read epoch, pinned time, transaction and destination survive all waves.
// Only after the last projection is it safe to release a cut or start STORE.
WorkError next_sort_wave(ScatterState& state, Op& op) try {
    WorkError error;
    if (first_error(state, error)) return error;
    auto& sort = *state.sort_deref;
    auto& resolved = sort.resolved;
    auto add = [&](const SortPattern& pattern, Slice element, size_t output) {
        SortDerefRequest request;
        if (!sort_pattern_key(pattern, element, request.key)) return;
        if (pattern.field.n) request.field.assign(pattern.field.p, pattern.field.n);
        request.ns = op.physical_db;
        const Slice key(request.key.data(), static_cast<uint32_t>(request.key.size()), request.ns);
        request.hash = FlatStore::hash_key(key);
        request.shard = state.server->router().shard_of(request.hash);
        request.output = output;
        sort.requests.push_back(std::move(request));
    };
    auto gather = [&](SortDerefWave next) {
        sort.key_order.resize(sort.requests.size());
#if !TOMO_STRICT_BUILD
        if (sort.wave == SortDerefWave::Source) sort_leave_source(state, op);
#endif
        sort.wave = next;
        build_sort_deref_groups(state);
        return WorkError::None;
    };

    if (sort.wave == SortDerefWave::Source) {
        const auto& source = state.images[state.sort_options.store ? 1 : 0];
        error = sort_image_prepare(source, op, state.sort_options, sort.spec, sort.elements);
        if (error != WorkError::None) return error;
        if (sort.spec.by.has_star && !sort.elements.empty()) {
            const auto n = sort.elements.size();
            if (n > UINT32_MAX) return WorkError::Oom;
            sort.requests.reserve(n);
            for (size_t i = 0; i < n; ++i) add(sort.spec.by, Slice(sort.elements[i]), i);
            return gather(SortDerefWave::Weights);
        }
    }

    auto* result = ensure_result(state);
    if (!result) return WorkError::Oom;
    if (sort.wave == SortDerefWave::Projection) {
        for (auto& request : sort.requests) {
            if (!request.present) continue;
            result->members[request.output] = std::move(request.value);
            result->present[request.output] = 1;
        }
    } else {
        if (sort.wave == SortDerefWave::Weights) {
            resolved.by_values.resize(sort.elements.size());
            resolved.by_present.resize(sort.elements.size());
            for (auto& request : sort.requests) {
                resolved.by_values[request.output] = std::move(request.value);
                resolved.by_present[request.output] = request.present;
            }
            sort.requests.clear();
        }
        error = sort_image_finish(sort.spec, &resolved, sort.elements, result->members,
                                  result->present, state.sort_conversion_error);
        if (error != WorkError::None) return error;
        // A conversion error still examines all weights, even for LIMIT 0 0.
        // It produces no page and must never reach the STORE apply wave.
        if (!resolved.page.empty()) {
            const auto& gets = sort.spec.gets;
            const size_t columns =
                std::count_if(gets.begin(), gets.end(),
                              [](const SortPattern& pattern) { return pattern.has_star; });
            if (columns > UINT32_MAX / resolved.page.size()) return WorkError::Oom;
            sort.requests.reserve(resolved.page.size() * columns);
            for (size_t row = 0; row < resolved.page.size(); ++row) {
                const Slice element(sort.elements[resolved.page[row]]);
                for (size_t get = 0; get < gets.size(); ++get)
                    if (gets[get].has_star) add(gets[get], element, row * gets.size() + get);
            }
        }
        if (!sort.requests.empty() || (sort.wave == SortDerefWave::Weights && sort.keeping()))
            return gather(SortDerefWave::Projection);
    }
    state.sort_general_done = true;
    sort.wave = SortDerefWave::Resolved;
    state.server->note_sort_scatter_general();
    restore_sort_source_groups(state);
    return WorkError::None;
} catch (const std::bad_alloc&) {
    return WorkError::Oom;
} catch (const std::length_error&) {
    return WorkError::Oom;
}

WorkError advance_sort_deref(ScatterState& state, Op& op) {
#if TOMO_STRICT_BUILD
    return next_sort_wave(state, op);
#else
    SortDerefState& sort = *state.sort_deref;
    if (sort.failed != WorkError::None) return sort.failed;
    const bool at_source = sort.wave == SortDerefWave::Source;
    const WorkError error = next_sort_wave(state, op);
    if (!sort.keeping() || (error == WorkError::None && sort.gathering())) return error;
    if (at_source) {  // no other wave
        sort_let_go(state, state.server->shard(state.keys[state.sort_options.store ? 1 : 0].shard));
        return error;
    }
    sort.failed = error;
    sort.requests.clear();
    sort.wave = SortDerefWave::Projection;
    build_sort_deref_groups(state);
    return WorkError::None;
#endif
}

uint32_t initialize_owner_completion(ScatterState& state) {
    if (!state.atomic_write && !(state.atomic_apply && state.phase == 2))
        return state.units ? state.units : state.nsub;
    if (state.record_refs.load(std::memory_order_relaxed) != 0) std::abort();
    // Construct and count only the slots this wave actually uses (see init_arena_arrays). A slot
    // that no group maps to keeps whatever the recycled arena held; nobody indexes it.
    bool seen[kMaxThreads] = {};
    uint32_t participants[kMaxThreads];
    uint32_t owners = 0;
    for (uint32_t i = 0; i < state.nsub; i++) {
        const uint32_t tid = state.server->worker_of_shard(state.groups[i].shard);
        const uint32_t slot = state.server->executor_slot(tid);
        if (slot >= state.owner_slots || slot >= kMaxThreads) std::abort();
        if (!seen[slot]) {
            seen[slot] = true;
            new (&state.owner_record_refs[slot]) OwnerRecordRefs;
            participants[owners++] = slot;
        }
        state.owner_record_refs[slot].group_count++;
    }
    for (uint32_t p = 0; p < owners; p++) {
        OwnerRecordRefs& progress = state.owner_record_refs[participants[p]];
        progress.remaining = progress.group_count;
        if (!state.multi_child) progress.nodes = 1;  // owner-completion sentinel
    }
    if (!state.multi_child) {
        state.record_refs.store(owners, std::memory_order_release);
    }
    return owners;
}

// No arena/Server layout change or lifetime-bearing pointer: the absolute deadline is also the
// one-shot generation. Releasing/rearming cannot hold an old task. Only the DEBUG parser arms it.
constexpr uint64_t kDebugHopHold = uint64_t{1} << 63;
// Before claim, the tag carries the test's millisecond budget in the same atomic word.
// After claim, the untagged absolute deadline is the generation token as before.
std::atomic<uint64_t> debug_hop_hold{0};      // 0=off, tagged=armed, otherwise claimed deadline
std::atomic<uint64_t> debug_hop_observed{0};  // source completed while destination was held

[[gnu::cold, gnu::noinline]] bool debug_hop_pending(const ScatterState& state) {
    const uint64_t deadline = state.debug_hop_deadline & ~kDebugHopHold;
    if (now_ns() >= deadline) return false;
    if (state.debug_hop_deadline & kDebugHopHold) {
        if (debug_hop_hold.load(std::memory_order_acquire) != deadline) return false;
        // The directed RENAME has two keys on two owners. pending is decremented only after
        // the other owner has completed its mutation (including the ON private candidate).
        if (state.pending.load(std::memory_order_acquire) == 1)
            debug_hop_observed.store(deadline, std::memory_order_release);
    }
    return true;
}

// DEBUG's atomic-OFF half widens an already non-atomic physical publication gap; it must never
// turn a read/probe wave into a delay. Classify the actual routed owners first, then load the shared
// knob only for a mutation wave that spans more than one owner. A zero setting does no clock read
// and installs no per-task deadline. The arena is published to tasks only after this returns.
void arm_debug_off_hop_delay(ScatterState& state, const Op& op) {
    // Forced children inside EXEC are atomic_group too: they must reach the parent's one-ticket
    // atomic_commit_group boundary, where the same Server word supplies the ON delay.
    if (!xshard_owner_mutation_phase(state, op) || state.nsub < 2) return;
    uint64_t armed;
    if (state.kind == Kind::Rename &&
        ((armed = debug_hop_hold.load(std::memory_order_acquire)) & kDebugHopHold)) {
        const uint32_t source = state.server->worker_of_shard(state.keys[0].shard);
        if (source != state.server->worker_of_shard(state.keys[1].shard)) {
            // The test supplies its own budget, capped at 30 seconds by DEBUG. Status remains
            // expired until explicit release; timeout is never a successful observation.
            const uint64_t deadline = now_ns() + (armed & ~kDebugHopHold) * 1000000ull;
            if (debug_hop_hold.compare_exchange_strong(armed, deadline,
                                                       std::memory_order_acq_rel)) {
                state.debug_hop_lead_owner = source;
                state.arm_delay(state.debug_hop_deadline, deadline | kDebugHopHold);
                return;
            }
        }
    }
    if (state.atomic_group) return;
    const uint32_t delay_us = state.server->debug_hop_delay();
    if (__builtin_expect(delay_us == 0, true)) return;
    const uint32_t lead_owner = state.server->worker_of_shard(state.groups[0].shard);
    bool cross_owner = false;
    for (uint32_t i = 1; i < state.nsub; i++)
        if (state.server->worker_of_shard(state.groups[i].shard) != lead_owner) {
            cross_owner = true;
            break;
        }
    if (!cross_owner) return;
    state.debug_hop_lead_owner = lead_owner;
    state.arm_delay(state.debug_hop_deadline, now_ns() + static_cast<uint64_t>(delay_us) * 1000ull);
}

void note_owner_record_install(ScatterState& state, uint32_t& owner_nodes) {
    if (!owner_nodes) {
        // Only a MULTI child is intentionally lazy. Standalone waves published their sentinel before
        // any task became visible, so zero here would mean their lifetime pin was lost.
        if (!state.multi_child) std::abort();
        state.record_refs.fetch_add(1, std::memory_order_release);
    }
    owner_nodes++;
}

bool complete_owner_record_wave(ScatterState& state, uint32_t owner_thread_id) {
    const uint32_t slot = state.server->executor_slot(owner_thread_id);
    if (slot >= state.owner_slots) std::abort();
    OwnerRecordRefs& progress = state.owner_record_refs[slot];
    if (!progress.remaining) std::abort();
    if (--progress.remaining != 0) return false;
    if (!state.multi_child) {
        if (!progress.nodes) std::abort();
        if (--progress.nodes == 0 && state.record_refs.fetch_sub(1, std::memory_order_release) == 0)
            std::abort();
    }
    return true;
}

void clear_unpublished_owner_record_refs(ScatterState& state) {
    // Before initialize_owner_completion there are no constructed slots to inspect. Once it has
    // pre-counted a standalone wave, no unpublished task can have installed a real node, so a
    // nonzero group count names exactly the per-owner sentinels below.
    if (state.record_refs.load(std::memory_order_relaxed) == 0) return;
    if (state.multi_child) std::abort();
    bool seen[kMaxThreads] = {};
    uint32_t owners = 0;
    for (uint32_t i = 0; i < state.nsub; i++) {
        const uint32_t tid = state.server->worker_of_shard(state.groups[i].shard);
        const uint32_t slot = state.server->executor_slot(tid);
        if (slot >= state.owner_slots || slot >= kMaxThreads) std::abort();
        if (seen[slot]) continue;
        seen[slot] = true;
        OwnerRecordRefs& progress = state.owner_record_refs[slot];
        // With no published task, each owner can hold only its prepare-time completion sentinel.
        if (progress.nodes != 1) std::abort();
        progress.nodes = 0;
        owners++;
    }
    if (state.record_refs.load(std::memory_order_relaxed) != owners) std::abort();
    state.record_refs.store(0, std::memory_order_relaxed);
}

template <bool IofusedPrivateQueue>
uint32_t scatter_task_free_slots(ThreadCtx& owner, uint32_t producer) {
    if constexpr (IofusedPrivateQueue)
        return owner.iofused_task_free_slots(producer);
    else
        return owner.task_free_slots(producer);
}

template <bool IofusedPrivateQueue>
bool scatter_post_task_quiet(ThreadCtx& owner, uint32_t producer, const Task& task,
                             LoopSignals& signals) {
    if constexpr (IofusedPrivateQueue)
        return owner.post_iofused_task_quiet(producer, task, signals);
    else
        return owner.post_task_quiet(producer, task, signals);
}

template <bool IofusedPrivateQueue>
bool scatter_post_tasks_quiet(ThreadCtx& owner, uint32_t producer, const Task* tasks,
                              uint32_t count, LoopSignals& signals) {
    if constexpr (IofusedPrivateQueue)
        return owner.post_iofused_tasks_quiet(producer, tasks, count, signals);
    else
        return owner.post_tasks_quiet(producer, tasks, count, signals);
}

// A last completer has already consumed the arrival, chosen the next wave,
// prepared AOF and established pending. A retry therefore owns just a post.
// No memory allocation, second execution, new admission or partial exposure.
struct OwnerWave {
    uint32_t needed[kMaxThreads]{};
    uint32_t owners[kMaxThreads];
    uint32_t nowners = 0;
    uint32_t count;
    int32_t run;
    int32_t shard(const ScatterState& state, uint32_t i) const {
        return run >= 0 ? run : state.groups[i].shard;
    }

    OwnerWave(Server& server, const ScatterState& state) {
        run = state.kind == Kind::Script && state.script_phase == ScriptPhase::Run
                  ? state.script_coordinator_shard
                  : -1;
        count = run >= 0 ? 1 : state.nsub;
        if (!count || count > server.nshards()) std::abort();
        for (uint32_t i = 0; i < count; ++i) {
            auto tid = server.worker_of_shard(shard(state, i));
            if (!needed[tid]++) owners[nowners++] = tid;
        }
    }
    bool ready(Server& server, ThreadCtx& self) const {
        for (uint32_t i = 0; i < nowners; ++i) {
            auto tid = owners[i];
            auto& dst = server.thread(tid);
            if (dst.task_free_slots(self.id()) < needed[tid] &&
                !self.await_task_room(dst, needed[tid]))
                return false;
        }
        return true;
    }
    void post(Server& server, ThreadCtx& self, Ring& ring, Client* client, uint64_t op_id,
              ScatterState& state) {
        Task posts[UINT8_MAX + 1u];
        uint32_t begin[kMaxThreads];
        uint32_t cursor = 0;
        for (uint32_t i = 0; i < nowners; ++i) {
            const auto tid = owners[i];
            begin[i] = cursor;
            cursor += needed[tid];
            needed[tid] = begin[i];
        }
        for (uint32_t i = 0; i < count; ++i) {
            const auto sid = shard(state, i);
            const auto tid = server.worker_of_shard(sid);
            posts[needed[tid]++] = Task{client, op_id, sid, &state};
        }
        // Nothing may touch state after the last release, even to read nsub.
        for (uint32_t i = 0; i < nowners; ++i) {
            const auto tid = owners[i];
            auto& dst = server.thread(tid);
            if (!dst.post_tasks_quiet(self.id(), posts + begin[i], needed[tid] - begin[i],
                                      self.sig()))
                std::abort();
            dst.flush_task_notify(self.id(), ring, self.sig());
        }
    }
};

void publish_owner_wave(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                        ScatterState& state) {
    OwnerWave wave(server, state);
    if (wave.ready(server, self)) {
        wave.post(server, self, ring, task.client, task.op_id, state);
        return;
    }
    // The commit list and a wave waiting for room are mutually exclusive.
    // Use the same stable ROB identity and link, including for a fused self post.
    auto& line = self.task_line();
    if (state.commit_next || (state.commit_client && state.commit_client != task.client))
        std::abort();
    state.commit_client = task.client;
    state.commit_op_id = task.op_id;
    if (line.last_wave)
        line.last_wave->commit_next = &state;
    else {
        line.waves = &state;
        line.holder.assign(wave.needed, server.nthreads());
    }
    line.last_wave = &state;
}

template <bool IofusedPrivateQueue>
bool publish_sort_deref(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                        ScatterState& state) {
    state.pending.store(state.nsub, std::memory_order_release);
    publish_owner_wave(server, self, ring, task, state);
    return true;
}

template <bool IofusedPrivateQueue>
bool publish_phase2(Server& server, ThreadCtx& self, Ring& ring, const Task& task, Op& op,
                    ScatterState& state) {
    if (state.kind == Kind::RandomKey)
        return publish_sort_deref<IofusedPrivateQueue>(server, self, ring, task, state);
    reset_groups(state);
    build_groups(state, state.hop2, state.hop2_count);
    state.phase = 2;
    if (!state.multi_child && !aof_prepare_scatter_group(state)) {
        state.aborted.store(true, std::memory_order_release);
        state.final_reply = FinalReply::Work;
        state.final_error = WorkError::Oom;
        return false;
    }
    arm_debug_off_hop_delay(state, op);
    state.pending.store(initialize_owner_completion(state), std::memory_order_release);
    publish_owner_wave(server, self, ring, task, state);
    return true;
}

void free_state_contents(ScatterState& state) {
    if (state.contents_freed) return;
    for (uint32_t i = 0; i < state.group_cap; i++) delete state.groups[i].aux;
    for (uint32_t i = 0; state.images && i < state.key_count; i++) state.images[i].~ObjectImage();
    for (uint32_t i = 0; state.apply && i < state.key_count; i++) state.apply[i].~ObjectImage();
    delete state.result;
    if (state.sort_deref) state.sort_deref->~SortDerefState();
    state.contents_freed = true;
}

[[gnu::noinline]] void free_state_key_anchors(ScatterState& state) {
    for (uint32_t i = 0; i < state.key_count; i++) {
        if (!state.keys[i].key_anchor) continue;
        kvobj_free(state.keys[i].key_anchor);
        state.keys[i].key_anchor = nullptr;
        state.keys[i].stable_object = nullptr;
    }
}

}  // namespace

bool xshard_terminal_fragment(Server& server, const Task& task, const Op& op) {
    if (!task.client || task.op_id == UINT64_MAX || !task.scatter || op.has_blocking_state() ||
        multi_task_tagged(task))
        return false;
    const auto& state = *task.scatter;
    // Only ordinary one-wave operations. The scatter is pinned by this
    // unfinished task. No later phase can start while we inspect it.
    if (state.kind != Kind::Mget && state.kind != Kind::Mset) return false;
    if (state.multi_child || state.phase != 1 || state.barrier || state.atomic_apply ||
        state.atomic_direct)
        return false;
#if TOMO_STRICT_BUILD
    if (state.strict_lean) return false;
#endif
    // A plain read only gathers. An unclaimed atomic MSET completes even
    // on allocation failure. WATCH readiness can still defer the writer,
    // so check the executing shard on its owner, just as xshard_execute does.
    if (state.kind == Kind::Mget) return !state.atomic_write;
    return state.atomic_write && uint32_t(task.shard) < server.nshards() &&
           !server.shard(task.shard).has_watches();
}

bool xshard_weave_unit(const Task& task, const Op& op) {
    // Task::scatter also carries blocking and control payloads. The issued ROB
    // marker, not bytes in that opaque payload, establishes its type.
    if (!task.client || task.op_id == UINT64_MAX || !task.scatter || op.has_blocking_state())
        return false;
    return multi_task_tagged(task) || task.scatter->kind == Kind::Script ||
           task.scatter->multi_child;
}

uint32_t xshard_weave_keys_impl(const Task& task, const Op& op, int32_t shard, WeaveKey* out,
                                uint32_t cap, bool* keyless) {
    if (!task.client || task.op_id == UINT64_MAX || !task.scatter || op.has_blocking_state())
        return 0;
    if (multi_task_tagged(task)) {
#ifdef TOMO_UNITWEAVE_DROP
        return 0;
#else
        return multi_weave_keys(task, shard, out, cap, keyless);
#endif
    }
    const auto& state = *task.scatter;
    const bool unit = state.kind == Kind::Script || state.multi_child;
#ifdef TOMO_UNITWEAVE_DROP
    if (unit) return 0;
#endif
    if (state.kind == Kind::Script) {
        // Each queued task holds a pending reference through consumption. The last
        // completion alone can change phase/groups or restart the attempt. RUN's
        // workbench is private, so it has no global-store keys to prefetch.
        if (state.script_claim_first && state.script_phase == ScriptPhase::Apply) {
            if (keyless) *keyless = true;
            return 0;
        }
        if (state.script_phase != ScriptPhase::Place && state.script_phase != ScriptPhase::Pin &&
            state.script_phase != ScriptPhase::Validate &&
            state.script_phase != ScriptPhase::Apply) {
            if (keyless) *keyless = true;
            return 0;
        }
    } else if (!cuts_by_worker(state.kind))
        return 0;
    uint32_t n = 0;
    // Metadata of a command with one wave is immutable for its full lifetime. Script
    // group/order metadata is immutable for the lifetime of this posted wave.
    const ShardGroup* group = group_for(*task.scatter, shard);
    if (!group) return 0;
    if (!out) return std::min(group->count, cap);  // Admission only: no key-slice copies.
    // A task that has not been opened yet stands for all parts of its command on this worker.
    const bool whole = state.units && !group->unit.left;
    for (;;) {
        for (uint32_t i = 0; i < group->count && n < cap; ++i) {
            const auto& key = state.keys[state.key_order[group->begin + i]];
            const uint32_t length = !unit && state.kind == Kind::Mset ? op.arg(key.arg + 1).n : 0;
            // MGET alone reads the string itself.
            out[n++] = {key.hash, op.arg(key.arg),
                        length,   !unit && state.kind != Kind::Mget,
                        unit,     unit ? -1 : group->shard};
        }
        if (!whole || !group->unit.next || n == cap) break;
        group = &state.groups[group->unit.next];
    }
    return n;
}

namespace {
// The existing four-window bound includes plain commands and every part of a worker task.
// Only [0, used) is initialized. A group never overwrites a value in place, so the only
// probe that needs argument bytes for write intent is a plain SET.
struct WeaveBatch {
    static constexpr uint32_t capacity = 128;
    struct Probe {
        // Once the slot has been probed, only its object is needed. Keep
        // both walks on the same lines even when only one key was found.
        union {
            uint64_t hash;
            KvObj* object;
        };
        FlatStore* store;
        const Op* set;
        bool header_only;
    };
    Probe probes[capacity];
    uint32_t used = 0, fragments = 0, fragment_keys = 0, units = 0, unit_keys = 0;

    void add(FlatStore& store, uint64_t hash, bool header, const Op* set = nullptr,
             bool slots_warm = false) {
        if (!slots_warm) store.prefetch(hash);
#if TOMO_STRICT_BUILD
        store.strict_prefetch_side(hash);
#endif
        probes[used++] = {hash, &store, set, header};
    }

    // Scripts and EXEC need their own phase and claim checks. Keep their scratch off the
    // ordinary path. These hints always read the old value, even for a write claim.
    [[gnu::noinline]] void unit(const Task& task, const Op& op, int32_t shard, FlatStore& store) {
        WeaveKey keys[capacity];
        const auto count = xshard_weave_keys(task, op, shard, keys, capacity - used);
        units += bool(count);
        unit_keys += count;
        for (uint32_t i = 0; i < count; ++i) add(store, keys[i].hash, false);
    }

    void finish(Server& server, uint32_t self_id, uint32_t covered) {
        uint64_t lines = 0, misses = 0, writes = 0;
        // No command or reclamation runs between the two walks.
        for (uint32_t i = 0; i < used; ++i) {
            auto& p = probes[i];
#if TOMO_STRICT_BUILD
            if (p.store) p.store->strict_prefetch_side_chain(p.hash);
#endif
            p.object = p.store ? p.store->prefetch_object(p.hash) : nullptr;
            misses += !p.object;
        }
        for (uint32_t i = 0; i < used; ++i) {
            const auto& p = probes[i];
            if (p.header_only || !p.object) continue;
            if (p.set)
                p.store->prefetch_weave_value(p.object, p.set->arg(1), true, p.set->arg(2).n,
                                              lines, writes);
            else
                p.store->prefetch_weave_value(p.object, {}, false, 0, lines, writes);
        }
        auto& counts = server.ex_weave_stats(self_id).counts;
        const auto count = [&](unsigned metric, uint64_t delta) {
            const auto i = Server::ExWeaveStats::slot(metric);
            counts[i].store(counts[i].load(std::memory_order_relaxed) + delta,
                            std::memory_order_relaxed);
        };
        static_assert(std::extent_v<std::remove_reference_t<decltype(counts)>> == 11);
        count(0, 2 * (used - misses));
        count(1, lines);
        count(2, 1);
        count(3, misses);
        if (writes) count(4, writes);
        if (fragments) {
            count(5, fragments);
            count(6, fragment_keys);
        }
        count(7, covered);
        count(8, used);
        if (units) {
            count(9, units);
            count(10, unit_keys);
        }
    }
};
}  // namespace

uint32_t xshard_prefetch_weave(const Task* batch, uint32_t n, uint32_t self_id, Server& server,
                               bool plain, bool slots_warm) {
    // Every stage warms the next across the gather. Retain the Op and group for the last
    // stage: a posted task pins its metadata and this owner runs no command in between.
    constexpr uint32_t kMax = WeaveBatch::capacity;
    static_assert(kExecBatch <= kMax);
    // Each step works on the same member. For a short gather this keeps
    // its working set together instead of starting four separate arrays.
    struct Member {
        const Op* op;
        ScatterState* state;
        union {
            const ShardGroup* group;
            const KeyRef* key;
        };
        int32_t shard;
        bool one;
    };
    Member members[kMax];
    // A production gather has at most kExecBatch tasks. For a larger caller stage another
    // slice without changing the key limit or where the caller splits its batch.
    WeaveBatch hints;
    uint32_t covered = 0;
    while (covered < n && hints.used < kMax) {
        const uint32_t tasks = std::min(n - covered, kMax);
        for (uint32_t i = 0; i < tasks; ++i) {
            auto& member = members[i];
            const Task& task = batch[covered + i];
            member.op = nullptr;
            member.state = nullptr;
            if (!task.client || task.op_id == UINT64_MAX || (!plain && !task.scatter)) continue;
            const Op& op = task.client->rob().at(task.op_id);
            const int32_t shard = task.shard >= 0 ? task.shard : op.shard;
            if (uint32_t(shard) >= server.nshards() || server.worker_of_shard(shard) != self_id)
                continue;
            if (task.scatter && op.has_blocking_state()) continue;
            member.op = &op;
            member.shard = shard;
            // Blocking payloads and tagged EXEC carriers are not ScatterStates.
            if (!task.scatter || multi_task_tagged(task)) continue;
            __builtin_prefetch(&task.scatter->kind, 0, 3);
            __builtin_prefetch(&task.scatter->shard_groups, 0, 3);
            __builtin_prefetch(&task.scatter->keys, 0, 3);
            member.state = task.scatter;
        }
        for (uint32_t i = 0; i < tasks; ++i) {
            auto& member = members[i];
            const auto* state = member.state;
            if (!state) continue;
            if (state->multi_child || state->kind == Kind::Script) {
                member.state = nullptr;  // unit() reads only the published phase
                continue;
            }
            if (!cuts_by_worker(state->kind)) {
                member.state = nullptr;
                member.op = nullptr;
                continue;
            }
            if (__builtin_expect(state->check_dispatch, false)) {
                __builtin_prefetch(&state->debug_hop_deadline, 0, 3);
                __builtin_prefetch(&state->debug_fanout_deadline, 0, 3);
            }
            if (state->shard_groups && uint32_t(member.shard) < state->shard_slots)
                __builtin_prefetch(&state->shard_groups[member.shard], 0, 3);
            __builtin_prefetch(member.op->arg_slots(), 0, 3);
        }
        for (uint32_t i = 0; i < tasks; ++i) {
            auto& member = members[i];
            if (!member.state) continue;
            member.group = group_for(*member.state, member.shard);
            if (!member.group) {
                member.state = nullptr;
                member.op = nullptr;
            } else if (member.state->kind == Kind::Mget)
                __builtin_prefetch(member.group, 1, 3);
            else
                __builtin_prefetch(member.group, 0, 3);
        }
        const auto warm_order = [](const Member& member) {
            if (member.group->cell) {
                __builtin_prefetch(member.group->cell, 1, 3);
                __builtin_prefetch(&member.state->pending, 1, 3);
            }
            __builtin_prefetch(&member.state->key_order[member.group->begin], 0, 3);
        };
        uint32_t parts = tasks;
        for (uint32_t i = 0; i < tasks; ++i) {
            auto& member = members[i];
            if (!member.state) continue;
            warm_order(member);
            // Use the same next link as the final walk. A group of one key
            // can still lead a whole chain before the task has been opened.
            uint32_t at = member.state->units && !member.group->unit.left
                              ? member.group->unit.next : 0;
            member.one = !at && member.group->count == 1;
            for (; at && parts < kMax; ++parts) {
                members[parts].group = &member.state->groups[at];
                members[parts].state = member.state;
                members[parts].one = false;
                if (member.state->kind == Kind::Mget)
                    __builtin_prefetch(members[parts].group, 1, 3);
                else
                    __builtin_prefetch(members[parts].group, 0, 3);
                at = members[parts].group->unit.next;
            }
        }
        for (uint32_t i = tasks; i < parts; ++i) warm_order(members[i]);
        for (uint32_t i = 0; i < parts; ++i) {
            auto& member = members[i];
            if (!member.state) continue;
            const auto& state = *member.state;
            if (member.one) {
                // No other key or part needs the group. Keep the very pointer
                // we ask for instead of finding the same key in the next walk.
                member.key = &state.keys[state.key_order[member.group->begin]];
                __builtin_prefetch(member.key, 0, 3);
                continue;
            }
            for (uint32_t j = 0; j < member.group->count && j < 4; ++j)
                __builtin_prefetch(&state.keys[state.key_order[member.group->begin + j]], 0, 3);
        }
        // Consume tasks in FIFO order, including skipped carriers. As before, the task
        // containing the last key belongs to this prefix even if some keys did not fit.
        for (uint32_t i = 0; i < tasks && hints.used < kMax; ++i, ++covered) {
            auto& member = members[i];
            if (!member.op) continue;
            const Op& op = *member.op;
            auto& store = server.shard(member.shard).store();
            if (!member.state) {
                if (batch[covered].scatter) {
                    hints.unit(batch[covered], op, member.shard, store);
                } else if (op.spec && op.argc() >= 2 &&
                           !(op.spec->flags & (CmdFlags::CursorShard | CmdFlags::RandomShard))) {
                    const bool set = op.argc() == 3 && std::strcmp(op.spec->name, "SET") == 0;
                    hints.add(store, op.hash, false, set ? &op : nullptr, slots_warm);
                }
                continue;
            }
            const auto& state = *member.state;
            if (member.one) {
                __builtin_prefetch(op.arg_slot(member.key->arg), 0, 3);
                hints.add(store, member.key->hash, state.kind != Kind::Mget);
                ++hints.fragments;
                ++hints.fragment_keys;
                continue;
            }
            const ShardGroup* group = member.group;
            const bool whole = state.units && !group->unit.left;
            const bool header = state.kind != Kind::Mget;
            const uint32_t before = hints.used;
            FlatStore* target = &store;
            for (;;) {
                const auto count = std::min(group->count, kMax - hints.used);
                for (uint32_t j = 0; j < count; ++j) {
                    const KeyRef& key = state.keys[state.key_order[group->begin + j]];
                    __builtin_prefetch(op.arg_slot(key.arg), 0, 3);
                    if (target)
                        hints.add(*target, key.hash, header);
                    else
                        hints.probes[hints.used++] = {key.hash, nullptr, nullptr, true};
                }
                if (!whole || !group->unit.next || hints.used == kMax) break;
                group = &state.groups[group->unit.next];
                // A read's later part can have moved independently (xshard_open_unit).
                // Keep its place in the window but never probe the new owner's table.
                target = server.worker_of_shard(group->shard) == self_id
                             ? &server.shard(group->shard).store()
                             : nullptr;
            }
            hints.fragments += hints.used != before;
            hints.fragment_keys += hints.used - before;
        }
    }
    hints.finish(server, self_id, covered);
    return covered;
}

ScatterArenaPool::~ScatterArenaPool() {
#if TOMO_STRICT_BUILD
    // POOL20: a pool destroyed while it still holds a floor leaves its IO's list; the slot keeps
    // the lower value until that IO's next publication (conservative: cleanup waits, nothing is
    // freed early). Every ordinary path drains its cuts first and is no longer linked here.
    if (floor_linked_) floor_unlink();
#endif
    reap_deferred(UINT32_MAX);
    trim();
}

// IO pins the directory for a whole request. Only an overflowing owner
// withdraws a block. Only the IO changes refs, detaches a generation or
// publishes a returned chain. Neither side waits or retries on a collision.
struct alignas(64) ScatterCache {
    struct alignas(64) Slot {
        std::atomic<ScatterBlock*> block{nullptr};
    };
    size_t refs = 1;
    uint32_t count;

    static size_t bytes(uint32_t count) { return sizeof(ScatterCache) + count * sizeof(Slot); }
    Slot* slots() { return reinterpret_cast<Slot*>(this + 1); }
    explicit ScatterCache(uint32_t n) : count(n) { new (slots()) Slot[n]; }
    static ScatterBlock taking;
    ScatterBlock* take(uint32_t sid, ScatterState& state);
    void put(uint32_t sid, ScatterBlock* block, ScatterMemory& row);
    void drain(ScatterMemory& row);
};

// The owner writes a private chain for one group, or for all that a unit has here. The first copy that will
// not fit starts a new block sized to the entire observed byte demand so
// far. Earlier slices remain stable. Only the largest block returns to IO,
// so the next equal group fits without growth. A loan trains no copy demand.
struct ScatterBlock {
    ScatterBlock* next;
    size_t capacity;
    size_t used;
    size_t demand;

    static void discard(ScatterBlock* block, ScatterMemory& row) {
        while (block) {
            auto* next = block->next;
            row.gather[std::countr_zero(block->capacity)].release();
            delete[] reinterpret_cast<char*>(block);
            block = next;
        }
    }
    void reset(ScatterMemory& row) {
        discard(std::exchange(next, nullptr), row);
        used = demand = 0;
    }

    [[gnu::noinline]] static void grow(ScatterBlock*& block, ScatterState& state, size_t length) {
        const size_t prior = block ? block->demand : 0;
        constexpr size_t limit = std::bit_floor(size_t(PTRDIFF_MAX)) - sizeof(ScatterBlock);
        if (prior > limit || length > limit - prior) throw std::bad_alloc();
        const size_t bytes = std::bit_ceil(sizeof(ScatterBlock) + prior + length);
        auto* storage = new char[bytes];
        block = new (storage) ScatterBlock{block, bytes, 0, prior};
        state.server->scatter_memory()[state.owner_io].gather[std::countr_zero(bytes)].acquire();
    }

    [[gnu::noinline]] static char* append(ShardGroup& part, ScatterState& state, size_t length) {
        ShardGroup& group = state.units ? state.groups[part.unit.first] : part;
        auto& block = group.spill;
        if (!block && state.mget.cache) block = state.mget.cache->take(group.shard, state);
        if (!block || length > block->capacity - sizeof(ScatterBlock) - block->used)
            grow(block, state, length);
        char* out = reinterpret_cast<char*>(block + 1) + block->used;
        block->used += length;
        block->demand += length;
        return out;
    }
};

ScatterBlock ScatterCache::taking{};

ScatterBlock* ScatterCache::take(uint32_t sid, ScatterState& state) {
    auto& head = slots()[sid].block;
    auto* block = head.load(std::memory_order_relaxed);
    // Claim the whole list before reading next. The only other consumer
    // is trim, which detaches the head and may free it immediately.
    if (!block || block == &taking ||
        !head.compare_exchange_strong(block, &taking, std::memory_order_acquire))
        return nullptr;
    auto* rest = std::exchange(block->next, nullptr);
    auto* marker = &taking;
    if (!head.compare_exchange_strong(marker, rest, std::memory_order_release)) {
        // Trim took the marker. The detached generation must stay empty.
        ScatterBlock::discard(rest, state.server->scatter_memory()[state.owner_io]);
    }
    return block;
}

void ScatterCache::put(uint32_t sid, ScatterBlock* block, ScatterMemory& row) {
    auto& head = slots()[sid].block;
    auto* prior = head.load(std::memory_order_acquire);
    if (prior != &taking) {
        block->next = prior;
        if (head.compare_exchange_strong(prior, block, std::memory_order_release)) return;
        block->next = nullptr;
    }
    // The owner is withdrawing a block. Release just this return.
    ScatterBlock::discard(block, row);
}

void ScatterCache::drain(ScatterMemory& row) {
    for (uint32_t i = 0; i < count; ++i) {
        auto* list = slots()[i].block.exchange(nullptr, std::memory_order_acquire);
        if (list != &taking) ScatterBlock::discard(list, row);
    }
}

// Owner-local cursor. Construct every Nil before any allocation or borrow:
// an OOM halfway through the group still leaves a complete release walk.
struct GatherSpace {
    char* next = nullptr;
    size_t left = 0;

    explicit GatherSpace(ShardGroup& group) {
        if (!group.cell) return;  // strict EXISTS / TOUCH
        new (group.cell) ValueSlot[group.count]{};
        group.filled = true;
        next = reinterpret_cast<char*>(group.cell + group.count);
        left = (-size_t(group.count) * sizeof(ValueSlot) & 63) + 64 * group.extra_lines;
    }
};

[[gnu::always_inline]] static inline void gather_bytes(ScatterState& state, ShardGroup& group,
                                                       GatherSpace& space, ValueSlot& slot,
                                                       Slice value) {
    slot.len = value.n;
    if (value.n <= ValueSlot::kInline) {
        slot.kind = ValueKind::Inline;
        if (value.n) std::memcpy(slot.small, value.p, value.n);
    } else {
        char* data = space.next;
        if (value.n <= space.left) {
            space.next += value.n;
            space.left -= value.n;
        } else {
            data = ScatterBlock::append(group, state, value.n);
        }
        bytes_copy(data, value.p, value.n);
        slot.ptr = data;
        slot.kind = ValueKind::Owned;
    }
}

static void gather_copy(ScatterState& state, ShardGroup& group, GatherSpace& space, ValueSlot& slot,
                        const KvObj& object) {
    if (object.is_int()) {
        char decimal[std::numeric_limits<int64_t>::digits10 + 2];  // sign and final digit
        const auto length = i64_to_dec(decimal, object.int_value());
        // Make the formatter's bound visible to the inlined short-copy helpers.
        if (length > sizeof(decimal)) std::abort();
        gather_bytes(state, group, space, slot, Slice(decimal, length));
    } else {
        KvObjRawReadBuffer raw;
        gather_bytes(state, group, space, slot, kvobj_string_value(&object, raw));
    }
}

void ScatterArenaPool::drop_cache(ScatterCache* cache) {
    if (--cache->refs == 0) release(cache, ScatterCache::bytes(cache->count), generation_ - 1);
}

void ScatterArenaPool::return_buffers(ScatterState& state) {
    if (state.mget.cache) drop_cache(state.mget.cache);
    if (!state.mget.cells_pending && !state.mget.has_spills) return;
    for (uint32_t i = 0; i < state.nsub; ++i) {
        auto& group = state.groups[i];
        auto* block = group.spill;
        if (!block) continue;
        if (!warm_ && state.arena_generation == generation_) {
            const auto n = state.server->nshards();
            if (auto* storage = acquire(ScatterCache::bytes(n)))
                warm_ = new (storage) ScatterCache(n);
        }
        if (state.arena_generation != generation_ || !warm_) {
            ScatterBlock::discard(block, *memory_);
            continue;
        }
        block->reset(*memory_);
        warm_->put(group.shard, block, *memory_);
    }
}

void Server::init_scatter_memory() {
    scatter_memory_.reset(new ScatterMemory[placement_.total_threads()]);
}

void ScatterArenaPool::bind(Server& server, uint32_t io) {
    if (!memory_) {
        const auto& rows = server.scatter_memory();
        memory_ = std::shared_ptr<ScatterMemory>(rows, &rows[io]);
    }
}

static unsigned arena_class(size_t bytes) {
    return std::bit_width(std::max(bytes, alignof(ScatterState)) - 1);
}
// What an arena counts for as its connection's memory.
static uint64_t arena_charge(const ScatterState& state) {
    return uint64_t{1} << arena_class(state.arena_bytes);
}

void* ScatterArenaPool::acquire(size_t bytes) {
    if (!bytes || bytes > UINT32_MAX) return nullptr;
    const unsigned index = arena_class(bytes);
    void* block = cached_[index];
    if (block) {
        cached_[index] = *static_cast<void**>(block);
        if (!cached_[index]) cached_classes_ &= ~(uint64_t{1} << index);
    } else {
        if (::posix_memalign(&block, alignof(ScatterState), size_t{1} << index)) {
            trim();
            return nullptr;
        }
        memory_->arena[index].acquire();
    }
    active_ = true;
    ++live_;
    return block;
}

void ScatterArenaPool::release(void* block, size_t bytes, uint64_t generation) {
    const unsigned index = arena_class(bytes);
    --live_;
    if (generation != generation_) {
        std::free(block);
        memory_->arena[index].release();
        return;
    }
    std::construct_at(static_cast<void**>(block), cached_[index]);
    cached_[index] = block;
    cached_classes_ |= uint64_t{1} << index;
}

void ScatterArenaPool::destroy_storage(ScatterState* state) {
    const bool pooled = state->pooled;
    const size_t bytes = state->arena_bytes;
    const auto generation = state->arena_generation;
    state->~ScatterState();
    if (pooled)
        release(state, bytes, generation);
    else
        std::free(state);  // non-pool callers, including joined lifetime fixtures
}

void ScatterArenaPool::trim() {
    // A late return from before this boundary must not repopulate the cache.
    ++generation_;
    if (warm_) {
        warm_->drain(*memory_);
        drop_cache(std::exchange(warm_, nullptr));
    }
    while (cached_classes_) {
        const unsigned index = std::countr_zero(cached_classes_);
        cached_classes_ &= cached_classes_ - 1;
        while (void* block = cached_[index]) {
            cached_[index] = *static_cast<void**>(block);
            std::free(block);
            memory_->arena[index].release();
        }
    }
}

[[gnu::noinline]] ScatterPrepare xshard_prepare_script(Server&, Op&, ScatterArenaPool&, uint32_t,
                                                       uint64_t, ScatterDispatch&, bool, Client*);

// One implementation, two compiled routes. The ordinary route classifies once and hands scripts
// off before constructing the reload lifetime guard. The FIFO call and its argument liveness
// belong only to the script route; no script admission state is added to an ordinary command.
namespace {
// Keep file recovery and its cleanup out of the common cross-shard dispatch body.
// The cold attribute keeps this recovery branch out of the normal hot block layout.
// `image` holds the map the loaded log ends with. It stays null when there is no log to load.
[[gnu::cold, gnu::noinline]] bool prepare_debug_loadaof(
    Server& server, Op& op, uint32_t owner_io, Client* origin_client,
    std::unique_ptr<SnapshotLoadPlan>& image, std::unique_ptr<SnapshotLoadPlan>& aof_reload_base,
    std::vector<std::unique_ptr<AofReplayPlan>>& aof_reload_increments) {
    if (!debug_command_allowed(server, origin_client)) {
        reply_debug_command_denied(op);
        return false;
    }
    if (server.aof().configured() &&
        !server.aof().wait_until_drained(server.thread(owner_io), 5000)) {
        reply_err(op.sink(), "ERR timed out flushing AOF before reload");
        return false;
    }
    std::string warning;
    std::string error;
    try {
        if (aof_read_recovery(server.cfg(), server.nshards(), aof_reload_base,
                              aof_reload_increments, warning, error)) {
            // Redis empties the server before it looks for the files, and reports a missing log
            // after that. Without any file the owners do the same and carry the error to retire.
            if (!aof_reload_base && aof_reload_increments.empty()) return true;
            image = std::make_unique<SnapshotLoadPlan>();
            if (aof_reload_base) {
                aof_reload_base->metadata_loaded = true;
                image->database_map = aof_reload_base->database_map;
            } else
                image->database_map = server.databases().capture();
            return true;
        }
    } catch (const std::bad_alloc&) {
        error = "out of memory reading the log";
    }
    // A log that cannot be read replaces nothing.
    std::fprintf(stderr, "DEBUG LOADAOF refused: %s\n", error.c_str());
    reply_err(op.sink(), "ERR Error trying to load the AOF files, check server logs.");
    return false;
}

// Load one owner's section of the image: into `shard` itself, or into a private store for the vote.
// The loaders ask for no room under `maxmemory` (MemoryLimitLift), as at boot and in Redis: a refusal
// here would be retried forever.
bool reload_decode(ScatterState& state, Shard& owner, Shard& shard, std::string& error) {
    Server& server = *state.server;
    if (state.kind == Kind::DebugReload)
        return &owner == &shard
                   ? snapshot_load_shard(*state.reload_plan, server, shard, error)
                   : snapshot_decode_shard(*state.reload_plan, server, owner, shard, error);
    if (state.aof_reload_base &&
        !(&owner == &shard
              ? snapshot_load_shard(*state.aof_reload_base, server, shard, error)
              : snapshot_decode_shard(*state.aof_reload_base, server, owner, shard, error)))
        return false;
    const AofReload reload{owner, state.reload_plan->database_map.data()};
    for (const auto& increment : state.aof_reload_increments)
        if (!aof_load_shard(*increment, server, shard, error, &reload)) return false;
    return true;
}

// The vote. It decodes everything the owner is about to install, so a damaged section is found
// while the live keys, libraries and map are still untouched.
bool reload_accept(ScatterState& state, Shard& shard, std::string& error) {
    try {
        Shard scratch;
        scratch.init_private(state.server, shard.id(), shard.type_limits(), shard.stream_limits());
        if (!reload_decode(state, shard, scratch, error)) return false;
    } catch (const std::bad_alloc&) {
        error = "out of memory decoding the image";
        return false;
    }
    if (shard.id() != 0 || DatabaseMap::loadable(state.reload_plan->database_map.data()))
        return true;
    error = "the image needs a database mapping this server cannot publish";
    return false;
}

// Each journal record is a whole registry, so the last one is what the log ends with.
bool reload_libraries(const ScatterState& state, std::string& error) {
    const auto& log = state.aof_reload_increments;
    for (auto increment = log.rbegin(); increment != log.rend(); ++increment)
        if (!(*increment)->function_journal.empty())
            return function_restore_journal(Slice((*increment)->function_journal.back()), error);
    const SnapshotLoadPlan* image =
        state.kind == Kind::DebugReload ? state.reload_plan.get() : state.aof_reload_base.get();
    return !image ||
           function_snapshot_load(Slice(reinterpret_cast<const char*>(image->functions.data()),
                                        image->functions.size()),
                                  image->flush, image->merge, error);
}

// DEBUG RELOAD and DEBUG LOADAOF on one owner, inside their database boundary. As in SWAPDB, every
// owner reports before any of them changes live data. Shard 0 then replaces the libraries in one
// step, so a refused image changes nothing at all. After that only an allocation can fail, and it is
// retried, as the collapse of a decided FLUSH is: the boundary never ends on half an image.
[[gnu::cold, gnu::noinline]] ScatterTaskResult reload_shard(ScatterState& state, ShardGroup& group,
                                                            Shard& shard) {
    // The loader can clear both tables or merge arbitrary keys and, unlike FLUSH, has no per-key
    // snapshot pre-image pass. No capture can start inside the reload boundary; one that is still
    // handing this shard back finishes first.
    if (shard.store().snapshot_active()) return ScatterTaskResult::Defer;
#if TOMO_STRICT_BUILD
    shard.store().strict_mark_epoch();
#endif
    // LOADAOF without any log file: empty the server, then report it (prepare_debug_loadaof).
    const bool absent = !state.reload_plan;
    const char* command = state.kind == Kind::DebugReload ? "RELOAD" : "LOADAOF";
    std::string error;
    auto refuse = [&] {
        std::fprintf(stderr, "DEBUG %s refused on shard %d: %s\n", command, shard.id(),
                     error.c_str());
        group.error = WorkError::Corrupt;
    };
    if (!shard.watch_all_write_ready(state.multi_parent)) {
        if (!state.multi_child) shard.note_txn_boundary(Shard::TxnBlindNote);
        return ScatterTaskResult::Defer;
    }
    if (!state.multi_child) shard.clear_txn_boundary_notes(Shard::TxnBlindNote);
    if (!group.swap_ready) {
        if (!absent && !reload_accept(state, shard, error)) refuse();
        group.swap_ready = true;
        state.swap_ready_count.fetch_add(1, std::memory_order_acq_rel);
    }
    if (state.swap_ready_count.load(std::memory_order_acquire) != state.nsub)
        return ScatterTaskResult::Defer;
    if (shard.id() == 0 && !state.swap_done.load(std::memory_order_acquire)) {
        WorkError refused;
        state.swap_succeeded = !first_error(state, refused);
        if (state.swap_succeeded && !absent && !reload_libraries(state, error)) {
            state.swap_succeeded = false;
            refuse();
        }
        // The duplicate check has passed. A retried NOFLUSH install meets its own earlier keys.
        if (!absent) state.reload_plan->merge = true;
        state.swap_done.store(true, std::memory_order_release);
    }
    if (!state.swap_done.load(std::memory_order_acquire)) return ScatterTaskResult::Defer;
    if (!state.swap_succeeded) return ScatterTaskResult::Complete;
    if (!group.reload_installed) {
        auto foreign_read_scope = shard.store().foreign_read_poison_guard();
        if (absent || state.reload_plan->flush) {
            // As FLUSHALL: a watched key that existed is modified, whatever the image holds.
            if (!shard.watch_flush()) return ScatterTaskResult::Retry;
            shard.store().clear();
        }
        if (absent) {
            shard.publish_size();
            group.error = WorkError::Corrupt;
        } else if (!reload_decode(state, shard, shard, error)) {
            if (!state.conditional_failed.exchange(true, std::memory_order_relaxed))
                std::fprintf(stderr, "DEBUG %s waits for memory on shard %d: %s\n", command,
                             shard.id(), error.c_str());
            return ScatterTaskResult::Retry;
        }
        group.reload_installed = true;
        if (state.exact_sum.fetch_add(1, std::memory_order_acq_rel) + 1 != state.nsub)
            return ScatterTaskResult::Complete;
    }
    // Last owner in. Nobody routes by the map inside the boundary, and no peer is still in a long
    // load that would hold the retired one.
    if (!absent) {
        const auto& map = state.reload_plan->database_map;
        if (static_cast<const DatabaseMap::Payload&>(state.server->databases().capture()) != map &&
            !state.server->databases().restore(map.data()))
            return ScatterTaskResult::Retry;
    }
    return ScatterTaskResult::Complete;
}
}  // namespace

#if TOMO_STRICT_BUILD
// At most kLeanGroupsPerConnection (strict_reads.h) admitted groups per connection. The write gate runs
// a connection's MSETs one at a time, so any more of them would only wait at the gate and hold the
// room of their worker's window. Measured at c16d32k32x11: without the bound
// gate queues grew 16 deep, with 3x the deferred-head polls and 15% less throughput.
inline bool strict_lean_group_cap(const Client* client) {
#ifdef TOMO_STRICT7STARVE_NC_UNFAIR
    (void)client;
    return false;  // negative-control: the unfixed admission (no per-connection bound)
#else
    return client && client->atomic_groups_io() >= order::kLeanGroupsPerConnection;
#endif
}
#endif

// The ordinary dispatch path validates a multi-key command before it may pick
// its one-owner shortcut. EXEC picks a local child itself, so every check whose
// owner handler trusts that validation lives here once, for both paths.
namespace {
bool children_bitop(Op& op) {
    BitOperation operation;
    if (!bitop_operation(op.arg(1), operation)) {
        reply_syntax(op.sink());
        return false;
    }
    if (operation == BitOperation::Not && op.argc() != 4) {
        reply_err(op.sink(), "ERR BITOP NOT must be called with a single source key.");
        return false;
    }
    return true;
}

bool children_copy(const Server& server, Op& op, bool& copy_replace) {
    for (uint32_t i = 3; i < op.argc();) {
        if (op.arg(i).eq_icase("replace")) {
            copy_replace = true;
            i++;
        } else if (op.arg(i).eq_icase("db") && i + 1 < op.argc()) {
            // Three answers, in redis's order: not an integer, outside the int range it
            // parses into, and only then "out of range" for the configured database count.
            int64_t db = 0;
            if (!parse_i64(op.arg(i + 1), db)) {
                reply_err(op.sink(), "ERR value is not an integer or out of range");
                return false;
            }
            if (db < INT32_MIN || db > INT32_MAX) {
                reply_err(op.sink(),
                          "ERR value is out of range, value must between "
                          "-2147483648 and 2147483647");
                return false;
            }
            if (db < 0 || uint64_t(db) >= server.cfg().databases) {
                reply_err(op.sink(), "ERR DB index is out of range");
                return false;
            }
            i += 2;
        } else {
            reply_syntax(op.sink());
            return false;
        }
    }
    return true;
}

// The end of SINTERCARD and ZINTERCARD: any number of LIMIT pairs, each one checked, and the last
// one counts. The local arms read the limit back as the last argument.
bool children_limits(Op& op, uint32_t arg, uint64_t& limit) {
    for (; arg < op.argc(); arg += 2) {
        if (arg + 1 == op.argc() || !op.arg(arg).eq_icase("limit")) {
            reply_syntax(op.sink());
            return false;
        }
        int64_t parsed = 0;
        if (!parse_i64(op.arg(arg + 1), parsed) || parsed < 0) {
            reply_err(op.sink(), "ERR LIMIT can't be negative");
            return false;
        }
        limit = static_cast<uint64_t>(parsed);
    }
    return true;
}

// The owner handler reads numkeys and LIMIT back without a check. A count past
// the arguments would index beyond them.
bool children_sintercard(Op& op, uint32_t& count, uint64_t& limit) {
    // Both scalars come from getRangeLongFromObject with a message of their own, so an
    // unparseable numkeys and a numkeys of 0 answer alike, and likewise for LIMIT. Only the
    // "more keys than arguments" case has its own text.
    int64_t parsed = 0;
    if (!parse_i64(op.arg(1), parsed) || parsed < 1) {
        reply_err(op.sink(), "ERR numkeys should be greater than 0");
        return false;
    }
    if (static_cast<uint64_t>(parsed) > op.argc() - 2) {
        reply_err(op.sink(), "ERR Number of keys can't be greater than number of args");
        return false;
    }
    count = static_cast<uint32_t>(parsed);
    return children_limits(op, 2 + count, limit);
}

bool children_lmove(Op& op, bool& from_left, bool& to_left) {
    if (!(op.arg(3).eq_icase("left") || op.arg(3).eq_icase("right")) ||
        !(op.arg(4).eq_icase("left") || op.arg(4).eq_icase("right"))) {
        reply_syntax(op.sink());
        return false;
    }
    from_left = op.arg(3).eq_icase("left");
    to_left = op.arg(4).eq_icase("left");
    return true;
}

}  // namespace
#include "../core/dispatch_epoch.h"

namespace {
// All fresh apply windows and all replacement attempts go through this
// handshake before ownership transfer. Either the freeze RMW follows us
// and sees the count, or we close the provisional window without posting.
bool try_apply_open(Server& server, uint32_t io, std::atomic<bool>& flag) {
    server.atomic_apply_open(io, flag);
    if (server.apply_open_allowed()) return true;
    server.atomic_apply_close(io, flag);
    return false;
}

// A completed RESP array has one IO-owned offset table. On refusal append
// the immutable part of its plan to that allocation. No cut, arena, credit,
// owner, selected handler, argv pointer or permission is retained.
struct ParkedScatter {
    DispatchEpoch epoch;
    uint32_t keys, groups, largest;
    uint16_t command;
    Kind kind;
    uint8_t ns;

    RouteKey* routes() { return reinterpret_cast<RouteKey*>(this + 1); }
    uint32_t* first() { return reinterpret_cast<uint32_t*>(routes() + keys); }
};
static_assert(sizeof(RespFrontier::Arg) % alignof(ParkedScatter) == 0);
static_assert(sizeof(ParkedScatter) % alignof(RouteKey) == 0);
static_assert(std::is_trivially_copyable_v<ParkedScatter> &&
              std::is_trivially_copyable_v<RouteKey>);

ParkedScatter* parked_scatter(Client& client) {
    auto& f = client.multibulk_frontier();
    return reinterpret_cast<ParkedScatter*>(f.args + f.completed);
}

// Counted flat key ranges have no auxiliary option state. Other kinds
// continue through the full validator, including scripts and derived keys.
bool reusable_routes(Kind kind) {
    return kind == Kind::Mget || kind == Kind::Mset || kind == Kind::Msetnx ||
           kind == Kind::Exists || kind == Kind::Del || kind == Kind::Unlink || kind == Kind::Touch;
}

}  // namespace

struct HeadAttempt {
    ParkedScatter* cached = nullptr;
    ScatterArenaPool::Scratch scratch;
    RouteKey* routes = nullptr;
    uint32_t first[UINT8_MAX + 1];  // one representative per physical shard
    uint32_t keys = 0, groups = 0, requested = 0;
    Kind kind;
    ScatterRoom room;
    bool prefix = false;  // refused only because older commands of the connection are in flight

    [[gnu::cold, gnu::noinline]] void park(Server& server, Client& client, uint32_t io,
                                           const Op& op, uint32_t consumed) const {
        if (cached || !groups) return;
        const auto epoch = DispatchEpoch::capture(server, client, io);
        if (epoch.controls & 1) return;
        const char* frame = client.frame_data();
        if (*frame != '*') return;  // decoded inline arguments own different storage
        const size_t bytes = sizeof(RespFrontier::Arg) * op.argc() + sizeof(ParkedScatter) +
                             sizeof(RouteKey) * keys + sizeof(uint32_t) * groups;
        auto& f = client.multibulk_frontier();
        if (bytes > size_t(f.capacity) * sizeof(*f.args)) {
            const size_t slots = (bytes + sizeof(*f.args) - 1) / sizeof(*f.args);
            auto* buf = std::realloc(f.args, slots * sizeof(*f.args));
            if (!buf) return;  // retain the original frame for a normal parse
            f.args = static_cast<RespFrontier::Arg*>(buf);
            f.capacity = static_cast<uint32_t>(slots);
        }
        uint32_t largest = 0;
        for (uint32_t a = 0; a < op.argc(); ++a) {
            const Slice arg = op.arg(a);
            f.args[a] = {static_cast<uint32_t>(arg.p - frame), arg.n};
            largest = std::max(largest, arg.n);
        }
        f.completed = op.argc();
        f.next = consumed;
        auto* saved = std::construct_at(
            parked_scatter(client), ParkedScatter{epoch, keys, groups, largest, op.spec->id, kind,
                                                  static_cast<uint8_t>(op.arg(1).ns)});
        std::memcpy(saved->routes(), routes, keys * sizeof(RouteKey));
        std::memcpy(saved->first(), first, groups * sizeof(uint32_t));
        client.mark_parked_head();
    }
};

bool xshard_restore_head(Server& server, Client& client, uint32_t io, Op& op, uint32_t& pos,
                         uint64_t max_bulk, const char** error) {
    auto& f = client.multibulk_frontier();
    const auto& saved = *parked_scatter(client);
    if (saved.epoch != DispatchEpoch::capture(server, client, io) || !max_bulk ||
        saved.largest > max_bulk || f.next != client.frame_size()) {
        client.discard_parked_head();
        return false;
    }
    const char* frame = client.frame_data();
    for (uint32_t a = 0; a < f.completed; ++a)
        if (!op.push_arg(Slice(frame + f.args[a].offset, f.args[a].length))) {
            *error = "ERR out of memory parsing command";
            return true;
        }
    pos = client.rpos();  // already debited at first framing
    return true;
}

bool blocking_move_eligible(Op& op);

// Client::seen for a unit whose reply goes out: its ticket is above everything that it has found. One
// that was refused, or has only read, has none, and has looked at the newest state or at one drawn late.
uint64_t unit_ticket(Server& server, const std::atomic<uint64_t>& epoch) {
    const uint64_t ticket = epoch.load(std::memory_order_acquire);
    return ticket && ticket != kAtomicCancelledEpoch ? ticket : server.atomic_commit_drawn();
}

#if !TOMO_STRICT_BUILD
// The first lookup can arrive behind a held read. Rebuild the live part of the record once
// from the parser's pinned arguments. An owner can be filling the reply, so do not inspect
// the scatter pointer or any other reply field. Keep opaque writes conservative.
[[gnu::cold, gnu::noinline]] OpenWrites* begin_open_writes(Server& server, Rob<kRobWindow>& rob) {
    auto* writes = rob.start_open_writes(server.atomic_commit_drawn());
    if (!writes) return nullptr;
    const uint64_t oldest = rob.flush_id();
    writes->identify(oldest, [&](uint64_t id) {
        const Op& older = rob.at(id);
        constexpr auto may_write = CmdFlags::Write | CmdFlags::SnapshotWrite | CmdFlags::Transaction;
        if (!older.spec || !(older.spec->flags & may_write)) return;
        const auto keys = command_keys(older);
        if (!keys.key_count) return writes->add_unknown(id);
        writes->add(
            oldest, id, keys.key_count,
            [&](uint32_t i) { return FlatStore::hash_key(command_key(older, keys, i)); }, [] {});
    });
    return writes;
}

template <bool Read>
[[gnu::always_inline]] inline bool own_write_executed(Server& server, Client& client, const Op& older,
                                                      uint64_t& ticket) {
    const OpState state = older.state.load(std::memory_order_acquire);
    if (state != OpState::Done && state != OpState::AofWait) return false;
    if constexpr (!Read) return true;
    // A single-key write has noted its ticket. A group notes it at retirement.
    const ScatterState* unit = older.scatter_state();
    ticket = std::max(ticket, unit ? unit_ticket(server, unit->epoch) : client.seen());
    return true;
}

// Called only on a local write-ring hit, after the local lane has declined the read.
// Retirement can be held up by an unrelated read. Check execution once per matching
// slot and cover its ticket before sending the command to its owners.
template <bool Read, class HashAt>
[[gnu::noinline]] bool local_writes_pending(Server& server, ScatterArenaPool& pool, Client& client,
                                            Op& op, uint32_t first, uint32_t count, HashAt& hash_at) {
    auto& rob = client.rob();
    uint64_t checked = 0, ticket = 0;
    for (uint32_t i = first; i < count; ++i) {
        uint64_t slots = rob.read_local_matching_writes(hash_at(i)) & ~checked;
        checked |= slots;
        while (slots) {
            const Op& older = rob.at(__builtin_ctzll(slots));
            if (!own_write_executed<Read>(server, client, older, ticket)) return true;
            slots &= slots - 1;
        }
    }
    if (Read && ticket && (!op.has_read_cut() || ticket > op.read_cut(0)))
        pool.raise_cut(server, op, ticket);
    return false;
}

// A read of several keys has one cut and one instant, and both cover every earlier command of its connection
// that writes one of these keys, or has looked at its newest state to decide whether to. For the connection
// finds its own versions at any cut, and with them what they stand on. So the read starts when those commands
// are over. True: one of them is under way. Otherwise the cut of `op` goes up as far as it has to.
// A blind write can use the same index to keep a conflicting group out of
// the window. It takes no cut and must leave all tickets for later reads.
template <bool Read = true, class HashAt>
bool own_writes_open(Server& server, ScatterArenaPool& pool, Client& client, Op& op, uint32_t count,
                     HashAt&& hash_at) {
    auto& rob = client.rob();
    if (server.read_local_enabled())  // on record: every write under way (read_local_parse.inc)
        return [&]() [[gnu::noinline]] {
            if (!rob.keeps_write_record()) rob.start_write_record();
            for (uint32_t i = 0; i < count; ++i)
                if (rob.read_local_write_conflicts(hash_at(i)))
                    return local_writes_pending<Read>(server, pool, client, op, i, count, hash_at);
            return false;
        }();
    // PFCOUNT has no cut of the pass, since it can write. It takes the watermark, as KEYS and SORT do.
    if (Read && !op.has_read_cut()) server.atomic_commit_reach(client.seen());
    const uint64_t oldest = rob.flush_id();
    const uint64_t cut = !Read ? 0 : op.has_read_cut() ? op.read_cut(0) : server.atomic_snapshot();
    OwnWrite own = OwnWrite::None;
    uint64_t ticket;
    OpenWrites* writes = rob.open_writes();
    if (!writes) writes = begin_open_writes(server, rob);
    if (writes) {
        ticket = writes->ticket();
        if (Read && ticket <= cut) writes->forget(oldest);
        if (!writes->empty())
            own = writes->find(oldest, count, hash_at, [&](uint32_t command) {
                return own_write_executed<Read>(server, client, rob.at(command), ticket);
            });
    } else {
        ticket = server.atomic_commit_drawn();
        own = OwnWrite::UnderWay;
    }
    if (own == OwnWrite::UnderWay && rob.in_flight()) return true;
    if (Read && own != OwnWrite::None && ticket > cut) pool.raise_cut(server, op, ticket);
    return false;
}
#endif

template <bool ScriptOnly>
[[gnu::always_inline]] inline ScatterPrepare xshard_prepare_body(
    Server& server, Op& op, ScatterArenaPool& pool, uint32_t owner_io, uint64_t origin_conn_id,
    ScatterDispatch& dispatch, bool force_atomic, Client* origin_client) {
    auto* head = dispatch.take_head();
    // Both IO walkers lower a new blocked phase through this entry.
    // A refused start must leave the existing ROB slot and barrier intact.
    if constexpr (!ScriptOnly)
        if (__builtin_expect(op.has_blocking_state(), false) && !blocking_move_eligible(op))
            return ScatterPrepare::Backpressure;
    auto* cached = head ? head->cached : nullptr;
    const bool all_shards = !ScriptOnly && !cached &&
                            ((TOMO_TEST_BEFORE(scatter, op.spec->flags & CmdFlags::AllShards)) ||
                             ((op.spec->flags & CmdFlags::ConfigRoute) &&
                              command_config_routes_all_shards(op, force_atomic)));
    Kind kind;
    if constexpr (ScriptOnly)
        kind = Kind::Script;
    else if (cached)
        kind = cached->kind;
    else if (__builtin_expect(all_shards, false)) {
        kind = op.cmd_name().eq_icase("randomkey") ? Kind::RandomKey
               : op.cmd_name().eq_icase("info")    ? Kind::DatabaseInfo
               : op.cmd_name().eq_icase("swapdb")  ? Kind::Swapdb
               : op.cmd_name().eq_icase("dbsize")  ? Kind::DbsizeExact
               : op.cmd_name().eq_icase("debug") && op.arg(1).eq_icase("borrowcount")
                   ? Kind::DebugBorrowCount
               : op.cmd_name().eq_icase("debug") && op.arg(1).eq_icase("loadaof")
                   ? Kind::DebugLoadAof
               : op.cmd_name().eq_icase("debug") ? Kind::DebugReload
                                                 : Kind::AllShards;
        if (kind == Kind::AllShards && xshard_flush_command(op))
            return xshard_prepare_flush(server, op, pool, owner_io, origin_conn_id, dispatch,
                                        force_atomic, origin_client);
    } else if (!(op.spec->flags & CmdFlags::MultiShard) || !classify(op, kind))
        return ScatterPrepare::NotScatter;

    if (kind == Kind::Swapdb && origin_client) {
        if (!multidb_validate_swap(server, op)) return ScatterPrepare::Error;
        if constexpr (kSingleDatabase) {
            reply_ok(op.sink());
            return ScatterPrepare::Error;  // already-built local reply, with no map state
        }
        if (!server.database_boundary_begin(*origin_client, owner_io,
                                            origin_client->rob().dispatch_id()))
            return ScatterPrepare::Backpressure;
    }

    // A DEBUG loader replaces the whole image, so it runs alone like SWAPDB. The boundary waits for
    // an older capture and for every earlier command, and the first later one starts after the last
    // owner has installed its section. Refuse a bad request before any traffic stops for it.
    if ((kind == Kind::DebugReload || kind == Kind::DebugLoadAof) && origin_client) {
        ReloadOptions options;
        if (!debug_command_allowed(server, origin_client)) {
            reply_debug_command_denied(op);
            return ScatterPrepare::Error;
        }
        if (kind == Kind::DebugReload && !debug_reload_options(op, options))
            return ScatterPrepare::Error;
        // The dispatcher starts a barrier command at an empty ROB only. Wait for that here, or it
        // would drop a finished SAVE and take another.
        if (origin_client->rob().in_flight() ||
            !server.database_boundary_begin(*origin_client, owner_io,
                                            origin_client->rob().dispatch_id())) {
            if (head && origin_client->rob().in_flight()) head->prefix = true;
            return ScatterPrepare::Backpressure;
        }
    }

    // MOVE is classified as Renamenx. Keep its name decoding in that cold
    // branch so RANDOMKEY's extra setup cannot enlarge ordinary read scopes.
    if constexpr (!ScriptOnly)
        if (kind == Kind::Renamenx && op.cmd_name().eq_icase("move")) {
            // Both ordinary dispatch and EXEC already identified this operation's
            // keys from one map. Never resolve a second map during lowering.
            if (!multidb_prepare_move(server, op)) return ScatterPrepare::Error;
        }

    if constexpr (!ScriptOnly) {
        if (kind == Kind::Script) {
#if !TOMO_STRICT_BUILD
            // EVAL_RO over keys of one shard is a read like any other. Over several shards it takes its cut
            // when all its keys are reserved.
            int64_t keys = 0;
            if (head && origin_client && !force_atomic && !(op.spec->flags & CmdFlags::Write) &&
                op.argc() > 4 && parse_i64(op.arg(2), keys) && keys > 1 && keys <= op.argc() - 3 &&
                own_writes_open(server, pool, *origin_client, op, static_cast<uint32_t>(keys),
                                [&](uint32_t i) { return FlatStore::hash_key(op.arg(3 + i)); })) {
                head->prefix = true;
                return ScatterPrepare::Backpressure;
            }
#endif
            return xshard_prepare_script(server, op, pool, owner_io, origin_conn_id, dispatch,
                                         force_atomic, origin_client);
        }
    }

    // DEBUG RELOAD/LOADAOF are asynchronous all-owner loads. Publish that fact before any file
    // (not a bool) makes overlapping refused/debug attempts unable to clear each other's witness.
    struct RuntimeLoadingGuard {
        Server* server = nullptr;
        bool active = false;
        ~RuntimeLoadingGuard() {
            if (active) server->loading_end();
        }
    } loading_guard;
    if (kind == Kind::DebugReload || kind == Kind::DebugLoadAof) {
        if (!server.loading_begin(origin_client != nullptr)) {
            reply_err(op.sink(), "ERR loading is not allowed during a placement transition");
            return ScatterPrepare::Error;
        }
        loading_guard.server = &server;
        loading_guard.active = true;
    }

    bool claim_first_enabled = ScriptOnly && !force_atomic && origin_client;
#ifdef TOMO_CLAIMFIRST_NEGATIVE_CONTROL
    claim_first_enabled = false;
#endif
    ScriptRouteMetadata script_metadata;
    uint64_t hint_identity = 0;
    uint32_t script_first = 0, script_count = 0;
    if (kind == Kind::Script) {
        // The plan of an EXEC (force_atomic) has said who runs its child.
        if (!force_atomic)
            op.set_script_user(origin_client ? origin_client->acl_user_idx() : kAclDefaultUser);
        if (!command_validate_script_route(op, script_first, script_count,
                                           claim_first_enabled ? &script_metadata : nullptr))
            return ScatterPrepare::Error;
        // Zero/one-key activations retain the established local route.
        if (script_count <= 1) return ScatterPrepare::NotScatter;
    }

    const uint64_t atomic_mode = server.atomic_mode_state();
    const bool tracking = atomic_mode != 0;
    const bool atomic_enabled = force_atomic || (atomic_mode & Server::kAtomicEnabledBit);
    const bool script_guard = server.script_intents_active();
    const bool atomic_write = (atomic_enabled || script_guard) && is_atomic_write_kind(kind);

    // The ordinary handlers are already the optimal one-key path.
    if ((kind == Kind::Del || kind == Kind::Unlink || kind == Kind::Exists ||
         kind == Kind::Touch) &&
        op.argc() == 2)
        return ScatterPrepare::NotScatter;
    if (kind == Kind::Pfcount && op.argc() == 2) return ScatterPrepare::NotScatter;

    XshardKeyHints key_hints;
    if (kind == Kind::Script) {
        key_hints.first = script_first;
        key_hints.count = script_count;
    }
    // Scripts cannot reload. Do not instantiate a second set of loader destructors: doing so
    // changes GCC's inline decisions for the ordinary route's otherwise unchanged cleanup.
    struct NoReload {};
    std::conditional_t<ScriptOnly, NoReload, std::unique_ptr<SnapshotLoadPlan>> reload_plan;
    std::conditional_t<ScriptOnly, NoReload, std::unique_ptr<SnapshotLoadPlan>> aof_reload_base;
    std::conditional_t<ScriptOnly, NoReload, std::vector<std::unique_ptr<AofReplayPlan>>>
        aof_reload_increments;
    if constexpr (!ScriptOnly)
        if (all_shards) {
            if (kind == Kind::DebugBorrowCount) {
                if (!debug_command_allowed(server, origin_client)) {
                    reply_debug_command_denied(op);
                    return ScatterPrepare::Error;
                }
            } else if (kind == Kind::DebugReload) {
                if (!debug_command_allowed(server, origin_client)) {
                    reply_debug_command_denied(op);
                    return ScatterPrepare::Error;
                }
                if (!prepare_debug_reload(server, op, owner_io, reload_plan))
                    return ScatterPrepare::Error;
            } else if (kind == Kind::DebugLoadAof) {
                if (!prepare_debug_loadaof(server, op, owner_io, origin_client, reload_plan,
                                           aof_reload_base, aof_reload_increments))
                    return ScatterPrepare::Error;
            } else {
                const bool valid = (op.spec->flags & CmdFlags::ConfigRoute)
                                       ? command_validate_config_set(op)
                                       : command_validate_all_shards(op);
                if (!valid) return ScatterPrepare::Error;
            }
        }
    if ((kind == Kind::Mset || kind == Kind::Msetnx) && (op.argc() & 1u) == 0) {
        reply_err(op.sink(), name_is(op, "MSET")
                                 ? "ERR wrong number of arguments for 'mset' command"
                                 : "ERR wrong number of arguments for 'msetnx' command");
        return ScatterPrepare::Error;
    }
    if (kind == Kind::Bitop && !children_bitop(op)) return ScatterPrepare::Error;

    uint64_t sinter_limit = 0;
    LcsOptions lcs_options;
    uint32_t sinter_count = 0;
    // LCS parses its trailing option words on IO and the result rides in the arena header. An error
    // in them is answered at the end (finish_lcs), after the types of the keys.
    if (kind == Kind::Lcs) lcs_parse_options(op, lcs_options);
    if (kind == Kind::Sintercard) {
        if (!children_sintercard(op, sinter_count, sinter_limit)) return ScatterPrepare::Error;
        key_hints.count = sinter_count;
    }

    uint32_t zset_count = 0;
    uint64_t zset_limit = 0;
    std::vector<double> zset_weights;
    ZAggregate zset_aggregate = ZAggregate::Sum;
    bool zset_withscores = false;
    if (is_any_zsetop(kind) && !parse_zset_operation(op, kind, zset_count, zset_weights,
                                                     zset_aggregate, zset_withscores, zset_limit))
        return ScatterPrepare::Error;
    if (is_any_zsetop(kind)) key_hints.count = zset_count;

    GeoRoute geo_route;
    if (is_geo_kind(kind) && !geo_prepare_route(op, geo_route)) return ScatterPrepare::Error;
    if (is_geo_kind(kind)) {
        key_hints.store = geo_route.store;
        key_hints.source = geo_route.source_arg;
        key_hints.destination = geo_route.destination_arg;
    }

    PopArgs pop;
    if (is_atomic_pop_kind(kind)) {
        if (!parse_pop(op, kind, pop)) return ScatterPrepare::Error;
        key_hints.first = pop.first;
        key_hints.count = pop.keys;
    }

    ImageRangeOptions range_options;
    ImageRangeSpec range_spec;
    if (kind == Kind::Zrangestore && (!parse_zrangestore_options(op, range_options) ||
                                      !parse_zrangestore_range(op, range_options, range_spec)))
        return ScatterPrepare::Error;

    SortOptions sort_options;
    if (kind == Kind::Sort && !parse_sort_options(op, sort_options)) return ScatterPrepare::Error;
    if (kind == Kind::Sort) {
        key_hints.store = sort_options.store;
        key_hints.destination = sort_options.store_arg;
    }
    StreamXreadArgs xread_options;
    if (kind == Kind::Xread && !stream_parse_xread(op, xread_options)) return ScatterPrepare::Error;
    StreamXreadGroupArgs xreadgroup_options;
    if (kind == Kind::Xreadgroup) {
        if (!stream_parse_xreadgroup(op, xreadgroup_options)) return ScatterPrepare::Error;
        xread_options.first_key = xreadgroup_options.key_arg;
        xread_options.key_count = 1;
        xread_options.block = xreadgroup_options.block && xreadgroup_options.new_entries;
    }
    if (kind == Kind::Xread || kind == Kind::Xreadgroup) {
        key_hints.first = xread_options.first_key;
        key_hints.count = xread_options.key_count;
    }
    const bool atomic_apply =
        kind == Kind::Script || ((atomic_enabled || script_guard) &&
                                 is_atomic_apply_kind(kind, sort_options.store, geo_route.store));
    // It looks before it takes, so it is a unit whatever `atomic` says (txn_pop.inc).
    const bool atomic_pop = is_atomic_pop_kind(kind);
    const bool atomic_group = atomic_write || atomic_apply || atomic_pop;
    const bool atomic_direct = atomic_apply && kind == Kind::Rename;

    bool copy_replace = false, from_left = false, to_left = false;
    if (kind == Kind::Copy && !children_copy(server, op, copy_replace))
        return ScatterPrepare::Error;
    if (kind == Kind::Lmove) {
        if (!children_lmove(op, from_left, to_left)) return ScatterPrepare::Error;
    } else if (kind == Kind::Rpoplpush) {
        from_left = false;
        to_left = true;
    }

    XshardKeyPlan classified_keys;
    if (!cached && !classify_keys(op, kind, key_hints, classified_keys)) {
        reply_err(op.sink(), "ERR internal cross-shard key classification error");
        return ScatterPrepare::Error;
    }
    const uint32_t key_count = cached ? cached->keys : key_count_for(classified_keys);
    const bool reusable = head && reusable_routes(kind);
    pool.bind(server, owner_io);
    ScatterArenaPool::Scratch temporary;
    auto& scratch = reusable ? head->scratch : temporary;
    auto* routes = cached
                       ? cached->routes()
                       : static_cast<RouteKey*>(scratch.take(pool, sizeof(RouteKey) * key_count));
    if (key_count && !routes) {
        set_oom(op);
        return ScatterPrepare::Error;
    }
    if (!cached) {
        // Only the top-level head can borrow this attempt's descriptor.
        // The simple reusable shapes use the same ordered key spans in both walks.
        const uint64_t* staged = reusable && origin_client
                                     ? origin_client->rob().staged_keyset_hashes(key_count)
                                     : nullptr;
        for (uint32_t i = 0; i < key_count; i++) {
            const uint32_t arg = key_arg_for(classified_keys, i);
            const uint64_t hash = staged ? staged[i] : FlatStore::hash_key(op.arg(arg));
            new (&routes[i]) RouteKey{hash, arg, server.router().shard_of(hash)};
        }
    }

    // SET cost receipts do not cover an MSET vote or rollback. Let
    // each owner materialize its group after choosing the actual layout.
    // Every explicit key, including a STORE destination, must agree before taking localfast.
    if (key_count) {
        bool same_owner = cached ? cached->groups == 1 : true;
        if (!cached)
            for (uint32_t i = 1; i < key_count; i++)
                same_owner &= routes[i].shard == routes[0].shard;
        // Common same-owner commands retain localfast. If an atomic window touches one of their
        // keys, the owner resolves it through the short pending-entry list and clones only writes.
        const bool xread_kind = kind == Kind::Xread || kind == Kind::Xreadgroup;
        const bool xread_local = xread_kind && key_count == 1 && !xread_options.block;
        // A SORT that dereferences BY/GET patterns must NOT take localfast. Its derived keys are
        // read on shards the routed group never named, and the read cut and originating connection
        // are per-store: only the scatter path carries both (state.snapshot / state.origin_conn_id)
        // to bind on those shards. Without them a weight key written by this very connection reads
        // as absent -- which is what the differ caught, on whichever boot placed the weight keys
        // off the source's shard.
        const bool sort_deref_group = kind == Kind::Sort && sort_options.deref;
#if TOMO_STRICT_BUILD
        // MKOPT: a lean strict reader keeps its scatter state even on one shard (one group, one
        // owner step, no round 2): its hold, attempt count and fallback live there.
        if (order::strict_lean_request) same_owner = false;
#endif
        const bool localfast =
            same_owner && !force_atomic && !sort_deref_group && kind != Kind::Pfcount &&
            kind != Kind::Pfmerge && !op.cmd_name().eq_icase("move") &&
            (!(op.spec->flags & CmdFlags::Blocking) || xread_local) && (!xread_kind || xread_local);
#if !TOMO_STRICT_BUILD
        if (head && origin_client && !force_atomic && key_count > 1 &&
            !(op.spec->flags & CmdFlags::Write)) {
            if (localfast || !is_two_hop(kind)) {
                if (own_writes_open(server, pool, *origin_client, op, key_count,
                                    [&](uint32_t i) { return routes[i].hash; })) {
                    head->prefix = true;
                    return ScatterPrepare::Backpressure;
                }
            }
        }
#endif
        if (localfast) {
            // It makes versions like a group does, and waits like one (ExLoop::version_room).
            if (__builtin_expect(atomic_group && atomic_write && server.version_rooms_full(),
                                 false))
                return ScatterPrepare::Backpressure;
            op.shard = routes[0].shard;
            op.hash = routes[0].hash;
            op.mark_local_xshard();
            if (atomic_group) server.thread(owner_io).note_atomic_localfast();
            return ScatterPrepare::NotScatter;
        }
    }

    uint32_t phase1_first =
        (is_store_setop(kind) || is_store_zsetop(kind) || (is_geo_kind(kind) && geo_route.store) ||
         kind == Kind::Bitop || kind == Kind::Zrangestore ||
         (kind == Kind::Sort && sort_options.store))
            ? 1u
            : 0u;
    ShardGrouping grouping;
    uint32_t group_cap = 0;
    bool by_worker = dispatch.by_worker && !force_atomic && cuts_by_worker(kind);
    // The first attempt of a pop claims only what it finds empty. (The empty keys are noted in one word.)
    const bool pop_light = atomic_pop && !force_atomic && key_count <= 64;
    bool pop_alone = false;
    if (kind == Kind::AllShards || kind == Kind::DebugReload || kind == Kind::DebugLoadAof ||
        kind == Kind::DebugBorrowCount || kind == Kind::DbsizeExact || kind == Kind::Keys ||
        kind == Kind::RandomKey || kind == Kind::DatabaseInfo || kind == Kind::Swapdb) {
        group_cap = kind == Kind::RandomKey && !force_atomic ? 1 : server.nshards();
    } else {
        for (uint32_t i = phase1_first; i < key_count; ++i) {
            const auto sid = routes[i].shard;
            if (!grouping.add(sid)) continue;
            if (reusable && !cached) head->first[group_cap] = i;
            ++group_cap;
        }
        if (reusable) {
            head->routes = routes;
            head->kind = kind;
            head->keys = key_count;
            head->groups = group_cap;
        }
#if !TOMO_STRICT_BUILD
        // These do not say which keys they read. So the older commands of the connection have to be over (a
        // SORT waits for that at ScatterDispatch::barrier), and any MSET among them has to be covered.
        if (head && origin_client &&
            (kind == Kind::Keys ||
             (kind == Kind::Sort && sort_options.deref && !sort_options.store))) {
            if (kind == Kind::Keys && origin_client->rob().in_flight()) {
                head->prefix = true;
                return ScatterPrepare::Backpressure;
            }
            pool.raise_cut(server, op, server.atomic_commit_drawn());
        }
#endif
        // A parsed head can use preflight to avoid building a group on a full lane.
        if (reusable) {
            const uint32_t* first = cached ? cached->first() : head->first;
            auto& room = head->room;
            auto& producer = server.thread(owner_io);
            if (by_worker) {
                // One slot per physical lane, including self. After a shortage
                // finish the census so the wait still names every destination.
                for (uint32_t g = 0; g < group_cap; ++g) {
                    const uint32_t tid = server.worker_of_shard(routes[first[g]].shard);
                    if (room.first(tid) && !room.full &&
                        !producer.fresh_task_slots(server.thread(tid)))
                        room.full = true;
                }
                if (room.full) {
                    auto& refused = producer.task_line().refused;
                    for (uint32_t t = 0; t < server.nthreads(); ++t) refused.set(t, room.named(t));
                    return ScatterPrepare::Backpressure;
                }
            } else {
                uint32_t demand[kMaxThreads] = {};
                for (uint32_t g = 0; g < group_cap; ++g) {
                    const uint32_t tid = server.worker_of_shard(routes[first[g]].shard);
                    ++demand[tid];
                    if (!room.full && producer.fresh_task_slots(server.thread(tid)) < demand[tid])
                        room.full = true;
                }
                if (room.full) {
                    producer.task_line().refused.assign(demand, server.nthreads());
                    return ScatterPrepare::Backpressure;
                }
            }
        }
    }
    if (pop_light) {
        // A pop begins where the last one of its connection found something (txn_pop.inc). The first key: its owner
        // looks alone, and nobody else is asked if it is there. A later one of two owners: the second one can take in
        // its visit, if it comes after the first. Otherwise all of them look at once.
        const Client* asker = origin_client ? origin_client : blocking_asker(op.blocking_state());
        const auto from = asker ? asker->pop_from() : Client::PopFrom::First;
        pop_alone =
            from == Client::PopFrom::First || (from == Client::PopFrom::Later && group_cap == 2);
    }
    if (head) head->requested = group_cap;
    // The source wave names only one explicit key, but a derived-key gather can touch every shard.
    // Reserve the dense group table now; the request/order vectors themselves are built later in
    // the SORT-only arena sidecar once the source elements are known.
    if (kind == Kind::Sort && sort_options.deref) group_cap = server.nshards();
    // A CROSS-SHARD READ CARRIES A CUT WHETHER OR NOT A GROUP HAPPENS TO BE IN FLIGHT RIGHT NOW.
    // `tracking` is a sample of atomic_activity_, and EXEC is what writes that word: EXEC
    // force-admits (multi.inc:948) even at --atomic 0, so the word reads zero in every gap between
    // transactions. A read prepared in such a gap left state->snapshot at UINT64_MAX, which makes
    // ReadEpochGuard (below) leave the owner unbound, and every fragment then answers "newest
    // committed at the instant this fragment runs". A transaction publishing its one ticket
    // (multi.inc:1352) while the fan-out is in flight is therefore seen by the fragments that
    // execute after it and missed by those that executed before -- one MGET, two transactions.
    // Contention does not cause that; it only widens the fan-out from microseconds to milliseconds,
    // which is why a quiet gate never caught it.
    // Scoped exactly to the commands that can straddle: a read whose fragments run on more than one
    // owner. A single-owner scatter resolves in one task and cannot straddle anything, and a write
    // group keeps the old gate because at --atomic 0 it is not a group and promises concurrent
    // readers nothing that a cut would buy.
    // (An XREAD over several streams of one shard may wait, and is looked at for its clients like one of many.)
    const bool read_fanout = (group_cap > 1 || (kind == Kind::Xread && key_count > 1)) &&
                             !(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite));
    // A dereferencing SORT is a fan-out READ even when STORE also makes the command a write. It must
    // carry one cut at atomic mode 0 as well. A forced child inside EXEC borrows the transaction's
    // registered cut later and therefore must not register its private scatter pool here.
    const bool sort_deref_snapshot = !force_atomic && kind == Kind::Sort && sort_options.deref;
    // Atomic-OFF MSETNX is a conditional writer, like execute_cross_part's EXEC variant:
    // probe the latest committed values, not a read snapshot. The safe watermark can trail a
    // completed FLUSHALL's origin-less tombstones while commit publications overlap. A cut
    // below those tombstones resurrects the preceding EXEC's values and incorrectly answers 0.
    // Keeping UINT64_MAX also gives phase two's plain-version preparation the latest base.
    // Doomable groups protect newest-committed reads with owner-local intents.
    const bool latest_msetnx = kind == Kind::Msetnx && !atomic_write;
    if (claim_first_enabled) {
        // Only multi-shard candidates reach here. Guaranteed read-only calls neither
        // consult nor populate the path hint table.
        claim_first_enabled = (op.spec->flags & CmdFlags::Write) && script_metadata.can_write;
#ifdef TOMO_CLAIMFIRST_RO_NEGATIVE_CONTROL
        claim_first_enabled = true;
#endif
        if (claim_first_enabled) {
            if (function_is_fcall(op))
                hint_identity = FlatStore::hash_key(op.arg(1));
            else if (op.cmd_name().eq_icase("evalsha"))
                hint_identity = script_hint_identity(op.arg(1));
            else
                hint_identity = script_hint_identity(Slice(script_metadata.eval_digest, 16));
        }
    }
#ifdef TOMO_CLAIMFIRST_IDENTITY_NEGATIVE_CONTROL
    // Falsifier: remove the shared EVAL/EVALSHA identity at dispatch.
    if (op.cmd_name().eq_icase("evalsha")) hint_identity ^= 1;
#endif
    const bool claim_first =
        claim_first_enabled &&
#if TOMO_STRICT_BUILD
        true;  // a writing script never leaves a certification bracket open across waves.
#else
        !script_readonly_hint(server, owner_io, hint_identity);
#endif
#if TOMO_STRICT_BUILD
    // MKOPT item 3: an optimistic lean attempt reads each key at its owner's current M and copies
    // every value at collect time, so it holds no per-IO cut slot (only the claim fallback does).
    const bool strict_lean = order::strict_lean_request &&
                             (kind == Kind::Mget || kind == Kind::Exists || kind == Kind::Touch) &&
                             !force_atomic;
#endif
    // A child of EXEC (force_atomic) takes no cut of its own. It reads by its unit's: the
    // registered or collected cut of an EXEC that only reads, the newest committed values under
    // the claims of one that writes. A cut of its own would be older than those claims, and nobody
    // could give it back: the child lives as long as its EXEC, the EXEC lives until its versions
    // are cleaned up, and the cleanup waits for every registered cut.
    const bool needs_snapshot =
        !claim_first &&
#if TOMO_STRICT_BUILD
        !strict_lean &&
#endif
        (kind == Kind::Script || sort_deref_snapshot ||
         (!force_atomic && kind == Kind::RandomKey) ||
#if TOMO_STRICT_BUILD
         (!force_atomic && kind == Kind::Pfcount) ||
#endif
         (!force_atomic && !atomic_pop && (tracking || read_fanout) &&
          (key_count || kind == Kind::Keys || kind == Kind::DbsizeExact) &&
          !(atomic_write && (kind == Kind::Mset || kind == Kind::Del || kind == Kind::Unlink)) &&
          !latest_msetnx));
#if TOMO_STRICT_BUILD
    // STRICT14 LEANWIN: a lean reader takes an admission-only slot exactly where the default
    // engine's reader of the same frame registers its cut: needs_snapshot above without the lean
    // exclusion (for MGET/EXISTS/TOUCH: no claim-first, no force, tracking or a fan-out, keys).
    // WIN19: only a reader with at least order::kLeanWindowMinKeys keys; a narrower one bypasses
    // the window (no slot, no window test, no cut FIFO) as before strict14, and its claim
    // fallback, holding no slot to inherit, passes the window test (multi_dispatch_attempt).
    const bool lean_window = strict_lean && !claim_first && !force_atomic &&
                             (tracking || read_fanout) &&
#if defined(TOMO_STRICT14_NC_LEANWIN_NO_BYPASS)
                             // Negative-control image only: every lean reader takes a slot.
                             key_count != 0;
#else
                             key_count >= order::kLeanWindowMinKeys;
#endif
#endif
    // A command that the dispatcher starts only when nothing else of its connection is in flight
    // (io_loop.h, scatter_dispatch.barrier): a group that takes claims, which is every atomic one
    // but a blind MSET, and a two-hop command. Built while something was in flight it got its
    // room in the window, its arena and its attempt, and was thrown away again, on every visit of
    // the connection until that was quiet: 200 times for one DEL behind a pipeline. It waits
    // here, before it takes anything, as a claimed MSET and a claim-first script do below.
    // A command over all shards has opened its boundary by now and keeps the old way.
    if constexpr (!ScriptOnly) {
        const bool starts_alone =
            !all_shards && !force_atomic &&
            ((is_two_hop(kind) && !atomic_write && !atomic_direct) ||
             (atomic_group && (atomic_apply || (atomic_write && kind != Kind::Mset))));
        if (starts_alone && origin_client && origin_client->rob().in_flight() != 0) {
            if (head) head->prefix = true;
            return ScatterPrepare::Backpressure;
        }
    }
    // A cross-shard script never refuses. It waits for one of four optimistic slots
    // on its IO (per-IO FIFO, frame left unconsumed) instead of the old BUSY, and jumps over
    // snapshot_window (its own slots bound it). The slot is counted in txn_group_prepare,
    // after the last exit that could still refuse it.
    if constexpr (ScriptOnly) {
        if (!script_window_admissible(server, owner_io, origin_client,
                                      force_atomic || claim_first)) {
            if (head && origin_client->rob().in_flight()) head->prefix = true;
            return ScatterPrepare::Backpressure;
        }
    } else if (needs_snapshot &&
               (server.multi_retry_lane(owner_io).cut_waiting ||
                ((atomic_mode & ~Server::kAtomicEnabledBit) && !pool.can_register_snapshot())) &&
               !cut_window_admits(server, pool, owner_io, origin_client, op)) {
        return ScatterPrepare::Backpressure;
    }
#if TOMO_STRICT_BUILD
    // STRICT14 LEANWIN: the same window, the same test and the same FIFO as the branch above
    // (can_register_snapshot counts this IO's cuts AND its lean slots; a refused frame joins the
    // per-IO cut FIFO and is admitted oldest first, cut_window_admits). No cut is registered.
    else if (lean_window &&
             (server.multi_retry_lane(owner_io).cut_waiting ||
              ((atomic_mode & ~Server::kAtomicEnabledBit) && !pool.can_register_snapshot())) &&
             !cut_window_admits(server, pool, owner_io, origin_client, op)) {
        return ScatterPrepare::Backpressure;
    }
#endif
    // DEL/UNLINK need the same age and retry barrier as MSETNX. Only MSET is
    // blind and can skip placement unless a refused unit listed a key.
    const bool claimed_mset = atomic_write && !force_atomic && kind == Kind::Mset &&
                              server.txn_units_refused() && origin_client &&
                              txn_keys_refused(server, routes, key_count);
    by_worker = by_worker && !claimed_mset && (kind != Kind::Msetnx || atomic_write);
    if ((claim_first || claimed_mset) && origin_client->rob().in_flight() != 0) {
        if (head) head->prefix = true;
        return ScatterPrepare::Backpressure;
    }
#if !TOMO_STRICT_BUILD
    // An open batch has room for every group of this connection, even one
    // whose first part must park behind an older write. Its other parts would
    // install versions that cannot be decided until the parked part runs.
    // Wait at the head instead, before taking any room or publishing a part.
    // Claimed writes already start alone. A child uses its parent's window.
    if (head && atomic_write && !force_atomic && origin_client &&
        origin_client->has_atomic_group_io() &&
        own_writes_open<false>(server, pool, *origin_client, op, key_count,
                               [&](uint32_t i) { return routes[i].hash; })) {
        head->prefix = true;
        return ScatterPrepare::Backpressure;
    }
#endif
    bool admitted = false;
    uint64_t admission_generation = 0;
#if TOMO_STRICT_BUILD
    // STRICT7STARVE: at most kLeanGroupsPerConnection admitted groups per connection; the frame
    // waits unconsumed until one of its connection's groups retires (script_window_resume).
    if (atomic_group && !force_atomic && strict_lean_group_cap(origin_client)) {
        return ScatterPrepare::Backpressure;
    }
#endif
    // Only a parsed, key-directed scatter. Local replies have left above, EXEC owns its
    // children and a blocked command takes no room while waiting. PFCOUNT is Readonly even
    // though the single-key form updates its cache. A dereferencing SORT can read many
    // shards with only one explicit key and is a write only with STORE.
#if TOMO_STRICT_BUILD
    constexpr bool window_read = false;
#else
    const bool window_read = head && !atomic_group && key_count && group_cap > 1 &&
                             !xread_options.block &&
                             ((op.spec->flags & CmdFlags::Readonly) ||
                              (sort_deref_snapshot && !sort_options.store));
#endif
    if (!force_atomic && (atomic_group || window_read)) {
        const bool force = kind == Kind::Script || script_guard || atomic_pop;
        if (!server.atomic_try_admit(owner_io, admission_generation, key_count, force, window_read))
            return dispatch.refused_admission(force, window_read);
        admitted = true;
    }
#if TOMO_STRICT_BUILD
    const size_t ordinary_bytes =
        arena_layout_bytes(kind, key_count, group_cap, server.nshards(), atomic_write, atomic_apply,
                           server.nthreads(), sort_options.deref);
    size_t bytes = ordinary_bytes;
    if (strict_lean && bytes != std::numeric_limits<size_t>::max()) {
        // MKOPT: the lean state and its per-key and per-group observations follow every
        // ordinary array (carved in this order below, after init_arena_arrays).
        carve_size<StrictLeanState>(bytes, 1);
        carve_size<order::LeanKey>(bytes, key_count);
        carve_size<order::LeanGroup>(bytes, group_cap);
        // MKOPT3: the direct shard -> dense group map (group_for in O(1); atomic groups have it).
        carve_size<uint16_t>(bytes, server.nshards());
    }
#else
    size_t bytes = arena_layout_bytes(kind, key_count, group_cap, server.nshards(), atomic_write,
                                      atomic_apply, server.nthreads(), sort_options.deref);
#endif
    // The cell array grows down from the end of the physical class. Account
    // for its whole lines before considering an optional map or spare bytes.
    // So is the room for values, as far as the last ones tell how much they need.
    size_t arrays_end = bytes;
    const uint32_t value_lines = kind == Kind::Mget ? pool.value_lines(key_count) : 0;
    if (kind == Kind::Mget && bytes <= UINT32_MAX)
        bytes += (size_t(group_cap) + grouping.extra_lines + size_t(key_count) * value_lines) * 64;
    if (bytes == std::numeric_limits<size_t>::max() || bytes > UINT32_MAX) {
        if (admitted) server.atomic_retire_group(owner_io, admission_generation, false);
        set_oom(op);
        return ScatterPrepare::Error;
    }
    void* memory = pool.acquire(bytes);
    if (!memory) {
        if (admitted) server.atomic_retire_group(owner_io, admission_generation, false);
        set_oom(op);
        return ScatterPrepare::Error;
    }
    auto* state = new (memory) ScatterState;
    state->kind = kind;
    state->runtime_loading = loading_guard.active;
    loading_guard.active = false;
    state->atomic_write = atomic_write;
    state->atomic_apply = atomic_apply;
    state->atomic_pop = atomic_pop;
    state->atomic_group = atomic_group;
#if TOMO_STRICT_BUILD
    // Strict readers have their own cut window. Keep counting those in a group visit.
    if (auto& io = server.thread(owner_io);
        !atomic_group && io.atomic_admission_state().visit == atomic_window::Visit::Open &&
        !force_atomic)
        io.note_window_entry(key_count, false);
#endif
    state->atomic_direct = atomic_direct;
    state->check_dispatch = atomic_direct;
    if (__builtin_expect(atomic_direct, false))
        state->debug_direct_defer = server.debug_atomic_direct_defer();
    state->phase = atomic_direct ? 2 : 1;
    state->script_phase = kind == Kind::Script ? ScriptPhase::Pin : ScriptPhase::None;
    state->two_hop = is_two_hop(kind) && !atomic_write && !atomic_direct;
    state->barrier = state->two_hop || all_shards;
    state->admitted = admitted;
    state->server = &server;
    // Opened only once state->server is set, so "apply_open is true" always implies xshard_destroy
    // can close it. The two failure arms above return before any ScatterState exists at all, so
    // the window can never be opened on a group with nothing to close it.

    state->pooled = true;
    state->arena_generation = pool.generation_;
    state->owner_io = owner_io;
    state->owner_slots = server.nthreads();
    state->admission_generation = admission_generation;
    state->origin_conn_id = origin_conn_id;
    state->script_coordinator_shard = kind == Kind::Script && key_count ? routes[0].shard : -1;
    // One wall-clock read per cross-shard group, taken here because this is the point the
    // connection's program order already uses for the commit cut a few lines below. Every owner of
    // this group then answers deadlines against this one instant, which is what the reference does
    // for a multi-key read (redis pins server.mstime for the whole command). Owners keep what it
    // still sees until the group completes. MSET replaces every key whatever its deadline, so it has no
    // instant: a value that it reports as expired is gone by the clock of the owner's next command, too.
    // Nor has a pop: it looks at a key in the step in which it takes, so it judges by the owner's clock.
    state->now_cut_ms =
        kind == Kind::Mset || atomic_pop ? 0 : expiry_instant_open(*state, owner_io);
    state->arena_bytes = static_cast<uint32_t>(bytes);
    state->arena_charged =
        command_client_arena(origin_conn_id, origin_client, arena_charge(*state), true);
    state->key_count = key_count;
    state->group_cap = group_cap;
    state->shard_slots = (atomic_write || atomic_apply) ? server.nshards() : 0;
    state->phase1_first = phase1_first;
    state->copy_replace = copy_replace;
    state->from_left = from_left;
    state->to_left = to_left;
    state->pop_edge = pop.edge;
    state->pop_count = pop.count;
    state->pop_reply_shape = pop.shape;
    state->xread_count = xread_options.count;
    state->xread_first_key = xread_options.first_key;
    state->xread_first_id = xread_options.first_id;
    state->sinter_limit = sinter_limit;
    state->zset_limit = zset_limit;
    state->zset_aggregate = zset_aggregate;
    state->zset_withscores = zset_withscores;
    state->zset_weights = std::move(zset_weights);
    state->geo_store = geo_route.store;
    state->geo_store_distance = geo_route.store_distance;
    state->geo_source_arg = geo_route.source_arg;
    state->geo_destination_arg = geo_route.destination_arg;
    state->lcs_options = lcs_options;
    state->range_options = range_options;
    state->range_spec = range_spec;
    state->sort_options = sort_options;
    if constexpr (!ScriptOnly) {
        state->reload_plan = std::move(reload_plan);
        state->aof_reload_base = std::move(aof_reload_base);
        state->aof_reload_increments = std::move(aof_reload_increments);
    }
    // MSET is blind. Atomic DEL/UNLINK resolve existence under write claims
    // on the owner and do not register a dispatch cut.
    // A read that IO already stamped reuses that exact cut, so a plain read and a multi-key read
    // prepared back to back on one connection cannot disagree about which of them is older.
    // Parsing takes kind by address. Freeze the remaining setup's value here
    // so GCC does not keep spilling that parser local across state setup;
    // ordinary MGET preparation stays within PRE's executed instruction count.
    const Kind prepared_kind = kind;
    if (needs_snapshot) {
        state->snapshot =
            op.has_read_cut() ? op.read_cut(server.atomic_snapshot()) : server.atomic_snapshot();
        // Vacuous-validation guard: this counts exactly the reads the old `tracking` gate sent out
        // cut-less. A regression for the fan-out defect that never moves it never armed the window.
        if (!tracking) server.note_atomic_fanout_cut();
        // Instrumentation, once per multi-key command and never on the GET/SET path: the visible
        // watermark trailing the drawn sequence is the publication guard actively excluding an
        // undecided ticket from this read's cut. A battery that never sees this counter move never
        // entered the window it claims to close.
        if (__builtin_expect(server.atomic_snapshot() < server.atomic_commit_drawn(), false))
            server.note_atomic_commit_hold();
    }
    if (prepared_kind == Kind::Sintercard) {
        state->set_first = 0;
        state->set_count = sinter_count;
    } else if (is_store_setop(prepared_kind)) {
        state->set_first = 1;
        state->set_count = key_count - 1;
    } else if (is_plain_setop(prepared_kind)) {
        state->set_first = 0;
        state->set_count = key_count;
    } else if (is_store_zsetop(prepared_kind)) {
        state->set_first = 1;
        state->set_count = zset_count;
    } else if (is_plain_zsetop(prepared_kind) || prepared_kind == Kind::Zintercard) {
        state->set_first = 0;
        state->set_count = zset_count;
    }
    init_arena_arrays(*state);
    if (__builtin_expect(admitted && atomic_group, false) &&
        !try_apply_open(server, owner_io, state->apply_open)) {
        xshard_abandon_unpublished(state, pool, owner_io);
        return ScatterPrepare::Backpressure;
    }
#if TOMO_STRICT_BUILD
    if (strict_lean) {
        char* base = reinterpret_cast<char*>(state);
        size_t off = ordinary_bytes;
        auto* lean = new (carve_at<StrictLeanState>(base, off, 1)) StrictLeanState;
        lean->keys = carve_at<order::LeanKey>(base, off, key_count);
        lean->groups = carve_at<order::LeanGroup>(base, off, group_cap);
        for (uint32_t i = 0; i < key_count; i++) new (&lean->keys[i]) order::LeanKey;
        for (uint32_t i = 0; i < group_cap; i++) new (&lean->groups[i]) order::LeanGroup;
        // MKOPT3: filled by build_initial_groups (it fills shard_groups whenever it exists).
        state->shard_slots = server.nshards();
        state->shard_groups = carve_at<uint16_t>(base, off, state->shard_slots);
        if (state->shard_groups) std::fill_n(state->shard_groups, state->shard_slots, UINT16_MAX);
        // The parse pass stamped the keys' namespaces with this map: a database boundary cannot
        // publish a new one before this IO acknowledges the pass's tail.
        lean->map_epoch = DatabaseMap::Read(server.databases()).epoch();
        state->strict_lean = lean;
    }
#endif
    // The arena pool rounds to a power of two. Let ordinary MGET use
    // otherwise unused tail bytes for the same shard map as a lean read.
    // Keep the requested size, charged class and no-space fallback intact.
    // Each unsuccessful probe now reads another owner's whole line.
    // Compare those probes with the lines needed to initialize the map.
    if (kind == Kind::Mget && !state->shard_groups &&
        uint64_t(group_cap) * (group_cap - 1) / 2 >
            (server.nshards() * sizeof(uint16_t) + 63) / 64) {
        size_t end = bytes;
        carve_size<uint16_t>(end, server.nshards());
        if (end <= std::bit_ceil(size_t(bytes))) {
            auto* base = reinterpret_cast<char*>(state);
            state->shard_slots = server.nshards();
            state->shard_groups = carve_at<uint16_t>(base, arrays_end, state->shard_slots);
            std::fill_n(state->shard_groups, state->shard_slots, UINT16_MAX);
        }
    }
    for (uint32_t i = 0; i < key_count; i++)
        state->keys[i] = KeyRef{routes[i].hash, routes[i].arg, routes[i].shard};

    if (prepared_kind == Kind::Keys && !force_atomic && state->snapshot != UINT64_MAX)
        state->shard_scoped = server.shard_floors().track(owner_io);
    if (state->snapshot != UINT64_MAX && !pool.register_snapshot(server, state, owner_io)) {
        set_oom(op);
        xshard_abandon_unpublished(state, pool, owner_io);
        return ScatterPrepare::Error;
    }
#if TOMO_STRICT_BUILD
    // STRICT14 LEANWIN: where the cut would be registered, the lean reader takes its admission-only
    // slot (no snapshot, no floor). Every exit that destroys the state returns it (xshard_destroy).
    if (lean_window && !pool.lean_slot_take(state)) {
        set_oom(op);
        xshard_abandon_unpublished(state, pool, owner_io);
        return ScatterPrepare::Error;
    }
#endif

    if (prepared_kind == Kind::AllShards || prepared_kind == Kind::DebugReload ||
        prepared_kind == Kind::DebugLoadAof || prepared_kind == Kind::DebugBorrowCount ||
        prepared_kind == Kind::DbsizeExact || prepared_kind == Kind::Keys ||
        prepared_kind == Kind::RandomKey || prepared_kind == Kind::DatabaseInfo ||
        prepared_kind == Kind::Swapdb) {
        if (prepared_kind == Kind::RandomKey && !force_atomic) randomkey_begin(*state, op);
#if TOMO_STRICT_BUILD
        else if (prepared_kind == Kind::RandomKey && order::strict_random_probe_shard >= 0 &&
                 static_cast<uint32_t>(order::strict_random_probe_shard) < server.nshards()) {
            // BUGS15: a standalone strict RANDOMKEY's optimistic attempt probes one owner.
            state->nsub = 1;
            state->groups[0].shard = order::strict_random_probe_shard;
            state->strict_random_probe = true;
        }
#endif
        else {
            state->nsub = server.nshards();
            for (uint32_t sid = 0; sid < state->nsub; sid++) {
                state->groups[sid].shard = sid;
                if (state->shard_groups) state->shard_groups[sid] = static_cast<uint16_t>(sid);
            }
        }
    } else if (pop_alone) {
        uint32_t lead = 0;
        for (uint32_t i = 0; i < key_count; ++i)
            if (routes[i].shard == routes[0].shard) state->hop2[lead++] = i;
        build_groups(*state, state->hop2, lead);
    } else {
        build_initial_groups(*state, grouping, by_worker);
        if (kind == Kind::Mget) {
            init_mget_cells(*state, arrays_end, group_cap + grouping.extra_lines,
                            std::max(1u, value_lines));
            state->mget.cache = pool.warm_;
            if (state->mget.cache) ++state->mget.cache->refs;
        }
    }
    arm_debug_off_hop_delay(*state, op);
    // Only the deliberately non-atomic conditional controls arm this window. Atomic-ON movers use
    // destination reservation/revalidation and must retain their unmodified scheduling semantics.
    if (__builtin_expect(
            state->nsub > 1 && !state->atomic_apply &&
                (prepared_kind == Kind::Renamenx || (prepared_kind == Kind::Copy && !copy_replace)),
            false)) {
        const uint64_t conditional_deadline = server.debug_atomic_conditional_deadline();
        if (__builtin_expect(conditional_deadline != 0, false) && now_ns() < conditional_deadline)
            state->arm_delay(state->debug_conditional_deadline, conditional_deadline);
    }
    // TEST HOOK arming, after the groups exist so a lead shard can be named. Only cross-shard READS
    // arm it: they are the commands whose fragments each answer at their own moment.
    if (__builtin_expect(state->nsub > 1, false) && prepared_kind != Kind::DatabaseInfo &&
        prepared_kind != Kind::DebugBorrowCount &&
        !(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))) {
        const uint32_t fanout_defer = server.debug_atomic_fanout_defer();
        if (__builtin_expect(fanout_defer != 0, false)) {
            state->debug_fanout_lead = state->groups[0].shard;
            state->arm_delay(state->debug_fanout_deadline,
                             now_ns() + static_cast<uint64_t>(fanout_defer) * 1000ull);
        }
    }
    // TEST HOOK arming for the cross-owner script GATHER wave. A script is a Write row, so it can
    // never reach the read-only arm above; it gets its own deadline, consumed in the Read phase.
    if (__builtin_expect(prepared_kind == Kind::Script, false)) {
        const uint32_t stage_defer = server.debug_script_stage_defer();
        if (__builtin_expect(stage_defer != 0, false)) state->debug_script_defer_us = stage_defer;
    }
    state->pending.store(initialize_owner_completion(*state), std::memory_order_relaxed);
    if (atomic_write && (prepared_kind == Kind::Del || prepared_kind == Kind::Unlink)) {
        // Each shard owns a stable range in key_order. Keep the original KeyRef
        // and status arrays indexed by argument (duplicate statuses stay zero).
        // Claims, exchanges, post-images and retirement share the shorter range.
        try {
            for (uint32_t i = 0; i < state->nsub; ++i) {
                auto& group = state->groups[i];
                group.count =
                    first_key_positions(state->key_order + group.begin, group.count,
                                        [&](uint32_t pos) { return op.arg(state->keys[pos].arg); });
            }
        } catch (const std::bad_alloc&) {
            xshard_abandon_unpublished(state, pool, owner_io);
            set_oom(op);
            return ScatterPrepare::Error;
        }
    }
#if TOMO_STRICT_BUILD
    if (prepared_kind == Kind::Script) {
        state->strict_script_reads.reset(new (std::nothrow) order::ReadCollect[server.nshards()]);
        if (!state->strict_script_reads) {
            xshard_abandon_unpublished(state, pool, owner_io);
            set_oom(op);
            return ScatterPrepare::Error;
        }
    }
#endif
    // Keep the existing group-only arm off ordinary preparation's fallthrough.
    // The attempt and AOF setup share this predicate; ordinary scatters never
    // inspect the attempt's ownership bit or pointer here.
    if (__builtin_expect(state->atomic_group && !force_atomic, false) &&
        (((state->atomic_apply || atomic_pop || (atomic_write && kind != Kind::Mset) ||
           claimed_mset) &&
          !claim_first && !txn_group_prepare(*state, server, owner_io, &pool, &op)) ||
         ((state->atomic_write || state->atomic_direct) && !aof_prepare_scatter_group(*state)))) {
        xshard_abandon_unpublished(state, pool, owner_io);
        set_oom(op);
        return ScatterPrepare::Error;
    }
    if (pop_light) {
        state->group_attempt()->pop_light = true;
        state->group_attempt()->pop_alone = pop_alone;
    }
    if (claim_first_enabled) {
        state->script_hint_identity = hint_identity;
        state->script_hint_live = true;
    }
    if (claim_first) {
        if (!script_group_prepare(*state, server, owner_io, op)) {
            xshard_abandon_unpublished(state, pool, owner_io);
            set_oom(op);
            return ScatterPrepare::Error;
        }
        auto& attempt = *state->group_attempt();
        attempt.age_ns = now_ns();
        attempt.age_io = owner_io;
        attempt.age_seq = ++server.multi_retry_lane(owner_io).age_seq;
        state->script_cut = UINT64_MAX;
        state->script_phase = ScriptPhase::Place;
        state->script_claim_first = true;
        server.script_claim_first_lane(owner_io).starts.fetch_add(1, std::memory_order_relaxed);
    } else if (claim_first_enabled) {
        server.script_claim_first_lane(owner_io).readonly_uses.fetch_add(1,
                                                                         std::memory_order_relaxed);
    }
    dispatch.state = state;
    dispatch.nshards = state->units ? state->units : state->nsub;
    dispatch.barrier = state->barrier;
    dispatch.atomic_write = state->atomic_group;
    if (prepared_kind == Kind::Swapdb && !server.databases().admit_swap(state)) {
        xshard_abandon_unpublished(state, pool, owner_io);
        dispatch = {};
        return ScatterPrepare::Backpressure;
    }
    return ScatterPrepare::Ready;
}

ScatterPrepare xshard_prepare_head(Server& server, Client& client, Op& op, ScatterArenaPool& pool,
                                   uint32_t io, ScatterDispatch& dispatch, uint32_t consumed,
                                   ScatterRoom& room) {
    HeadAttempt head;
    if (client.has_parked_head()) {
        auto* cached = parked_scatter(client);
        if (cached->command == op.spec->id && cached->ns == op.arg(1).ns &&
            cached->epoch == DispatchEpoch::capture(server, client, io))
            head.cached = cached;
        else
            client.discard_parked_head();
    }
    dispatch.begin_head(head);
    const auto result = xshard_prepare(server, op, pool, io, client.id(), dispatch, false, &client);
    pass_fanout(result == ScatterPrepare::Ready ? dispatch.nshards
                                                : std::max(head.requested, head.groups));
    room = head.room;
    if (result == ScatterPrepare::Backpressure) head.park(server, client, io, op, consumed);
    if (result == ScatterPrepare::Backpressure && head.prefix) return ScatterPrepare::PrefixWait;
    return result;
}

int32_t xshard_dispatch_shard(const ScatterDispatch& dispatch, uint32_t index) {
    if (!dispatch.state) return -1;
    return index < dispatch.state->nsub ? dispatch.state->groups[index].shard : -1;
}

uint32_t xshard_open_unit(Server& server, const Task& task, uint32_t self, uint16_t* shards,
                          bool& moved) {
    ScatterState& state = *task.scatter;
    if (!state.units) return 0;
    ShardGroup& first = *group_for(state, task.shard);
    const uint32_t parts = first.unit.parts;
    if (parts < 2 || first.unit.left) return 0;
    moved = false;
    uint32_t n = 0;
    for (const ShardGroup* part = &first;; part = &state.groups[part->unit.next]) {
        shards[n++] = static_cast<uint16_t>(part->shard);
        moved |= server.worker_of_shard(part->shard) != self;
        if (!part->unit.next) break;
    }
    if (n != parts) std::abort();
    first.unit.left = static_cast<uint16_t>(parts);
    // An open write lets no shard go (ExLoop::owner_quiesced, handoff.h).
    if (!moved || state.atomic_write) return parts;
    // A read can meet that. The part follows its shard to another worker, which cannot count for this
    // one. So each of them ends by itself.
    state.pending.fetch_add(parts - 1, std::memory_order_relaxed);
    for (uint32_t i = 0; i < parts; ++i) {
        const uint16_t index =
            state.shard_groups ? state.shard_groups[shards[i]]
                               : static_cast<uint16_t>(group_for(state, shards[i]) - state.groups);
        state.groups[index].unit = {index, 0, 1, 1};
    }
    return parts;
}

void xshard_parts_done(Server& server, const Task& task, uint32_t self, uint32_t n) {
    ScatterState& state = *task.scatter;
    if (state.atomic_write)
        state.owner_record_refs[server.executor_slot(self)].remaining -= n;
    else
        state.groups[group_for(state, task.shard)->unit.first].unit.left -=
            static_cast<uint16_t>(n);
}

bool xshard_task_names(const Task& task, int32_t shard) {
    if (task.shard == shard) return true;
    if (!task.client || !task.scatter || task.op_id == UINT64_MAX || multi_task_tagged(task) ||
        task.client->rob().at(task.op_id).has_blocking_state())
        return false;
    ScatterState& state = *task.scatter;
    const ShardGroup* part = state.units ? group_for(state, task.shard) : nullptr;
    if (!part || part->unit.left) return false;
    for (uint32_t at = part->unit.next; at; at = part->unit.next) {
        part = &state.groups[at];
        if (part->shard == shard) return true;
    }
    return false;
}

// Cold range routing must not add executed alignment padding to normal fan-out.
#if !TOMO_SINGLE_DATABASE
__attribute__((optimize("align-jumps=1,align-loops=1")))
#endif
ScatterPrepare
xshard_prepare(Server& server, Op& op, ScatterArenaPool& pool, uint32_t owner_io,
               uint64_t origin_conn_id, ScatterDispatch& dispatch, bool force_atomic,
               Client* origin_client) {
    return xshard_prepare_body<false>(server, op, pool, owner_io, origin_conn_id, dispatch,
                                      force_atomic, origin_client);
}

ScatterPrepare xshard_prepare_script(Server& server, Op& op, ScatterArenaPool& pool,
                                     uint32_t owner_io, uint64_t origin_conn_id,
                                     ScatterDispatch& dispatch, bool force_atomic,
                                     Client* origin_client) {
    return xshard_prepare_body<true>(server, op, pool, owner_io, origin_conn_id, dispatch,
                                     force_atomic, origin_client);
}

void xshard_note_write(OpenWrites& open, Server& server, const Client& client, const Op& op) {
    const uint64_t oldest = client.rob().flush_id(), command = client.rob().dispatch_id();
    const auto settle = [&] { server.atomic_commit_reach(open.ticket()); };
    if (const ScatterState* unit = op.scatter_state(); unit && unit->key_count)
        open.add(
            oldest, command, unit->key_count, [&](uint32_t i) { return unit->keys[i].hash; },
            settle);
    else if (!unit && command_point_route(op))
        open.add(oldest, command, 1, [&](uint32_t) { return op.hash; }, settle);
    else if (const XshardKeyPlan keys = unit ? XshardKeyPlan{} : command_keys(op); keys.key_count)
        open.add(
            oldest, command, keys.key_count,
            [&](uint32_t i) { return FlatStore::hash_key(command_key(op, keys, i)); }, settle);
    else
        open.add_unknown(command);  // FLUSHALL, EVAL
}

void xshard_abandon_unpublished(ScatterState* state, ScatterArenaPool& pool, uint32_t owner_io) {
    if (!state) return;
    if (state->kind == Kind::Script) script_window_retire(*state);
    // No task was published, hence no AtomicEntry can name these counts. Clear only the pre-counted
    // phantom pins; ordinary destruction must leave installed-node lifetime accounting untouched.
    clear_unpublished_owner_record_refs(*state);
    xshard_destroy(state, pool, owner_io, nullptr, false);
}

void xshard_destroy(ScatterState* state, ScatterArenaPool& pool, uint32_t owner_io,
                    Client* client, bool ran) {
    if (state && state->server && state->kind == Kind::Swapdb)
        state->server->databases().release_swap(state);
    if (!state) return;
    if (__builtin_expect(atomic_tripwire_enabled(), false)) atomic_tripwire_forget_scope(state);
    if (state->owner_io != owner_io) std::abort();
    if (state->arena_charged)
        command_client_arena(state->origin_conn_id, client, arena_charge(*state), false);
    if (state->snapshot_registered && state->server)
        pool.unregister_snapshot(*state->server, state, state->owner_io);
    expiry_instant_close(*state);
#if TOMO_STRICT_BUILD
    // STRICT14 LEANWIN: a lean reader still holding its slot (abandoned before publication, a
    // closing connection, shutdown, or retired before the IO's refresh saw window_done) returns it.
    if (state->strict_lean) pool.lean_slot_release(state);
#endif
    // Ordinary completions closed this on the owner that installed the last record; this arm is the
    // one that matters for a group torn down BEFORE dispatch (no owner ever sees it).
    if (state->server) state->server->atomic_apply_close(owner_io, state->apply_open);
    if (state->admitted && state->server) {
        state->server->atomic_retire_group(state->owner_io, state->admission_generation, ran);
        state->admitted = false;
    }
    if (TxnGroupAttempt* attempt = state->group_attempt();
        __builtin_expect(attempt != nullptr, false)) {
        // A unit can end without placing every claim (an NX veto, a retry dropped with its
        // connection). Its arena can outlive it on the deferred list; its listing must not.
        attempt->refusal.drop();
        // BUGS15: a FLUSH destroyed while it still holds its admission-barrier count drops it here
        // (this IO's own thread rings the IOs parked behind the barrier).
        if (state->server && attempt->flush_barrier.load(std::memory_order_relaxed) &&
            attempt->flush_barrier.exchange(false, std::memory_order_acq_rel))
            state->server->census_barrier_lower();
    }
    if (state->runtime_loading && state->server) {
        state->server->loading_end();
        state->runtime_loading = false;
    }
    if (state->aof_group && state->aof_group->ticket.load(std::memory_order_acquire) == 0)
        aof_abort_scatter_group(*state);
    if (state->kind == Kind::Mget &&
        (state->mget.cache || state->mget.cells_pending || state->mget.has_spills))
        pool.return_buffers(*state);
    ++pool.retired_;
    ++pool.ended_;
    free_state_contents(*state);
    state->retired = true;
    if (state->record_refs.load(std::memory_order_acquire) != 0 ||
        state->watch_refs.load(std::memory_order_acquire) != 0) {
        pool.defer_destroy(state);
        return;
    }
    free_state_key_anchors(*state);
    pool.destroy_storage(state);
}

bool xshard_is_local(const Op& op) { return op.local_xshard(); }

bool xshard_image_replaced(const Op& op) {
    const ScatterState* state = op.scatter_state();
    return state && (state->kind == Kind::DebugReload || state->kind == Kind::DebugLoadAof) &&
           state->swap_succeeded;
}

void xshard_aof_emit(const Task& task, Shard& shard, Op& op, AofOwnerContext& context) {
    ScatterState& state = *task.scatter;
    if (state.kind == Kind::Flush) {
        flush_aof_emit(state, shard, op);
        return;
    }
    if (state.atomic_pop && !state.multi_child) {
        // It changes one key at one owner, as a single write does, and its record is that of one.
        auto& attempt = *state.group_attempt();
        if (!attempt.pop_done.load(std::memory_order_acquire) || !attempt.pop_changed) return;
        const KeyRef& key = state.keys[state.selected];
        if (key.shard != uint32_t(shard.id()) || std::exchange(attempt.pop_logged, true)) return;
        (void)shard.store().aof().record_post_image(shard.store(), key.hash, op.arg(key.arg),
                                                    context);
        return;
    }
    if (!xshard_owner_mutation_phase(state, op)) {
#if !TOMO_STRICT_BUILD
        // What was read here comes to stand in another shard. (A pop only learns that there is nothing.)
        if (state.two_hop ? !state.atomic_pop &&
                                (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))
                          : state.kind == Kind::Script && state.script_phase == ScriptPhase::Read)
            state.aof_reads.note(shard.server()->aof(), shard.store().aof());
#endif
        return;
    }
    if (state.atomic_group) {
        if (!state.aof_group) return;
        ShardGroup* group = group_for(state, shard.id());
        if (!group || !group->count) return;
        AofProducer& producer = shard.store().aof();
        if (!producer.begin_group(state.aof_group)) return aof_refuse_scatter_group(state, shard);
        bool ok = true;
        for (uint32_t i = 0; i < group->count; i++) {
            const uint32_t pos = state.key_order[group->begin + i];
            const KeyRef& key = state.keys[pos];
            ok &= producer.record_group_post_image(shard.store(), key.hash, op.arg(key.arg));
        }
        ok &= producer.finish_group();
        if (!ok) aof_refuse_scatter_group(state, shard);
        (void)context;
        return;
    }
    if (state.kind == Kind::AllShards) {
        if (op.cmd_name().eq_icase("flushdb") || op.cmd_name().eq_icase("flushall"))
            (void)shard.store().aof().record_flush(
                op.cmd_name().eq_icase("flushdb") ? op.physical_db : -1, context.client_id);
        return;
    }
    if (state.kind == Kind::DebugReload || state.kind == Kind::DebugLoadAof ||
        state.kind == Kind::DebugBorrowCount || state.kind == Kind::DbsizeExact ||
        state.kind == Kind::Keys)
        return;
    ShardGroup* group = group_for(state, shard.id());
    if (!group) return;
    const bool unit = group->count > 1;  // this shard's records replay whole
    if (unit) shard.store().aof().begin_unit();
    for (uint32_t i = 0; i < group->count; i++) {
        const uint32_t pos = state.key_order[group->begin + i];
        const KeyRef& key = state.keys[pos];
        (void)shard.store().aof().record_post_image(shard.store(), key.hash, op.arg(key.arg),
                                                    context);
    }
    if (unit) (void)shard.store().aof().end_unit(&context);
}

void xshard_aof_emit_local(Shard& shard, Op& op, AofOwnerContext& context) {
    // Script commands need grouped AOF treatment before the ordinary local post-image policy.
    // Their declared KEYS range is the closed touched set enforced by the Lua bridge. Preserve one
    // script activation as one AOF group so recovery can never apply only part of a multi-key
    // effect. The *_RO rows are Readonly and must not produce post images.
    if (op.spec->flags & CmdFlags::ScriptRoute) {
        if (!(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))) return;
        uint32_t first = 0, count = 0;
        if (!command_script_key_range(op, first, count) || count == 0) return;
        Server* server = shard.server();
        if (!server || !server->aof().recording()) return;

        std::vector<uint32_t> participants;
        try {
            participants.push_back(static_cast<uint32_t>(shard.id()));
        } catch (const std::bad_alloc&) {
            server->aof().fail("out of memory collecting script AOF group participant");
            return;
        }
        std::shared_ptr<AofGroupDecision> group =
            aof_create_group(server->aof(), participants, context.client_id);
        if (!group) return;

        AofProducer& producer = shard.store().aof();
        if (!producer.begin_group(group)) {
            aof_abort_group(group);
            return;
        }
        bool ok = true;
        for (uint32_t i = 0; i < count; i++) {
            const Slice key = op.arg(first + i);
            ok &= producer.record_group_post_image(shard.store(), FlatStore::hash_key(key), key);
        }
        ok &= producer.finish_group();
        if (!ok) {
            aof_abort_group(group);
            return;
        }
#if TOMO_STRICT_BUILD
        order::ExecutionScope aof_identity_scope(order::current_owner, nullptr);
        (void)aof_prepare_commit(server->aof(), group, context);
#endif
        const uint64_t ticket = server->atomic_commit();
        (void)aof_commit_group(server->aof(), group, ticket, context);
        return;
    }

    Kind kind;
    if (!classify(op, kind)) return;
    // LocalBatch decided these before installation. No-op and error paths
    // have no images, even when the error spilled out of the direct region.
    const bool batch = kind == Kind::Mset || kind == Kind::Msetnx;
    if ((batch && op.argc() > 3) || kind == Kind::Rename || kind == Kind::Renamenx ||
        kind == Kind::Smove || kind == Kind::Lmove || kind == Kind::Rpoplpush)
        return;
    if (batch &&
        (op.direct_len ? op.direct[0] == '-' : !op.reply.empty() && op.reply.data()[0] == '-'))
        return;
    // SORT and GEO STORE publish only on integer success. In particular a failed
    // conversion or missing center must not journal the old destination. Check
    // before reparsing options, which could itself append a second error.
    if (kind == Kind::Sort || is_geo_kind(kind)) {
        const bool stored =
            op.reply_code_ == static_cast<uint8_t>(ReplyCode::Int) ||
            (op.direct_len ? op.direct[0] == ':' : !op.reply.empty() && op.reply.data()[0] == ':');
        if (!stored) return;
    }
    auto emit = [&](uint32_t arg) {
        if (arg >= op.argc()) return;
        const Slice key = op.arg(arg);
        (void)shard.store().aof().record_post_image(shard.store(), FlatStore::hash_key(key), key,
                                                    context);
    };
    // A local multi-key command's records replay whole or not at all (one unit).
    bool unit = false;
    switch (kind) {
        case Kind::Del:
        case Kind::Unlink:
            unit = op.argc() > 2;
            break;
        case Kind::Copy:
        case Kind::Lmpop:
        case Kind::Zmpop:
            unit = true;
            break;
        default:
            break;
    }
    if (unit) shard.store().aof().begin_unit();
    struct UnitEnd {
        bool open;
        Shard& shard;
        AofOwnerContext& context;
        ~UnitEnd() {
            if (open) (void)shard.store().aof().end_unit(&context);
        }
    } unit_end{unit, shard, context};
    switch (kind) {
        case Kind::Mset:
        case Kind::Msetnx:
            for (uint32_t arg = 1; arg < op.argc(); arg += 2) emit(arg);
            break;
        case Kind::Del:
        case Kind::Unlink:
            for (uint32_t arg = 1; arg < op.argc(); arg++) emit(arg);
            break;
        case Kind::Copy:
            emit(1);
            emit(2);
            break;
        case Kind::Sinterstore:
        case Kind::Sunionstore:
        case Kind::Sdiffstore:
        case Kind::Zunionstore:
        case Kind::Zinterstore:
        case Kind::Zdiffstore:
        case Kind::Pfmerge:
        case Kind::Zrangestore:
            emit(1);
            break;
        case Kind::Bitop:
            emit(2);
            break;
        case Kind::Xreadgroup: {
            StreamXreadGroupArgs parsed;
            if (stream_parse_xreadgroup(op, parsed)) emit(parsed.key_arg);
            break;
        }
        case Kind::Lmpop:
        case Kind::Zmpop: {
            PopArgs pop;
            if (!parse_pop(op, kind, pop)) return;
            for (uint32_t i = 0; i < pop.keys; i++) emit(pop.first + i);
            break;
        }
        case Kind::Sort: {
            SortOptions options;
            if (parse_sort_options(op, options) && options.store) emit(options.store_arg);
            break;
        }
        case Kind::Geosearchstore:
        case Kind::Georadius:
        case Kind::Georadiusbymember: {
            GeoRoute route;
            if (geo_prepare_route(op, route) && route.store) emit(route.destination_arg);
            break;
        }
        default:
            (void)aof_record_local_op(shard, op, context);
            break;
    }
}

namespace {

enum class ScriptPostResult : uint8_t { Posted, Empty, Full };

bool script_group_error(const ScatterState& state, WorkError& error) {
    for (uint32_t i = 0; i < state.nsub; i++) {
        if (state.groups[i].error == WorkError::None) continue;
        error = state.groups[i].error;
        return true;
    }
    return false;
}

uint32_t script_select_positions(ScatterState& state, ScriptPhase phase) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < state.key_count; i++) {
        const bool selected = phase == ScriptPhase::Apply
                                  ? (state.status[i] & 2u) != 0
                                  : phase == ScriptPhase::Read || phase == ScriptPhase::Unpin ||
                                        phase == ScriptPhase::Validate;
        if (selected) state.hop2[count++] = i;
    }
    return count;
}

template <bool IofusedPrivateQueue>
ScriptPostResult script_post_phase(Server& server, ThreadCtx& self, Ring& ring, const Task& source,
                                   ScatterState& state, ScriptPhase phase) {
    state.script_phase = phase;
    state.phase = phase == ScriptPhase::Apply ? 2 : 1;
    // Test hooks, armed here so the shared deferral gate (xshard_task_should_defer) keeps
    // PRE's code. DEBUG SCRIPT-APPLY-DEFER parks every APPLY owner but the coordinator's through
    // the generic fan-out park (one lead, one deadline); DEBUG SCRIPT-STAGE-WATCH counts READ
    // launches of the watched connection, after its cut is chosen.
    if (phase == ScriptPhase::Apply) {
        if (const uint32_t us = server.debug_script_apply_defer()) {
            state.debug_fanout_lead = state.script_coordinator_shard;
            state.arm_delay(state.debug_fanout_deadline, now_ns() + uint64_t{us} * 1000);
        }
    } else if (phase == ScriptPhase::Read) {
        server.note_debug_script_stage_watch(state.origin_conn_id);
    }

    if (phase != ScriptPhase::Run) {
        const uint32_t count = script_select_positions(state, phase);
        reset_groups(state);
        build_groups(state, state.hop2, count);
        if (!state.nsub) return ScriptPostResult::Empty;
    }

    if (phase == ScriptPhase::Apply && !state.aof_group && !aof_prepare_scatter_group(state)) {
        state.final_error = WorkError::Oom;
        state.aborted.store(true, std::memory_order_release);
        // Still post the owners: they must release the write intents retained through UNPIN.
    }
    // Script starts in phase 1, so xshard_prepare's completion setup deliberately skipped these
    // slots. APPLY is its first and only record-installing wave; construct exactly its owner slots
    // before execute_atomic_apply attaches entries to their `nodes` counters. UNPIN has completed
    // and no record can reference this state yet, so initializing them here cannot reset a live
    // owner count. It is also where APPLY's pre-counted sentinels are published, so it must run
    // exactly once per wave -- the completion count it returns is the same owner count.
    uint32_t task_completions = phase == ScriptPhase::Run ? 1u : state.nsub;
    if (phase == ScriptPhase::Apply) task_completions = initialize_owner_completion(state);

    // THE +1 IS THE POSTER'S OWN REFERENCE and it is load-bearing. Owner tasks become visible one
    // participant at a time, so without it the LAST task could finish and try to advance the wave
    // while this thread was still inside the publishing loop -- and the next wave's build_groups()
    // would then rewrite state.groups under a thread already reading it. Two executors inside
    // build_groups() on one arena is exactly how the differ's script leg segfaulted. The poster
    // releases this reference in xshard_complete_script() once publication is complete.
    state.pending.store(task_completions + 1u, std::memory_order_release);
    publish_owner_wave(server, self, ring, source, state);
    return ScriptPostResult::Posted;
}

struct ScriptWorkbench {
    std::unique_ptr<Shard> shard;
    Server* server = nullptr;
};
thread_local ScriptWorkbench t_script_workbench;

Shard* script_workbench(Server& server, int32_t coordinator, const TypeLimits& limits,
                        const StreamLimits& stream_limits) {
    if (!t_script_workbench.shard) {
        auto shard = std::make_unique<Shard>();
        shard->init_private(&server, coordinator, limits, stream_limits);
        t_script_workbench.server = &server;
        t_script_workbench.shard = std::move(shard);
    }
    if (t_script_workbench.server != &server) std::abort();
    Shard* workbench = t_script_workbench.shard.get();
    // One executor can coordinate activations for different KEYS[1] owners, so re-stamp the
    // identity when it changes. Nothing in the whitelisted handler set consults shard.id() today
    // except the zero-copy borrow, which zc_min == 0 already makes unreachable here --
    // but a stale id is the kind of thing the next handler quietly inherits. Limits come from
    // this task's owner-local shard, not the immutable boot Config. Refresh even when identity
    // is unchanged so a CONFIG SET between activations reaches the reused workbench.
    if (workbench->id() != coordinator)
        workbench->init_private(&server, coordinator, limits, stream_limits);
    else {
        workbench->set_type_limits(limits);
        workbench->set_stream_limits(stream_limits);
    }
    return workbench;
}

// The private copies of a running script: staged values, its workbench, its results. Each is
// reserved before it is made and returned when the script retires, whatever its outcome. As much
// as the script's own arena goes uncounted, so one with small values touches no counter that
// all scripts share.
class ScriptCopies {
public:
    explicit ScriptCopies(ScatterState& state) : state_(state) {}
    bool take(uint64_t bytes) {
        uncounted_ += bytes;
        return uncounted_ <= state_.arena_bytes || reserve(std::exchange(uncounted_, 0));
    }
    bool reserve(uint64_t bytes) {
        if (!state_.server->script_copy_reserve(bytes)) return false;
        state_.script_staged_bytes.fetch_add(bytes, std::memory_order_relaxed);
        return true;
    }

private:
    ScatterState& state_;
    uint64_t uncounted_ = 0;
};
void script_copies_release(ScatterState& state) {
    if (const uint64_t bytes = state.script_staged_bytes.exchange(0, std::memory_order_relaxed))
        state.server->script_copy_release(bytes);
}

// One owner stages the values of its keys, at the read context its caller has set.
uint64_t script_stage_group(ScatterState& state, Shard& shard, Op& op, ShardGroup& group) {
    ScriptCopies copies(state);
    const auto admit = [&](uint64_t bytes) {
        if (copies.take(bytes)) return true;
        state.script_stage_limit = true;
        return false;
    };
    uint64_t staged = 0;
    for (uint32_t i = 0; i < group.count; i++) {
        const uint32_t pos = state.key_order[group.begin + i];
        const Slice key = op.arg(state.keys[pos].arg);
        KvObj* const found = shard.store().find(state.keys[pos].hash, key);
        if (found && found->is_type(Type::Hash))
            hash_ttl_judged(shard.store(), found, shard.now_ms());
        if (!serialize_object(found, state.images[pos], admit)) {
            group.error = WorkError::Oom;
            state.aborted.store(true, std::memory_order_release);
            break;
        }
        staged += sizeof(ObjectImage) + key.n + state.images[pos].payload.size();
    }
    return staged;
}

// Room for the workbench: twice what it holds, so that a growing script asks rarely, or just that.
struct ScriptRoom : ScriptWorkbenchRoom {
    ScatterState& state;
    ScriptCopies& copies;
    ScriptRoom(ScatterState& script, ScriptCopies& reserved, uint64_t loaded)
        : state(script), copies(reserved) {
        granted = std::max<uint64_t>(loaded, script.arena_bytes);
        grow = [](ScriptWorkbenchRoom& room, uint64_t bytes) {
            return static_cast<ScriptRoom&>(room).holds(bytes);
        };
    }
    bool holds(uint64_t bytes) {
        if (state.script_workbench_limit) return false;
        if (bytes <= granted) return true;
        const uint64_t limit = state.server->script_crossshard_workbench_bytes(bytes);
        if (bytes <= limit)
            for (const uint64_t room : {std::min(2 * bytes, limit), bytes})
                if (copies.reserve(room - granted)) {
                    granted = room;
                    return true;
                }
        state.script_workbench_limit = true;
        return false;
    }
};

struct ScriptAccessScope {
    explicit ScriptAccessScope(Op& op, uint8_t* access, uint32_t count, ScriptRoom& room) {
        script_cross_access_begin(op, access, count, room);
    }
    ~ScriptAccessScope() { script_cross_access_end(); }
};

// Keep notification selection and its RAII carrier inside the script-only
// call. Its stack and unwind state must not spill into ordinary scatter work.
[[gnu::noinline]] void script_run_with_observers(Shard& work, Op& op) {
    const CommandSpec* spec = (work.notify_mask() || work.server()->climon_monitors())
                                  ? command_notify_variant(op.spec)
                                  : op.spec;
    NotifyExecutionScope notifications(work, op, spec->flags & CmdFlags::NotifySelected);
    spec->handler(work, op);
}

[[gnu::noinline]] ScatterTaskResult execute_script_apply(const Task& task, Shard& shard, Op& op,
                                                         uint32_t execution_owner) {
    ScatterState& state = *task.scatter;
    ShardGroup& group = *group_for(state, shard.id());
    struct Pins {
        ScatterState& state;
        Shard& shard;
        Op& op;
        ShardGroup& group;
        ~Pins() {
            for (uint32_t i = 0; i < group.count; i++) {
                const uint32_t pos = state.key_order[group.begin + i];
                if (!state.script_pinned[pos]) continue;
                const KeyRef& key = state.keys[pos];
                shard.store().atomic_script_unpin(key.hash, op.arg(key.arg), &state.script_cut);
                state.server->note_script_key_released();
                state.script_pinned[pos] = 0;
            }
        }
    } pins{state, shard, op, group};
    state.server->note_script_apply_owner();
    const bool admitted =
        group.count && (state.status[state.key_order[group.begin]] & kScriptFunctionAdmitted);
    FunctionMemoryScope memory_scope(shard.store(), admitted);
    return execute_atomic_apply(task, shard, op, execution_owner);
}

#ifdef TOMO_STORE_REGRESSION_TEST
void (*script_owner_test_run)() = nullptr;
#endif

[[gnu::noinline]] ScatterTaskResult script_run_body(ScatterState& state, Op& op,
                                                    const TypeLimits& limits,
                                                    const StreamLimits& stream_limits,
                                                    uint32_t notify_mask, Shard* owner) {
    state.server->note_script_run();
    Shard* work =
        script_workbench(*state.server, state.script_coordinator_shard, limits, stream_limits);
#if TOMO_STRICT_BUILD
    // This is a private copy of the accepted owner images. Its nested Redis
    // calls must still carry a finite read context (including _RO activations).
    work->store().atomic_set_read_context(state.server->atomic_snapshot(), state.origin_conn_id);
#endif
    // One workbench serves every script that this worker coordinates. It keeps nothing of any.
    struct Emptied {
        FlatStore& store;
        ~Emptied() { store.clear(); }
    } emptied{work->store()};
    // The private shard is outside owner config publication. Refresh its
    // observers for every attempt, including escalated and same-owner
    // multi-shard scripts. The scatter's batch publishes only at commit.
    work->set_notify_mask(notify_mask);
    // The workbench is a shard object of its own, so xshard_execute's cut does not reach it. It gets
    // the instant of this step, which stands still while the script runs.
#if TOMO_STRICT_BUILD
    int64_t read_now = state.group_attempt() ? state.strict_script_claim_now : state.now_cut_ms;
    if (!state.group_attempt())
        for (uint32_t sid = 0; sid < state.server->nshards(); ++sid)
            if (state.strict_script_reads[sid].started)
                read_now = std::max(read_now, state.strict_script_reads[sid].now);
#endif
    work->pin_now_ms(
#if TOMO_STRICT_BUILD
        read_now);
#else
        owner->now_ms());
#endif
    // No owner has seen a write of this script yet, so it can end here without effect.
    const auto stop = [&](WorkError error) {
        state.final_error = error;
        state.aborted.store(true, std::memory_order_release);
        return ScatterTaskResult::Complete;
    };
    const auto full = [&] {
        state.script_workbench_limit = true;
        return stop(WorkError::Maxmemory);
    };
    ScriptCopies copies(state);
    uint64_t counted = 0;
    const auto holds = [&](uint64_t bytes) {
        return bytes <= counted || copies.take(bytes - std::exchange(counted, bytes));
    };
    for (uint32_t pos = 0; pos < state.key_count; pos++) {
        const KeyRef& key = state.keys[pos];
        // What is loaded counts at its size in memory, and the next value at that of its image.
        if (!holds(work->store().object_bytes() + state.images[pos].payload.size())) return full();
        const WorkError loaded =
            apply_image<false>(*work, op.arg(key.arg), key.hash, state.images[pos], true);
        if (loaded != WorkError::None) return stop(loaded);
    }
    if (!holds(work->store().object_bytes())) return full();
    ScriptRoom room(state, copies, work->store().object_bytes());
    op.clear_reply();
    const uint64_t workbench_hits = work->stats().hits;
    const uint64_t workbench_misses = work->stats().misses;
    {
        ScriptAccessScope access(op, state.status, state.key_count, room);
#ifdef TOMO_STORE_REGRESSION_TEST
        if (script_owner_test_run) script_owner_test_run();
#endif
        script_run_with_observers(*work, op);
    }
    owner->stats().hits += work->stats().hits - workbench_hits;
    owner->stats().misses += work->stats().misses - workbench_misses;
    if (!room.holds(work->store().object_bytes())) return full();
    for (uint32_t pos = 0; pos < state.key_count; pos++) {
        if (!(state.status[pos] & 2u)) continue;
        const KeyRef& key = state.keys[pos];
        // Image collection is a physical copy, not another script read.
        // Preserve an elapsed SET for its real owner to reap and notify.
        KvObj* value = work->store().find_resident(key.hash, op.arg(key.arg));
        bool fits = true;
        if (!serialize_object(value, state.apply[pos],
                              [&](uint64_t bytes) { return fits = copies.take(bytes); }))
            return fits ? stop(WorkError::Oom) : full();
    }
    return ScatterTaskResult::Complete;
}

#if !TOMO_STRICT_BUILD
// Whether a script may read this owner's keys at its cut, which can lie above the watermark. That
// does not matter to a key that has settled. For any other the whole cut has to be decided first:
// another owner may already have shown a part of the same commit.
bool script_cut_ready(ScatterState& state, const ShardGroup& group, Shard& shard, Op& op) {
    const uint64_t watermark = state.server->atomic_snapshot();
    if (watermark >= state.script_cut) return true;
    for (uint32_t i = 0; i < group.count; ++i) {
        const KeyRef& key = state.keys[state.key_order[group.begin + i]];
        if (shard.store().atomic_unsettled(key.hash, op.arg(key.arg), false, watermark, 1))
            return state.server->atomic_commit_decided(state.script_cut, true);
    }
    return true;
}
#endif

ScatterTaskResult execute_script_phase(const Task& task, Shard& shard, Op& op) {
    ScatterState& state = *task.scatter;
#if TOMO_STRICT_BUILD
    struct StrictScriptContext {
        FlatStore& store;
        uint64_t cut, origin;
        StrictScriptContext(FlatStore& s, ScatterState& state)
            : store(s), cut(s.atomic_read_epoch()), origin(s.atomic_read_origin_conn_id()) {
            s.atomic_set_read_context(state.server->atomic_snapshot(), state.origin_conn_id);
        }
        ~StrictScriptContext() { store.atomic_set_read_context(cut, origin); }
    } strict_context(shard.store(), state);
#endif
    ShardGroup* group = group_for(state, shard.id());
    if (state.script_resume_post) return ScatterTaskResult::Complete;
    if (!group && state.script_phase != ScriptPhase::Run) std::abort();

    switch (state.script_phase) {
        case ScriptPhase::Pin: {
            for (uint32_t i = 0; i < group->count; i++) {
                const uint32_t pos = state.key_order[group->begin + i];
                const KeyRef& key = state.keys[pos];
                if (state.aborted.load(std::memory_order_acquire)) break;
#ifdef TOMO_XSCRIPT_NO_RESERVE
                // NEGATIVE-CONTROL BUILD ONLY (make noreserve). Everything else about the
                // activation is unchanged -- same waves, same cut, same validation -- so a battery
                // that passes here is a battery that was never testing the reservation.
                continue;
#endif
                if (!shard.store().atomic_script_pin(key.hash, op.arg(key.arg),
                                                     &state.script_cut)) {
                    group->error = WorkError::Oom;
                    state.aborted.store(true, std::memory_order_release);
                    break;
                }
                state.server->note_script_key_armed();
                state.script_pinned[pos] = 1;
            }
            return ScatterTaskResult::Complete;
        }
        case ScriptPhase::Read: {
            if (state.aborted.load(std::memory_order_acquire)) return ScatterTaskResult::Complete;
                // The owner's expiry cut is already state.now_cut_ms: xshard_execute installed it
                // before dispatching this phase, and it is the same instant every other owner of this
                // script is reading against.
#if TOMO_STRICT_BUILD
            auto& collect = state.strict_script_reads[shard.id()];
            strict_collect_enter(collect, shard, state.server->atomic_snapshot(), state.now_cut_ms,
                                 false);
            PinnedNowMs strict_time(shard, collect.now);
            order::ReadCollectScope scope(&collect);
            shard.store().atomic_set_read_context(collect.cut, state.origin_conn_id);
#else
            if (!script_cut_ready(state, *group, shard, op)) return ScatterTaskResult::Defer;
            shard.store().atomic_set_read_context(state.script_cut, state.origin_conn_id);
#endif
            const uint64_t staged = script_stage_group(state, shard, op, *group);
#if TOMO_STRICT_BUILD
            strict_collect_covered(collect, *state.server);
#endif
            shard.store().atomic_clear_read_epoch();
            state.server->note_script_stage_owner(staged);
            return ScatterTaskResult::Complete;
        }
        case ScriptPhase::Run: {
#if TOMO_STRICT_BUILD
            if (state.strict_script_reads && !state.group_attempt()) {
                auto& collect = state.strict_script_reads[shard.id()];
                strict_collect_enter(collect, shard, state.server->atomic_snapshot(),
                                     state.now_cut_ms, false);
            }
#endif
            return script_run_body(state, op, shard.type_limits(), shard.stream_limits(),
                                   shard.notify_mask(), &shard);
        }
        case ScriptPhase::Validate: {
#if TOMO_STRICT_BUILD
            state.server->note_script_validate_owner();
            auto& collect = state.strict_script_reads[shard.id()];
            strict_collect_enter(collect, shard, state.server->atomic_snapshot(), state.now_cut_ms,
                                 false);
            if (!strict_collect_validate(collect, shard, *state.server, state.origin_conn_id))
                state.script_conflict.store(true, std::memory_order_release);
#endif
            return ScatterTaskResult::Complete;
        }
        case ScriptPhase::Unpin:
            for (uint32_t i = 0; i < group->count; i++) {
                const uint32_t pos = state.key_order[group->begin + i];
                if (!state.script_pinned[pos]) continue;
                const KeyRef& key = state.keys[pos];
                shard.store().atomic_script_unpin(key.hash, op.arg(key.arg), &state.script_cut);
                state.server->note_script_key_released();
                state.script_pinned[pos] = 0;
            }
            return ScatterTaskResult::Complete;
        case ScriptPhase::Place:
            // A separate phase and a cold callee keep the optimistic phases (inlined
            // into xshard_execute) PRE-identical; see script_group_read.
            return script_group_read(state, shard, op);
        case ScriptPhase::Apply:
            break;
        case ScriptPhase::None:
            // FLUSH reuses this existing cold escape without adding a kind
            // test to ordinary execution or to a live script phase.
            if (state.kind == Kind::Flush) return execute_flush(task, shard, op);
            break;
    }
    return ScatterTaskResult::Complete;
}

bool xshard_owner_mutation_phase(const ScatterState& state, const Op& op) {
    if (state.kind == Kind::Script && state.script_resume_post) return false;
    if (!(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))) return false;
    if (state.atomic_write) return true;
    if (state.atomic_apply || state.atomic_pop || state.two_hop) return state.phase == 2;
#if TOMO_STRICT_BUILD
    // A child of EXEC runs in the role its claims were taken for (strict_command_writes): PFCOUNT
    // over several keys changes none and is a reader there. As a writer it would wait here for the
    // READ claims of another EXEC that waits for ours, and neither would ever go on.
    if (state.kind == Kind::Pfcount) return !state.multi_child;
#endif
    return true;
}

}  // namespace

void debug_atomic_off_hop_hold(uint64_t ceiling_ms) {
    const uint64_t bounded_ms = std::min(ceiling_ms, uint64_t{30000});
    debug_hop_hold.store(bounded_ms ? kDebugHopHold | bounded_ms : 0, std::memory_order_release);
}

int debug_atomic_off_hop_status() {
    const uint64_t deadline = debug_hop_hold.load(std::memory_order_acquire);
    if (deadline == 0) return 0;
    if (deadline & kDebugHopHold) return 1;
    if (now_ns() >= deadline) return 3;
    return debug_hop_observed.load(std::memory_order_acquire) == deadline ? 2 : 1;
}

void xshard_visit_task_hashes(const Task& task, void* context, void (*visit)(void*, uint64_t)) {
    if (!task.scatter || !visit) return;
    const ScatterState& state = *task.scatter;
    const ShardGroup* group = group_for(*task.scatter, task.shard);
    if (!group) return;
    if (sort_deref_gathering(state)) {
        const SortDerefState& sort = *state.sort_deref;
        for (uint32_t i = 0; i < group->count; i++)
            visit(context, sort.requests[sort.key_order[group->begin + i]].hash);
        return;
    }
    for (uint32_t i = 0; i < group->count; i++)
        visit(context, state.keys[state.key_order[group->begin + i]].hash);
}

#if TOMO_STRICT_BUILD
// ---- MKOPT: the lean optimistic strict reader (prototype A; MGET, EXISTS, TOUCH) ----
//
// Round 1 is one ordinary scatter wave (strict_lean_gather): each owner fragment reads its keys
// at its own current M in one owner step, copies every value into the arena (no borrow), and
// records per key the bucket change mark (after the lookup and any reap), whether a version
// record covered the key, the visible version's ticket and object, and the key's deadline.
// Round 2 runs on the thread that completes the last fragment (strict_lean_round2):
//   * one shard group: no check (one owner step at one cut is one instant);
//   * otherwise every group whose keys were all in place (no version record, no field TTL)
//     is checked remotely (strict_lean_remote_check: acquire loads of the bucket marks and the
//     shard epoch, no owner task); groups with a versioned key get an owner validation wave
//     (strict_lean_validate: the strict4mk certificate check on the owner);
//   * a failed check collects all keys again, as long as that is likely to be cheaper than claims
//     (order::LeanOdds);
//   * otherwise, and after a changed database map or without room for a wave, the frame goes to its
//     IO, which runs the claim fallback (synthetic read-only EXEC under read claims).
// No MultiExecState, participant ring or join polling exists on the optimistic path, no per-IO
// cut slot is held (values are copies taken inside the owner step that read them, so no MVCC
// cleanup can free anything this reader still references), and no wblat slow scope is taken
// (MGET/EXISTS/TOUCH are not Heavy rows).
enum class StrictLeanStep : uint8_t { Accept, Waiting };

void strict_lean_reset_values(ScatterState& state) {
    // This wave only copies. Invalidate even a group that will not run again.
    // The last completer owns the chains until the next publication.
    if (state.kind == Kind::Mget) {
        for (uint32_t i = 0; i < state.nsub; ++i) {
            auto& group = state.groups[i];
            group.filled = false;
            if (group.spill) group.spill->reset(state.server->scatter_memory()[state.owner_io]);
        }
        if (!state.mget.cells_pending)
            for (uint32_t i = 0; i < state.key_count; ++i) state.values[i].kind = ValueKind::Nil;
        state.mget.cells_pending = true;
    }
    if (state.status) std::memset(state.status, 0, state.key_count);
}

[[gnu::noinline]] ScatterTaskResult strict_lean_gather(ScatterState& state, ShardGroup& group,
                                                       Shard& shard, Op& op, bool notify) {
    FlatStore& store = shard.store();
    order::LeanGroup& lean = state.strict_lean->groups[&group - state.groups];
    // One expiry instant per fragment: the group's cut, never below an expiry another read
    // already reported on this shard (the sticky watermark).
    lean.now = std::max<int64_t>(state.now_cut_ms, store.strict_expired_through());
    // The marks exist before the first sample (a store that cannot allocate them is validated
    // on its owner, where the certificate fails shut).
    const order::KeyMarks* marks = store.strict_marks_ensure();
    lean.marks = marks;
    lean.epoch = store.strict_epoch();
    // Field deadlines are not per-key observable (a read-side field reap is a declared read).
    lean.owner_check = marks == nullptr || store.field_expire_count() != 0;
    lean.versioned = 0;
    PinnedNowMs time(shard, lean.now);
    order::LookupReadScope reads;  // declared reads: a lookup bumps no mark
    const bool pending_reads = store.atomic_has_records();
    uint64_t above = 0;
    LookupNoTouch no_touch(store, state.kind == Kind::Exists);
    GatherSpace space(group);
    for (uint32_t i = 0; i < group.count; i++) {
        const uint32_t pos = state.key_order[group.begin + i];
        const KeyRef& key = state.keys[pos];
        const Slice name = op.arg(key.arg);
        order::resolved_versioned = false;
        order::resolved_ticket = 0;
        order::resolved_undecided = false;
        order::resolved_horizon = UINT64_MAX;
        order::resolved_above = 0;
        KvObj* object = pending_reads ? store.atomic_find_tracked(key.hash, name)
                        : notify      ? shard.store_find<true>(key.hash, name)
                                      : store.find(key.hash, name);
        shard.note_keyspace_read(object);
        order::LeanKey& seen = state.strict_lean->keys[pos];
        seen.mark = store.strict_key_mark(key.hash);  // after the lookup, including a reap
        seen.versioned = pending_reads && order::resolved_versioned;
        seen.ticket = order::resolved_ticket;
        seen.value = reinterpret_cast<uintptr_t>(object);
        seen.deadline = object ? store.deadline(key.hash, object) : -1;
        // MKOPT3 item 4: a versioned key is checked remotely when every version of it was decided
        // at the sample (its horizon bounds the decided versions above the cut); an undecided
        // version, a FLUSH range or an unstable identity (own private candidate) keeps the owner
        // validation wave.
        seen.horizon = seen.versioned ? order::resolved_horizon : UINT64_MAX;
#ifndef TOMO_MKOPT_NC_VERSIONED_REMOTE
        if ((seen.versioned && order::resolved_undecided) || seen.ticket == order::kUnknownTicket)
            lean.owner_check = 1;
#endif
        lean.versioned |= seen.versioned;
        above = std::max(above, order::resolved_above);
        if (state.kind != Kind::Mget) {
            state.status[pos] = object != nullptr;
            continue;
        }
        if (!object || static_cast<Type>(object->type) != Type::String) continue;
        // Strict attempts retain a private copy until validation.
        gather_copy(state, group, space, group.cell[i], *object);
    }
    // As strict_collect_covered: with M there, the horizon of such a key fails the remote check, and an
    // owner's check finds the keys on which the same commit was missing.
    lean.above = above != 0;
    if (__builtin_expect(lean.above, false)) state.server->atomic_commit_reach(above);
    return ScatterTaskResult::Complete;
}

// The owner validation wave: strict_collect_validate's per-key certificate on the group's owner.
[[gnu::noinline]] ScatterTaskResult strict_lean_validate(ScatterState& state, ShardGroup& group,
                                                         Shard& shard, Op& op) {
    FlatStore& store = shard.store();
    const order::LeanGroup& lean = state.strict_lean->groups[&group - state.groups];
    bool equal = lean.marks != nullptr && store.strict_marks() == lean.marks &&
                 store.strict_epoch() == lean.epoch;
    // The common instant chosen by the coordinator, raised to this shard's watermark and clock. Then the cut
    // (CommandClock).
    const int64_t now =
        std::max({state.now_cut_ms, CommandClock::now(), store.strict_expired_through()});
    const uint64_t cut = state.server->atomic_snapshot();
    if (now < lean.now) equal = false;
    if (equal && now != lean.now && store.field_expire_count() != 0) equal = false;
    for (uint32_t i = 0; equal && i < group.count; i++) {
        const KeyRef& key = state.keys[state.key_order[group.begin + i]];
        if (store.strict_key_mark(key.hash) !=
            state.strict_lean->keys[state.key_order[group.begin + i]].mark)
            equal = false;
    }
    if (equal) {
        const auto saved_cut = store.atomic_read_epoch();
        const auto saved_origin = store.atomic_read_origin_conn_id();
        PinnedNowMs time(shard, now);
        order::ReadCollectScope no_collection(nullptr);
        order::LookupReadScope validation_reads;
        store.atomic_set_read_context(cut, state.origin_conn_id);
        for (uint32_t i = 0; equal && i < group.count; i++) {
            const uint32_t pos = state.key_order[group.begin + i];
            const KeyRef& key = state.keys[pos];
            const order::LeanKey& seen = state.strict_lean->keys[pos];
            // Observational: atomic_resolve never reaps.
            const KvObj* value = store.atomic_resolve(key.hash, op.arg(key.arg), cut);
            const bool same_version =
                seen.ticket != order::kUnknownTicket && order::resolved_ticket == seen.ticket;
            if (!same_version || reinterpret_cast<uintptr_t>(value) != seen.value) {
                equal = false;
                break;
            }
            if (value && now != lean.now) {
                const int64_t deadline = store.deadline(key.hash, value);
                if (deadline >= 0 && deadline >= lean.now && deadline < now) equal = false;
            }
        }
        store.atomic_set_read_context(saved_cut, saved_origin);
    }
    if (!equal) state.strict_lean->failed.store(true, std::memory_order_relaxed);
    return ScatterTaskResult::Complete;
}

// The remote check of every in-place group (MKOPT item 2). Runs after the caller acquired every
// round-1 fragment completion (pending's acq_rel decrements) and before any reply exists.
//
// Proof. Let key k be sampled at s_k by its owner O_k (one owner step: lookup, then the relaxed
// load of its bucket mark m_k), and let v_k be this thread's acquire load of the same mark.
// (1) s_j happens-before v_k for every j, k: s_j is sequenced before fragment j's release
//     decrement of pending, which this thread acquired before the fence below.
// (2) Every change that can alter k's visible state while k holds no version record is a
//     physical change on O_k (insert, overwrite, in-place edit, erase incl. lazy/active expiry
//     reaps and eviction, TTL change, version install or collapse); each bumps k's bucket with a
//     release store sequenced BEFORE the change, and no other thread can observe the change
//     except through an operation sequenced after that store on O_k. That includes the ticket of
//     a write whose versions follow it: draw_own bumps, draws and installs. A shard-wide change
//     (FLUSH, SWAPDB, DEBUG RELOAD, undeclared keys) bumps the epoch the same way. A pure time
//     change (deadline crossing) is checked from the deadline recorded at s_k, which cannot
//     change without a bump. A key with a version record (or a FLUSH range, or field TTLs on
//     its shard) can change visibility without a bump (M advancing): its group never takes
//     this check and is validated on its owner instead.
// (3) Suppose v_k reads m_k although a bump b of k's bucket followed s_k in O_k's program
//     order, and the returned set is inconsistent. Inconsistency requires a sampled value of
//     some key j that is ordered after the change b marks: some s_j observes (directly, or
//     through a write ordered after b by connection program order and the write gate, by a
//     reply wait, by coherence on a key, or by an M publication) an effect sequenced after b.
//     Each of those orders is a release/acquire chain, so b happens-before s_j, and by (1)
//     b happens-before v_k; write-read coherence then forbids v_k from reading m_k. So with
//     every mark and epoch unchanged, each key k was constant over [s_k, v_k], and by (1) every
//     interval contains the instant at which the last sample completed: one instant.
// (4) Two remote checks (or a remote check and an owner check) cannot see two independent
//     writes in opposite orders (IRIW): the seq_cst fence below precedes every mark load, and by
//     [atomics.order] p4.4 (C++20) two such fences F1, F2 whose threads each read one mark old
//     after the other mark's newer value was observed (hb-before the fence) would need both
//     F1 <S F2 and F2 <S F1. An owner validation runs on the owner itself, in its program order.
// The deadline check uses one instant W (the latest clock and watermark seen here), and W is
// passed to the owner validators, so both kinds of group agree on the expiry instant.
//
// MKOPT3 item 4: versioned keys whose versions were all decided at the sample (P1-V). Let k be
// sampled at s_k under the cut c_k = M (loaded with seq_cst before the resolve's acquire loads of
// the decision words), every version record of k on O_k at s_k aborted or decided (raw ticket
// nonzero, not the cancel sentinel), and H_k the smallest decided ticket above c_k (UINT64_MAX if
// none), recorded by the owner in round 1 (LeanKey::horizon).
// (5) A decided ticket never changes and a decided record is never aborted (cancellation is a CAS
//     from zero; every abort path precedes the decision); an aborted record never becomes visible.
//     So for every cut c with c_k <= c < H_k, the resolver over the same physical state and record
//     set returns the same version (its cut test excludes exactly the records above c_k at both
//     cuts, and the same-connection repair depends only on tickets and list order).
// (6) Every change of k's physical state or record set is a physical change on O_k that bumps k's
//     bucket before it becomes visible (installs and collapse exchanges go through
//     atomic_exchange_physical's StrictMemberMark; a direct collapse frees only records at or
//     below its cutoff without an exchange, and since every record of k is at or below c_k <= M,
//     the resolver's answer at every cut >= c_k is unchanged). So while the mark is unchanged, k's
//     visible state at the current M is constant as long as M < H_k.
// (7) Below, M is loaded (seq_cst) after the fence, i.e. after every s_j happened-before it, so
//     by read-read coherence every cut any sample used is <= M_v, and if some sample observed an
//     effect ordered after a publication P of M >= H_k (P hb s_j hb this load), write-read
//     coherence gives M_v >= H_k. Hence M_v < H_k proves that no sample observed H_k's version
//     becoming visible, and with (5) and (6) k was constant over [s_k, v_k]; (3) and (4) then
//     apply unchanged (the M load is part of the same fenced sequence). An undecided version has
//     no ticket to compare (it may be decided at any ticket above c_k): its group keeps the owner
//     validation wave, as does a FLUSH range, a field TTL, or an unstable identity.
bool strict_lean_remote_check(ScatterState& state, int64_t& instant) {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    Server& server = *state.server;
    int64_t now = CommandClock::now();
    for (uint32_t g = 0; g < state.nsub; ++g)
        now = std::max(now, server.shard(state.groups[g].shard).store().strict_expired_through());
    instant = now;
    const uint64_t m = server.atomic_snapshot();  // MKOPT3 (7): after the fence
    for (uint32_t g = 0; g < state.nsub; ++g) {
        const ShardGroup& group = state.groups[g];
        const order::LeanGroup& lean = state.strict_lean->groups[g];
        // A clock step backwards cannot show that no deadline was crossed.
        if (lean.now > now) return false;
        if (lean.owner_check) continue;
#if defined(TOMO_STRICT14_NC_R2IO_EARLY)
        if (!lean.marks) continue;  // negative-control: a group not sampled yet is not checked
#endif
        if (FlatStore::strict_remote_epoch(*lean.marks) != lean.epoch) return false;
        for (uint32_t i = 0; i < group.count; i++) {
            const uint32_t pos = state.key_order[group.begin + i];
            const order::LeanKey& seen = state.strict_lean->keys[pos];
            if (FlatStore::strict_remote_mark(*lean.marks, state.keys[pos].hash) != seen.mark)
                return false;
            if (seen.deadline >= 0 && seen.deadline >= lean.now && seen.deadline < now)
                return false;
            if (seen.horizon <= m) return false;  // MKOPT3 (7): a decided version may be visible
        }
    }
    return true;
}

// Posts the groups selected by `owner_check_only` (or all groups) as one wave. false: no room.
template <bool IofusedPrivateQueue>
bool strict_lean_post(Server& server, ThreadCtx& self, Ring& ring, ScatterState& state,
                      bool owner_check_only) {
    uint32_t needed[kMaxThreads] = {};
    uint32_t participants[kMaxThreads];
    uint32_t nparticipants = 0, count = 0;
    for (uint32_t g = 0; g < state.nsub; g++) {
        if (owner_check_only && !state.strict_lean->groups[g].owner_check) continue;
        const uint32_t tid = server.worker_of_shard(state.groups[g].shard);
        if (needed[tid]++ == 0) participants[nparticipants++] = tid;
        ++count;
    }
    for (uint32_t p = 0; p < nparticipants; p++)
        if (scatter_task_free_slots<IofusedPrivateQueue>(server.thread(participants[p]),
                                                         self.id()) < needed[participants[p]] &&
            !self.await_task_room(server.thread(participants[p]), needed[participants[p]]))
            return false;
    // Policy-2 per-fragment completion flags restart with the wave (atomic: the IO may read them).
    for (uint32_t g = 0; g < state.nsub; g++) {
        if (!owner_check_only || state.strict_lean->groups[g].owner_check)
            std::atomic_ref<uint8_t>(state.groups[g].wb_done).store(0, std::memory_order_relaxed);
        // Only the first wave is cut by worker. From here on each part is posted and ends by itself.
        if (state.units) state.groups[g].unit = {static_cast<uint16_t>(g), 0, 1, 1};
    }
    state.pending.store(count, std::memory_order_release);
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        Task posts[256];
        uint32_t n = 0;
        for (uint32_t g = 0; g < state.nsub; g++) {
            if (owner_check_only && !state.strict_lean->groups[g].owner_check) continue;
            if (server.worker_of_shard(state.groups[g].shard) != tid) continue;
            posts[n++] = Task{state.strict_lean->client, state.strict_lean->op,
                              state.groups[g].shard, &state};
        }
        ThreadCtx& owner = server.thread(tid);
        if (!scatter_post_tasks_quiet<IofusedPrivateQueue>(owner, self.id(), posts, n, self.sig()))
            std::abort();
        owner.flush_task_notify(self.id(), ring, self.sig());
    }
    return true;
}

// Failed for good, a database map change, or no task room: the claim fallback, dispatched by
// the owning IO (strict_lean_fallback in multi.inc). The Op stays unfinished,
// so the connection's hold on its keys continues.
StrictLeanStep strict_lean_handoff(Server& server, ThreadCtx& self, Ring& ring,
                                   ScatterState& state) {
#ifdef TOMO_CORE_CONCURRENCY_TEST
    order::test_strict_lean_fallbacks.fetch_add(1, std::memory_order_relaxed);
#endif
    strict_lean_reset_values(state);
    state.strict_lean->node.next = nullptr;
    state.strict_lean->node.unit = &state;
    state.strict_lean->node.kind = MultiRetryNode::Kind::StrictLean;
    state.strict_lean->node.owner_io = state.owner_io;
    // The retry consumer may destroy the state as soon as it is published.
    multi_post_node(server, self, &ring, state.owner_io, state.strict_lean->node);
    return StrictLeanStep::Waiting;
}

// A failed check: the keys are read again, optimistically or by the claimed path.
template <bool IofusedPrivateQueue>
StrictLeanStep strict_lean_decline(Server& server, ThreadCtx& self, Ring& ring,
                                   ScatterState& state) {
    strict_order_note(server, self.id(), StrictOrderEvent::MkreadRetries);
#ifdef TOMO_CORE_CONCURRENCY_TEST
    order::test_strict_lean_retries.fetch_add(1, std::memory_order_relaxed);
#endif
    order::lean_odds.note(true);
    if (!order::lean_odds.again(state.strict_lean->attempt))
        return strict_lean_handoff(server, self, ring, state);
    strict_lean_reset_values(state);
    state.strict_lean->wave = 0;
    ++state.strict_lean->attempt;
    state.now_cut_ms = CommandClock::now();  // the new attempt's expiry cut
    strict_order_note(server, self.id(), StrictOrderEvent::MkreadAttempts);
    if (!strict_lean_post<IofusedPrivateQueue>(server, self, ring, state, false))
        return strict_lean_handoff(server, self, ring, state);
    return StrictLeanStep::Waiting;
}

// Its check has shown one instant for all keys.
inline StrictLeanStep strict_lean_accept() {
    order::lean_odds.note(false);
    return StrictLeanStep::Accept;
}

// Runs on the thread that completed the wave's last fragment.
template <bool IofusedPrivateQueue>
StrictLeanStep strict_lean_round2(Server& server, ThreadCtx& self, Ring& ring,
                                  ScatterState& state) {
    if (state.strict_lean->wave) {
        state.strict_lean->wave = 0;
        if (!state.strict_lean->failed.load(std::memory_order_relaxed)) return strict_lean_accept();
        return strict_lean_decline<IofusedPrivateQueue>(server, self, ring, state);
    }
#ifdef TOMO_MKOPT_NC_SKIP_ROUND2
    return StrictLeanStep::Accept;  // negative-control: round 2 skipped
#endif
    // A database map published after routing makes the routed namespaces stale: re-route.
    if (DatabaseMap::Read(server.databases()).epoch() != state.strict_lean->map_epoch)
        return strict_lean_handoff(server, self, ring, state);
#ifndef TOMO_MKOPT_NC_ALWAYS_CHECK
    if (state.nsub == 1) {  // one owner step at one cut: one instant, unless a part lay above the cut
        if (state.strict_lean->groups[0].above)
            return strict_lean_decline<IofusedPrivateQueue>(server, self, ring, state);
        strict_order_note(server, self.id(), StrictOrderEvent::MkreadLeanSingle);
        return StrictLeanStep::Accept;
    }
#endif
    int64_t instant = 0;
    if (!strict_lean_remote_check(state, instant))
        return strict_lean_decline<IofusedPrivateQueue>(server, self, ring, state);
    bool owner = false, versioned = false;
    for (uint32_t g = 0; g < state.nsub; ++g) {
        owner |= state.strict_lean->groups[g].owner_check != 0;
        versioned |= state.strict_lean->groups[g].versioned != 0;
    }
    if (!owner) {
        strict_order_note(server, self.id(), StrictOrderEvent::MkreadLeanRemote);
        if (versioned) strict_order_note(server, self.id(), StrictOrderEvent::MkreadLeanVremote);
        return strict_lean_accept();
    }
    strict_order_note(server, self.id(), StrictOrderEvent::MkreadLeanOwner);
    // The owner validators use the same instant (raised to their own clock and watermark).
    state.now_cut_ms = instant;
    state.strict_lean->failed.store(false, std::memory_order_relaxed);
    state.strict_lean->wave = 1;
    if (!strict_lean_post<IofusedPrivateQueue>(server, self, ring, state, true)) {
        state.strict_lean->wave = 0;
        return strict_lean_handoff(server, self, ring, state);
    }
    return StrictLeanStep::Waiting;
}

// STRICT14 LEANWIN: an owner accepted the reader (round 2 inline on an owner). Its slot is freed by
// the IO, like a completed cut: window_done (release) before the IO's completion counter (release,
// Server::note_atomic_snapshot_complete); the IO's refresh_snapshot_floor acquires the counter and
// then window_done. A reader holding no slot signals nothing. If the IO retires the reader first,
// xshard_destroy frees the slot (both run on the IO; the state lives until that destroy).
inline void strict14_window_done(Server& server, ScatterState& state) {
    if (!state.strict_lean->window_slot) return;
    state.strict_lean->window_done.store(true, std::memory_order_release);
    server.note_atomic_snapshot_complete(state.owner_io);
}

// ---- STRICT14 R2IO: the lean reader's round 2 on its coordinator IO ----
//
// The owner that completes a wave's last fragment (pending reached 0 through its acq_rel
// decrement) no longer runs round 2: it hands the state to the reader's coordinator IO (the
// connection's own thread, which receives the completion notice anyway) through the IO's retry
// lane (node kind StrictLeanRound2: one seq_cst CAS, and a wake only if the IO is parked), and the
// IO runs strict_lean_round2 unchanged in its retry-lane pass (strict14_round2_io, multi.inc):
// the remote check, the retries, the owner validation waves and the claim fallback hand-off, all
// BEFORE Done; on Accept the IO itself stores Done (release) and serves the reply. The slowest
// owner (the thread with the most connections, which completed most last fragments) thereby stops
// paying for every coordinator's check, and its long passes no longer gate the other owners.
//
// Proof obligation (extends P1 (1) of strict_lean_remote_check): the
// check still runs after every fragment completion of the wave has been acquired.
//   (a) Fragment j's owner samples s_j, records its LeanKey/LeanGroup entries and values, then
//       decrements pending (release). Every decrement is an RMW, so each release heads a release
//       sequence containing every later decrement; the last decrementer L reads 1 with acq_rel and
//       therefore synchronizes with every fragment's decrement: s_j hb L for every j.
//   (b) L then publishes the node with a seq_cst (release) CAS on the IO's lane head. The IO takes
//       the lane with an acq_rel exchange. Every write of the head is an RMW (producers' CASes, the
//       IO's exchanges), so the value the exchange reads is L's CAS or a later RMW in its release
//       sequence: L's CAS synchronizes with the IO's exchange.
//   (c) The IO's round 2 (the seq_cst fence, M, the mark loads v_k) is sequenced after that
//       exchange. Hence s_j hb L hb v_k for every j, k: (1) holds on the IO exactly as it held on
//       L, and (2)-(7) are unchanged (they never depended on which thread loads the marks; P2's
//       fence is the IO's own seq_cst fence). The owner validation waves and retries are posted by
//       the IO after writing the wave fields (release: pending store, the inbox push), and their
//       completions return through (a)-(c) again. The reply is assembled from the values only
//       after the IO's Accept and its Done (release), so no reply exists before the check.
//   Nothing else references the state between L's CAS and the IO's pass: no fragment is in
//   flight, the Op is not Done (it cannot retire, the connection cannot be freed), and L reads no
//   field after the CAS (it may already be retired by then).
// Inline cases (today's path): L is the coordinator thread itself (fused: the same thread; no
// notice is needed), or the reader is an armed notification row (NotifySelected: its finish hooks
// need the completing owner's shard).
// SLOWLOG: the last owner of the FIRST gather wave records the reader at the hand-off (a no-op
// outside an exact-timing scope); today the last owner of the FINAL wave records it. One entry at
// most either way; a retried reader's entry now times its first wave's last fragment.
template <bool IofusedPrivateQueue>
StrictLeanStep strict14_lean_complete(Server& server, ThreadCtx& self, Ring& ring,
                                      ScatterState& state, Op& op) {
    if (self.id() == state.owner_io || (op.spec->flags & CmdFlags::NotifySelected))
        return strict_lean_round2<IofusedPrivateQueue>(server, self, ring, state);
    if (state.strict_lean->attempt == 1 && !state.strict_lean->wave) slowlog_complete(op);
    state.strict_lean->node.next = nullptr;
    state.strict_lean->node.unit = &state;
    state.strict_lean->node.kind = MultiRetryNode::Kind::StrictLeanRound2;
    state.strict_lean->node.owner_io = state.owner_io;
    // The IO may run round 2, publish Done and retire the state as soon as the node is visible.
    multi_post_node(server, self, &ring, state.owner_io, state.strict_lean->node);
    return StrictLeanStep::Waiting;
}
#endif

// EXEC helpers share this translation unit. Keep the normal-namespace MSET
// fall-through free of extra executed alignment NOPs when those helpers move.
// This changes jump padding only; the complete command scopes cover both DB
// variants and the release/PAD merit request checks the resulting code layout.
#if !TOMO_SINGLE_DATABASE
__attribute__((optimize("align-jumps=1,align-loops=1")))
#endif
ScatterTaskResult
xshard_execute(const Task& task, Shard& shard, Op& op, uint32_t owner_thread_id) {
    // DB0's ordinary read path does not use this atomic-arm argument. Keeping
    // it in a register spills a notification input on every fragment. The
    // compile-only trials count this store too:
    // stack residence restores MGET/DEL/UNLINK and scan instruction counts.
    std::conditional_t<TOMO_SINGLE_DATABASE, const volatile uint32_t, const uint32_t>
        execution_owner = owner_thread_id;
    const bool notify = (op.spec->flags & CmdFlags::NotifySelected) != 0 || shard.has_watches();
    // A nested EXEC fragment borrows the child's full ordinal on entry and
    // exit. NotifyExecutionScope's saved position is only a uint32_t.
    struct ScatterNotification {
        Shard* owner = nullptr;
        Op* previous;
        uint64_t unit;
        [[gnu::always_inline]] ScatterNotification(Shard& shard, Op& source, bool enabled) {
            if (!enabled) return;
            tracking_observe_read(shard, source);
            owner = &shard;
            unit = shard.notify_order_base();
            previous = shard.notify_carrier() ? shard.notify_source() : nullptr;
            if (previous)
                notify_execute_source(shard, source, unit);
            else
                notify_execute_enter(shard, source, source, unit);
        }
        ~ScatterNotification() {
            if (!owner) return;
            if (previous)
                notify_execute_source(*owner, *previous, unit);
            else
                notify_execute_leave(*owner);
        }
    } notify_scope(shard, op, notify);
    ScatterState& state = *task.scatter;
    /* TOMO_TOOL_ANCHOR aoforder-expiry */
    // ONE EXPIRY CUT FOR THE WHOLE FAN-OUT. Before this, each fragment compared deadlines against
    // its own executor's per-pass clock, so an eight-owner MGET could report a key alive on one
    // owner and elapsed on another -- a keyspace that existed at no instant. Cheap enough to be
    // unconditional on the cross-shard path: two stores in, two out, and single-shard commands
    // never reach this function at all.
    //
    // A unit with claims needs none. What it finds alive lives until its decision (LiveUntil), and what it
    // finds gone stays gone, because its claims keep writers out. So all its parts agree at the decision,
    // and each judges by the clock of its step. A pop from several keys changes only the one that it takes from, and
    // looks at that in the step in which it takes.
    const bool by_step =
        state.now_cut_ms && state.group_attempt() && txn_group_judges_by_step(state);
    LiveUntil lifetimes(
        by_step && !state.atomic_pop && txn_group_judges(state) ? &state.group_attempt()->live_until
                                                                : nullptr,
        state.origin_conn_id);
    PinnedNowMs now_cut(shard, by_step ? 0 :
#if TOMO_STRICT_BUILD
                        order::read_collect && order::read_collect->store == &shard.store()
                            ? order::read_collect->now
                            :
#endif
                            state.now_cut_ms);
#if TOMO_STRICT_BUILD
    // MKOPT: the owner validation wave runs before the read preamble (a collapse there would
    // bump the marks it validates).
    if (__builtin_expect(state.strict_lean != nullptr, false) && state.strict_lean->wave)
        return strict_lean_validate(state, *group_for(state, shard.id()), shard, op);
#endif
    // Reuse the existing script escape for the appended cold kind. Ordinary
    // kinds still execute one discriminator before their original owner path.
    if (__builtin_expect(state.kind >= Kind::Script, false) &&
        (state.script_phase != ScriptPhase::Apply || state.script_resume_post))
        return execute_script_phase(task, shard, op);
    if (__builtin_expect(state.atomic_pop && !state.multi_child, false))
        return execute_pop(task, shard, op);
    ShardGroup& group = *group_for(state, shard.id()); /* TOMO_TOOL_ANCHOR lottery-read-fragment */
    if (shard.store().atomic_has_records() && xshard_owner_mutation_phase(state, op))
        for (uint32_t i = 0; i < group.count; ++i) {
            const KeyRef& key = state.keys[state.key_order[group.begin + i]];
            cancel_applied_scripts(shard.store(), key.hash, op.arg(key.arg), &state);
        }
    if (state.atomic_write && state.barrier && state.group_attempt()) {
        // Placement orders the complete local write set. Nothing can add a
        // conflicting holder between here and the exchanges in this turn.
        if (!txn_group_ready(state, shard, op))
            return state.aborted.load(std::memory_order_acquire) ? ScatterTaskResult::Complete
                                                                 : ScatterTaskResult::Defer;
        if (state.group_attempt()->slots.at(shard.id()).absent) {
            // The answer slots start at zero. A miss still owes its usual
            // keymiss events but has no displaced version to retain.
            if (notify) {
                for (uint32_t i = 0; i < group.count; ++i) {
                    const KeyRef& key = state.keys[state.key_order[group.begin + i]];
                    shard.store_find<true>(key.hash, op.arg(key.arg));
                }
            }
            return ScatterTaskResult::Complete;
        }
    } else if (xshard_owner_mutation_phase(state, op) && shard.has_watches()) {
        if (!txn_scatter_write_ready(task, shard, op)) return ScatterTaskResult::Defer;
    }
    // The executor-wide batch prefetch deliberately excludes scatter tasks. Recover their structural
    // advantage here, after routing has made the batch owner-local and before MVCC promotion or the
    // ordinary gather serializes the same storage accesses. Atomic writes prepare capacity first
    // below because that preparation may change table geometry.
    if (!state.atomic_write) prefetch_owner_group(shard.store(), state, group);
#if TOMO_STRICT_BUILD
    // MKOPT3 (item 5): a lean read group carries no membership mask, so its promotion can collapse
    // nothing (atomic_promote_keys returns false for an empty mask, with or without the index):
    // skip the cutoff load and the floor's scan of every thread's cut slots.
    if (!state.atomic_write && !(state.strict_lean != nullptr && !group.membership) &&
        shard.store().atomic_has_records()) {
#else
    // Plain read groups have no membership bits. No record can
    // satisfy their promotion predicate, even with a long pinned list.
    if (!state.atomic_write && group.membership && shard.store().atomic_has_records()) {
#endif
        const uint64_t cleanup_cutoff = state.server->atomic_snapshot();
        const uint64_t floor = state.server->atomic_read_floor();
        if (sort_deref_gathering(state)) {
            SortDerefState& sort = *state.sort_deref;
            shard.store().atomic_promote_keys(
                group.count, group.membership, floor, cleanup_cutoff, [&](uint32_t i) {
                    const SortDerefRequest& request =
                        sort.requests[sort.key_order[group.begin + i]];
                    return std::pair<uint64_t, Slice>{request.hash, sort_deref_key(request)};
                });
        } else {
            shard.store().atomic_promote_keys(
                group.count, group.membership, floor, cleanup_cutoff, [&](uint32_t i) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    const KeyRef& key = state.keys[pos];
                    return std::pair<uint64_t, Slice>{key.hash, op.arg(key.arg)};
                });
        }
    }
    struct ReadEpochGuard {
        FlatStore& store;
        bool bound;
        ReadEpochGuard(FlatStore& store_, uint64_t snapshot, uint64_t origin_conn_id,
                       bool multi_child)
            : store(store_), bound(snapshot != UINT64_MAX || multi_child) {
            // Fan-out reads carry a cut. Keep their binding on the fallthrough;
            // an extra jump here charged every ordinary set/zset gather.
            if (__builtin_expect(bound, true))
                store.atomic_set_read_context(snapshot, origin_conn_id);
        }
        ~ReadEpochGuard() {
            if (bound) store.atomic_clear_read_epoch();
        }
    };
    const uint64_t read_snapshot =
#if TOMO_STRICT_BUILD && !defined(TOMO_STRICT3_READ_PUBLICATION_CUT)
        order::read_collect ? order::read_collect->cut :
                            // A STORE/RMW's input wave belongs to its existing atomic write
            // protocol. Sampling M independently on those owners would tear its
            // inputs (for example SINTERSTORE racing SMOVE). Standalone readers
            // use current M; certified read children use their collected view.
            !(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) &&
                !xshard_owner_mutation_phase(state, op)
            ? state.server->atomic_snapshot()
            :
#endif
            state.snapshot;
    const bool read_latest = state.atomic_direct || (state.atomic_pop && state.phase == 2);
    ReadEpochGuard read_epoch(shard.store(), read_latest ? UINT64_MAX : read_snapshot,
                              state.origin_conn_id, state.multi_child);
    try {
        if (state.atomic_direct)
            return execute_atomic_direct_rename(task, shard, op, execution_owner);
        if (state.atomic_apply) {
            if (state.phase == 2) {
                if (state.kind == Kind::Script)
                    return execute_script_apply(task, shard, op, execution_owner);
                return execute_atomic_apply(task, shard, op, execution_owner);
            }
            const auto prepared = txn_group_read_prepare(state, shard, op);
            if (prepared != TxnGroupRead::Ready)
                return prepared == TxnGroupRead::Wait ? ScatterTaskResult::Defer
                                                      : ScatterTaskResult::Complete;
        }
        if (state.atomic_write) {
            // One owner pass preflights the table, allocates one shard entry, and performs ordinary
            // physical replacements. Per key, the entry records only the displaced pointer.
            const bool copy_record_keys = state.kind == Kind::Del || state.kind == Kind::Unlink;
            FlatStore::SlotPromise promise(shard.store(), copy_record_keys ? 0 : group.count);
            if (!promise) {
                group.error = WorkError::InsertFailed;
                state.aborted.store(true, std::memory_order_release);
                return ScatterTaskResult::Complete;
            }
            const uint32_t owner_slot = state.server->executor_slot(execution_owner);
            if (owner_slot >= state.owner_slots) std::abort();
            auto* owner_refs = &state.owner_record_refs[owner_slot].nodes;
            uint64_t record_key_bytes = 0;
            if (copy_record_keys) {
                for (uint32_t i = 0; i < group.count; i++) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    record_key_bytes += op.arg(state.keys[pos].arg).n;
                }
            }
            void* pending_entry = shard.store().atomic_prepare_group(
                &state, group.begin, group.count, publish_epoch(state), &state.record_refs,
                publish_aborted(state), state.origin_conn_id, owner_refs, group.membership,
                copy_record_keys, record_key_bytes);
            if (!pending_entry) {
                group.error = WorkError::Oom;
                state.aborted.store(true, std::memory_order_release);
                return ScatterTaskResult::Complete;
            }
            uint32_t installed = 0;
            size_t parked_bytes = 0;
            size_t installed_bytes = 0;
            if (state.aborted.load(std::memory_order_acquire)) {
                shard.store().atomic_discard_group(pending_entry);
                return ScatterTaskResult::Complete;
            }
            prefetch_owner_group(shard.store(), state, group);
            // MSETNX tests the pre-command state. Duplicate keys in one command are not an
            // existence failure (Redis installs the last supplied value); probing after the first
            // physical exchange would see our own still-private candidate because the entry is
            // intentionally linked only after the complete shard pass. Preflight every local key
            // before any exchange, then materialize the whole candidate span.
            // The gate above already placed the claims. A retry can still be
            // needed here for a preceding ticket that is not yet visible.
            if (state.barrier) {
                for (uint32_t i = 0; state.kind != Kind::Mset && i < group.count; i++) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    const KeyRef& key = state.keys[pos];
                    if (!txn_group_touch(state, shard, key.hash, op.arg(key.arg), false)) {
                        shard.store().atomic_discard_group(pending_entry);
                        return state.aborted.load(std::memory_order_acquire)
                                   ? ScatterTaskResult::Complete
                                   : ScatterTaskResult::Defer;
                    }
                    if (state.kind == Kind::Msetnx &&
                        (notify ? shard.store_find<true>(key.hash, op.arg(key.arg))
                                : shard.store().find(key.hash, op.arg(key.arg)))) {
                        state.aborted.store(true, std::memory_order_release);
                        shard.store().atomic_discard_group(pending_entry);
                        return ScatterTaskResult::Complete;
                    }
                    // This lookup ends a lapsed key, as in Redis. If the write displaced it
                    // and another owner then refused, it would go back and be counted twice.
                    shard.store().reap_lapsed(key.hash, op.arg(key.arg));
                }
            }
            // Atomic string installs bypass FlatStore::insert(). Keep the common path to one
            // predicted-cold gate; only an enabled n class performs the visibility probes. The
            // records remain on the scatter sidecar and are discarded if the group later aborts.
            if (notify && __builtin_expect(notify_flat_enabled(&shard, NOTIFY_NEW), false) &&
                (state.kind == Kind::Mset || state.kind == Kind::Msetnx)) {
                // Only the new-key event is unique. Preserve every assignment
                // in the install span, including the last value of a repeated key.
                const auto* order = state.key_order + group.begin;
                uint32_t count = group.count;
                std::vector<uint32_t> first;
                if (count > 1) {
                    try {
                        first.assign(order, order + count);
                        count = first_key_positions(first.data(), count, [&](uint32_t pos) {
                            return op.arg(state.keys[pos].arg);
                        });
                        order = first.data();
                    } catch (const std::bad_alloc&) {
                        group.error = WorkError::Oom;
                        state.aborted.store(true, std::memory_order_release);
                        shard.store().atomic_discard_group(pending_entry);
                        return ScatterTaskResult::Complete;
                    }
                }
                for (uint32_t i = 0; i < count; ++i) {
                    const KeyRef& key = state.keys[order[i]];
                    const Slice key_slice = op.arg(key.arg);
                    if (!shard.store().atomic_find_tracked(key.hash, key_slice))
                        notify_record(shard, op, NOTIFY_NEW, NotifyEventId::New, key_slice);
                }
            }
            // Admission may evict. Complete it before installing ANY candidate: this group's
            // entry is still unlinked, so victim selection cannot yet recognize its objects.
            if (state.kind == Kind::Mset || state.kind == Kind::Msetnx) {
                uint32_t admitted = 0;
                for (; admitted < group.count; admitted++) {
                    const uint32_t pos = state.key_order[group.begin + admitted];
                    KeyRef& key = state.keys[pos];
                    if (!key.key_anchor) {
                        key.key_anchor =
                            xshard_make_atomic_string(shard, op.arg(key.arg), op.arg(key.arg + 1));
                        key.stable_object = key.key_anchor;
                    }
                    if (!key.key_anchor) {
                        group.error = WorkError::Oom;
                        break;
                    }
                    bool over_budget = false;
                    if (!promise.admit(key.hash, op.arg(key.arg), key.key_anchor, &over_budget)) {
                        group.error = over_budget ? WorkError::Maxmemory : WorkError::Oom;
                        break;
                    }
                }
                if (admitted != group.count) {
                    for (uint32_t i = 0; i < admitted; i++) {
                        const uint32_t pos = state.key_order[group.begin + i];
                        shard.store().atomic_unadmit(state.keys[pos].key_anchor);
                    }
                    state.aborted.store(true, std::memory_order_release);
                    shard.store().atomic_discard_group(pending_entry);
                    return ScatterTaskResult::Complete;
                }
            }
            const bool unclaimed =
                state.kind == Kind::Mset && !state.multi_child && !state.group_attempt();
            for (uint32_t i = 0; i < group.count; i++) {
                const uint32_t pos = state.key_order[group.begin + i];
                KeyRef& key = state.keys[pos];
                const Slice key_slice = op.arg(key.arg);
                if (state.kind == Kind::Del || state.kind == Kind::Unlink) {
                    // Resolve before exchanging. A wounded tombstone can leave
                    // a live predecessor parked behind an empty physical slot.
                    KvObj* visible = notify ? shard.store_find<true>(key.hash, key_slice)
                                            : shard.store().find(key.hash, key_slice);
                    state.status[pos] = visible != nullptr;
                    // DEL installs no object of its own. atomic_install_group copies key identity
                    // into this owner span's packed record tail before the record is published.
                    KvObj* old = shard.store().atomic_install_group(pending_entry, key.hash,
                                                                    key_slice, nullptr);
                    if (old) parked_bytes += kvobj_size(old);
                    if (!visible)
                        notify_state_over(shard, notify ? &op : nullptr, key.hash, key_slice,
                                          shard.store().atomic_state_before(key.hash, key_slice, old));
                    installed++;
                    continue;
                }
                KvObj* value = key.key_anchor;
                if (!value || key.stable_object != value) std::abort();
                KvObj* old =
                    shard.store().atomic_install_group(pending_entry, key.hash, key_slice, value);
                if (old) {
                    parked_bytes += shard.store().atomic_displaced_bytes(*old);
                    if (unclaimed)
                        notify_mset_displaced(shard, pending_entry, key.hash, key_slice, old);
                }
                if (!unclaimed)
                    notify_displaced(shard, notify ? &op : nullptr, key.hash, key_slice, old);
                installed_bytes += shard.store().atomic_installed_bytes();
                key.key_anchor = nullptr;
                installed++;
            }
            if (installed) {
                shard.store().atomic_finish_group_install(parked_bytes, installed_bytes);
                shard.store().atomic_publish_group(pending_entry,
                                                   state.kind == Kind::Script || state.multi_child);
                note_owner_record_install(state, *owner_refs);
            } else {
                shard.store().atomic_discard_group(pending_entry);
            }
            return ScatterTaskResult::Complete;
        }

        const bool pending_reads = shard.store().atomic_has_records();
#if TOMO_STRICT_BUILD
        if (__builtin_expect(state.strict_lean != nullptr, false))
            return strict_lean_gather(state, group, shard, op, notify);
#endif
        if (__builtin_expect(atomic_tripwire_enabled(), false))
            xshard_tripwire_fragment_execute(task, shard, op, !pending_reads,
                                             read_latest ? UINT64_MAX : read_snapshot);
        auto find_value = [&](uint64_t hash, Slice key, bool read_lookup = false) {
            KvObj* object = pending_reads ? shard.store().atomic_find_tracked(hash, key)
                                          : (notify ? shard.store_find<true>(hash, key)
                                                    : shard.store().find(hash, key));
            if (read_lookup) shard.note_keyspace_read(object);
            return object;
        };

        // SORT's BY and GET waves have concrete keys but no argv positions. Each request is executed
        // only by its routed owner, under the ReadEpochGuard and PinnedNowMs installed above.
        if (sort_deref_gathering(state)) {
            SortDerefState& sort = *state.sort_deref;
#if !TOMO_STRICT_BUILD
            sort_visit(state, shard, group);
#endif
            for (uint32_t i = 0; i < group.count; i++) {
                SortDerefRequest& request = sort.requests[sort.key_order[group.begin + i]];
                const Slice key = sort_deref_key(request);
                state.server->note_sort_deref_lookup();
                KvObj* object = find_value(request.hash, key, true);
                if (!object) continue;
                if (!request.field.empty()) {
                    if (!object->is_type(Type::Hash)) continue;
                    const Slice field(request.field.data(),
                                      static_cast<uint32_t>(request.field.size()));
                    Slice value;
                    if (!hash_field_value_ro(object, field, value)) continue;
                    if (shard.store().field_expire_count() &&
                        hash_ttl_field_lapsed(object, field, shard.now_ms()))
                        continue;
                    request.value.assign(value.p, value.n);
                    request.present = true;
                    continue;
                }
                if (!object->is_type(Type::String)) continue;
                if (object->is_int()) {
                    char integer[24];
                    request.value.assign(integer, i64_to_dec(integer, object->int_value()));
                } else {
                    KvObjRawReadBuffer raw;
                    const Slice value = kvobj_string_value(object, raw);
                    request.value.assign(value.p, value.n);
                }
                request.present = true;
            }
            return ScatterTaskResult::Complete;
        }

        // MGET is the read-heavy matrix cell. Specialize its loop once per owner task so the
        // no-pending arm is byte-for-byte the ordinary FlatStore lookup, with no per-key selector.
        if (state.phase != 2 && state.kind == Kind::Mget) {
            const uint32_t cutover = shard.zc_min();
            // A child can be followed by CONFIG SET 0 in the same EXEC.
            // Holding its loans to EXEC retirement would make the drain circular.
            const bool lend =
                cutover && task.client && !task.client->is_tls() && !state.multi_child;
            auto gather = [&]<bool Tracked, bool Notify>() __attribute__((noinline)) {
                GatherSpace space(group);
                for (uint32_t i = 0; i < group.count; i++) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    const KeyRef& key = state.keys[pos];
                    KvObj* object;
                    if constexpr (Tracked)
                        object = shard.store().atomic_find_tracked(key.hash, op.arg(key.arg));
                    else if constexpr (Notify)
                        object = shard.store_find<true>(key.hash, op.arg(key.arg));
                    else
                        object = shard.store().find(key.hash, op.arg(key.arg));
                    shard.note_keyspace_read(object);
                    if (!object || static_cast<Type>(object->type) != Type::String) continue;
                    ValueSlot& slot = group.cell[i];
                    if (object->is_int() || !lend) {
                        gather_copy(state, group, space, slot, *object);
                        continue;
                    }
                    KvObjRawReadBuffer raw;
                    const Slice value = kvobj_string_value(object, raw);
                    if (value.n < cutover) {
                        gather_bytes(state, group, space, slot, value);
                    } else {
                        slot.len = value.n;
                        shard.store().borrow(value.p);
                        slot.ptr = value.p;
                        slot.shard = shard.id();
                        slot.kind = ValueKind::Borrow;
                    }
                }
            };
            if (pending_reads)
                gather.template operator()<true, false>();
            else if (notify)
                gather.template operator()<false, true>();
            else
                gather.template operator()<false, false>();
            return ScatterTaskResult::Complete;
        }

        if (state.kind == Kind::Xread && state.phase == 2) {
            // Nothing for a client that waits at several streams: it is put down here.
            for (uint32_t i = 0; i < group.count; i++)
                if (!blocking_register_here(shard, *state.blocking_origin,
                                            state.key_order[group.begin + i]))
                    group.error = WorkError::Oom;
            return ScatterTaskResult::Complete;
        }
        if (state.kind == Kind::Xread) {
            const bool unit = blocking_is_unit(state.blocking_origin);
            for (uint32_t i = 0; i < group.count; i++) {
                const uint32_t pos = state.key_order[group.begin + i];
                const KeyRef& key = state.keys[pos];
                StreamID cursor{};
                StreamID upper{};
                bool latest = false;
                bool bounded = false;
                KvObj* stream = nullptr;
                if (unit) {
                    stream = shard.notify_carrier()
                                 ? shard.store_find<true>(key.hash, op.arg(key.arg))
                                 : shard.store_find<false>(key.hash, op.arg(key.arg));
                    // Once for the check of the types and once for the content. The end of the time is no lookup.
                    if (!blocking_last_look(state.blocking_origin)) {
                        shard.note_keyspace_read(stream);
                        shard.note_keyspace_read(stream);
                    }
                    if (!blocking_unit_cursor(state.blocking_origin, pos, stream, cursor)) {
                        state.status[pos] = static_cast<uint8_t>(WorkError::Corrupt);
                        continue;
                    }
                } else if (state.blocking_origin) {
                    if (!blocking_stream_bounds(state.blocking_origin, pos, cursor, upper,
                                                bounded)) {
                        state.status[pos] = static_cast<uint8_t>(WorkError::Corrupt);
                        continue;
                    }
                } else if (!stream_parse_xread_id(op.arg(state.xread_first_id + pos), cursor,
                                                  latest)) {
                    state.status[pos] = static_cast<uint8_t>(WorkError::Corrupt);
                    continue;
                }
                ObjectImage& image = state.images[pos];
                if (state.blocking_origin && !unit) {
                    if (const std::vector<uint8_t>* captured =
                            blocking_stream_captured_payload(state.blocking_origin, pos)) {
                        try {
                            image.payload = *captured;
                        } catch (const std::bad_alloc&) {
                            state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                            continue;
                        }
                        image.present = true;
                        continue;
                    }
                }
                bool found = unit;  // `stream`, and where it is read from
#if TOMO_STRICT_BUILD
                // The first look of a client that is going to wait (blocking_prepare).
                if (BlockingState* waits = latest && state.multi_child
                                               ? multi_blocking_origin(state.multi_parent)
                                               : nullptr) {
                    stream = shard.notify_carrier()
                                 ? shard.store_find_read<true>(key.hash, op.arg(key.arg))
                                 : shard.store_find_read<false>(key.hash, op.arg(key.arg));
                    if (!blocking_settle_cursor(*waits, pos, stream, cursor)) {
                        state.status[pos] = static_cast<uint8_t>(WorkError::Corrupt);
                        continue;
                    }
                    found = true;
                }
#endif
                const StreamReadResult read =
                    found ? stream_xread_collect(stream, cursor, false, state.xread_count,
                                                image.payload)
                         : stream_xread_gather(shard, op.arg(key.arg), key.hash, cursor, latest,
                                               state.xread_count, image.payload,
                                               bounded ? &upper : nullptr);
                image.present = read == StreamReadResult::Ready;
                if (read == StreamReadResult::WrongType) {
                    // (At the end of its time a client that waits finds nothing in a key of another type.)
                    const BlockingState* waits = state.blocking_origin;
#if TOMO_STRICT_BUILD
                    if (state.multi_child) waits = multi_blocking_origin(state.multi_parent);
#endif
                    if (!blocking_last_look(waits))
                        state.status[pos] = static_cast<uint8_t>(WorkError::WrongType);
                } else if (read == StreamReadResult::Oom)
                    state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                else if (read == StreamReadResult::Corrupt)
                    state.status[pos] = static_cast<uint8_t>(WorkError::Corrupt);
            }
            return ScatterTaskResult::Complete;
        }

        // Atomic apply still needs complete candidates for MVCC. The default lane carries only
        // source type/emptiness plus the selected element; destination hop one is a type probe.
        // Hop two below mutates each live owner instead of replaying stale collection images.
        if (state.phase != 2 && !state.atomic_apply && is_element_mover(state.kind)) {
            for (uint32_t i = 0; i < group.count; i++) {
                const uint32_t pos = state.key_order[group.begin + i];
                const KeyRef& key = state.keys[pos];
                KvObj* object = find_value(key.hash, op.arg(key.arg));
                ObjectImage& image = state.images[pos];
                if (object) {
                    image.present = true;
                    image.type = static_cast<Type>(object->type);
                    if (image.type == Type::List || image.type == Type::Set)
                        image.entries = CollectionRef(object).entries();
                }
                if (pos != 0) continue;

                if (state.kind == Kind::Smove) {
                    bool contains = false;
                    const XshardElementResult probed =
                        xshard_set_contains(object, op.arg(3), contains);
                    if (probed == XshardElementResult::Oom)
                        state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                    state.final_integer = contains ? 1 : 0;
                    continue;
                }
                if (!object || image.type != Type::List || !image.entries) continue;
                ResultHeap* result = ensure_result(state);
                if (!result) {
                    state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                    continue;
                }
                const XshardElementResult probed =
                    xshard_peek_list(object, state.from_left, result->bulk);
                if (probed == XshardElementResult::Oom)
                    state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
            }
            // Admit a DENYOOM mover on every participating owner before hop two
            // changes anything. An over-budget shard evicts or refuses, like Redis.
            if (__builtin_expect(op.spec->flags & CmdFlags::DenyOom, false))
                admit_denyoom_mover(shard, op, state, group);
            return ScatterTaskResult::Complete;
        }

        if (state.phase == 2) {                    /* TOMO_TOOL_ANCHOR lottery-move-remove */
            if (is_atomic_pop_kind(state.kind)) {  // of an EXEC
                (void)live_pop(state, shard, op, state.key_order[group.begin]);
                return ScatterTaskResult::Complete;
            }
            if (!state.atomic_apply && is_plain_hop_kind(state.kind))
                return execute_plain_element_mover(task, shard, op);
            for (uint32_t i = 0; i < group.count; i++) {
                const uint32_t pos = state.key_order[group.begin + i];
                const KeyRef& key = state.keys[pos];
                bool plain_active = false;
                if (shard.store().atomic_needs_version(key.hash, op.arg(key.arg))) {
                    const WorkError prepared =
                        begin_plain_version(*state.server, shard, op.arg(key.arg), key.hash,
                                            UINT64_MAX, state.origin_conn_id);
                    if (prepared != WorkError::None) {
                        state.status[pos] = static_cast<uint8_t>(prepared);
                        continue;
                    }
                    plain_active = true;
                }
                const bool watch_present =
                    shard.has_watches() && shard.store().find_and_leave(key.hash, op.arg(key.arg));
                WorkError result;
                if (state.kind == Kind::Msetnx) {
                    result = store_xstring_selected(notify, shard, op.arg(key.arg), key.hash,
                                                    op.arg(key.arg + 1));
                } else if (state.kind == Kind::Bitop) {
                    const ObjectImage& image = state.apply[pos];
                    if (!image.present) {
                        if (notify)
                            notify_erase_image(shard, key.hash, op.arg(key.arg), true);
                        else
                            shard.store().erase_resident(key.hash, op.arg(key.arg));
                        result = WorkError::None;
                    } else {
                        // BITOP overwrites the destination like SET: TTL cleared (-1), and the
                        // result must stay raw bytes -- never integer-encoded -- so GET
                        // round-trips exactly. Positional args: expire_at_ms BEFORE
                        // integer_encode (a bare `false` here lands in expire_at_ms as
                        // "expired at epoch 0" and stores a dead key).
                        result = store_xstring_selected(
                            notify, shard, op.arg(key.arg), key.hash,
                            Slice(reinterpret_cast<const char*>(image.payload.data()),
                                  static_cast<uint32_t>(image.payload.size())),
                            -1, false);
                    }
                } else if (state.kind == Kind::Pfmerge) {
                    const ObjectImage& image = state.apply[pos];
                    const Slice value(reinterpret_cast<const char*>(image.payload.data()),
                                      static_cast<uint32_t>(image.payload.size()));
                    // PFMERGE is a string command even though its bytes are structured. Hop two
                    // installs through the same string funnel as SET and preserves destination TTL.
                    result =
                        store_xstring_selected(notify, shard, op.arg(key.arg), key.hash, value,
                                               image.expire_at_ms, false, image.reserve_ttl_slot);
                } else {
                    const bool suppress_del =
                        ((state.kind == Kind::Rename || state.kind == Kind::Renamenx) &&
                         pos == 0) ||
                        ((state.kind == Kind::Bitop || is_store_setop(state.kind) ||
                          is_store_zsetop(state.kind) ||
                          (is_geo_kind(state.kind) && state.geo_store) ||
                          state.kind == Kind::Zrangestore ||
                          (state.kind == Kind::Sort && state.sort_options.store)) &&
                         pos == 0);
                    result = apply_image_selected(notify, shard, op.arg(key.arg), key.hash,
                                                  state.apply[pos], suppress_del);
                }
                state.status[pos] = static_cast<uint8_t>(result);
                if (result == WorkError::None && shard.has_watches() &&
                    (state.kind == Kind::Msetnx || watch_present || state.apply[pos].present))
                    watch_record_modified(shard, op.arg(key.arg));
                if (plain_active) shard.store().atomic_finish_plain();
            }
            return ScatterTaskResult::Complete;
        }

        switch (state.kind) {
            case Kind::AllShards: {
#if TOMO_STRICT_BUILD
                // FLUSHDB/FLUSHALL and other all-shard writes: shard epoch.
                if (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))
                    shard.store().strict_mark_epoch();
#endif
                auto foreign_read_scope = shard.store().foreign_read_poison_guard(
                    (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) != 0);
                // FLUSH remains outside the atomic command set. On a recorded shard, install one
                // owner-local tombstone cut first so clear() cannot free a protected predecessor.
                // Allocation happens before the ticket or any relink; OOM retries are deferrable.
                if ((op.cmd_name().eq_icase("flushdb") || op.cmd_name().eq_icase("flushall")) &&
                    !shard.watch_flush(op.cmd_name().eq_icase("flushdb") ? op.physical_db : -1))
                    return ScatterTaskResult::Retry;
                if (op.cmd_name().eq_icase("config")) {
                    if (!command_config_set_part(shard, op, state.multi_child))
                        return ScatterTaskResult::Defer;
                } else {
                    op.spec->handler(shard, op);
                }
                return ScatterTaskResult::Complete;
            }
            case Kind::DebugReload:
            case Kind::DebugLoadAof:
                return reload_shard(state, group, shard);
            case Kind::DebugBorrowCount:
                // Cold, owner-thread inspection of the registry's existing exact reference count.
                // No publication counter or ordinary borrow/reply-path work is needed.
                state.exact_sum.fetch_add(shard.store().outstanding_borrows(),
                                          std::memory_order_relaxed);
                return ScatterTaskResult::Complete;
            case Kind::Swapdb: {
#if TOMO_STRICT_BUILD
                // Every invocation, including the deferred ones around the map publication.
                shard.store().strict_mark_epoch();
#endif
                if (!group.swap_ready) {
                    group.swap_ready = true;
                    state.swap_ready_count.fetch_add(1, std::memory_order_acq_rel);
                }
                if (state.swap_ready_count.load(std::memory_order_acquire) != state.nsub)
                    return ScatterTaskResult::Defer;
                if (shard.id() == 0 && !state.swap_done.load(std::memory_order_acquire)) {
                    // Snapshot and map publication share an admission edge. A snapshot keeps
                    // its captured mapping throughout all owner freeze/mark/capture phases.
                    std::lock_guard lock(state.server->shape_transition_mutex());
                    if (state.server->snapshot().in_progress()) return ScatterTaskResult::Defer;
                    state.swap_succeeded =
                        multidb_commit_swap(*state.server, shard, op, state.origin_conn_id);
                    if (!state.swap_succeeded) group.error = WorkError::Oom;
                    state.swap_done.store(true, std::memory_order_release);
                }
                if (!state.swap_done.load(std::memory_order_acquire))
                    return ScatterTaskResult::Defer;
                uint8_t first = 0, second = 0;
                multidb_parse_index(op.arg(1), state.server->cfg().databases, first);
                multidb_parse_index(op.arg(2), state.server->cfg().databases, second);
                if (state.swap_succeeded) shard.watch_database_swap(first, second);
                return ScatterTaskResult::Complete;
            }
            case Kind::DatabaseInfo:
                if (!group.aux) group.aux = new GroupAux;
                if (!group.aux->database_stats)
                    group.aux->database_stats = std::make_unique<DatabaseStatsTable>();
                multidb_stats(shard, *group.aux->database_stats);
                return ScatterTaskResult::Complete;
            case Kind::DbsizeExact:
                state.exact_sum.fetch_add(multidb_size(shard, op.physical_db,
#if TOMO_STRICT_BUILD
                                                       read_snapshot),
#else
                                                       state.snapshot),
#endif
                                          std::memory_order_relaxed);
                return ScatterTaskResult::Complete;
            case Kind::Mget:
                std::abort();  // handled by the owner-hoisted arm above
            case Kind::Mset: {
                // A single-shard MSET reaches this general path instead of the
                // same-owner shortcut only because the IO prebuilt a value above the prebuild
                // cutoff (foreign_external). The shortcut runs under a foreign-read scope over all
                // of its keys (xshard_plain_prepare), which holds local readers back until the last
                // key is installed; without it a local MGET could see the keys half-applied. Open
                // the same scope over this one group's keys while local reads are armed.
                const bool hold_local_readers =
                    state.nsub == 1 && group.count > 1 && shard.store().read_local_enabled();
                const auto group_key_hash = [&](uint32_t index) {
                    return state.keys[state.key_order[group.begin + index]].hash;
                };
                if (hold_local_readers)
                    shard.store().foreign_read_scope_open_span(group.count, group_key_hash);
                for (uint32_t i = 0; i < group.count; i++) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    KeyRef& key = state.keys[pos];
                    bool plain_active = false;
                    if (shard.store().atomic_needs_version(key.hash, op.arg(key.arg))) {
                        const WorkError prepared =
                            begin_plain_version(*state.server, shard, op.arg(key.arg), key.hash,
                                                UINT64_MAX, state.origin_conn_id);
                        if (prepared != WorkError::None) {
                            state.status[pos] = static_cast<uint8_t>(prepared);
                            continue;
                        }
                        plain_active = true;
                    }
                    if (key.key_anchor) {
                        const auto result = notify
                                                ? shard.store_insert<true>(key.hash, key.key_anchor)
                                                : shard.store().insert(key.hash, key.key_anchor);
                        if (result == FlatStore::InsertResult::Inserted) {
                            key.key_anchor = nullptr;
                            state.status[pos] = static_cast<uint8_t>(WorkError::None);
                        } else {
                            state.status[pos] =
                                static_cast<uint8_t>(result == FlatStore::InsertResult::MaxmemoryOom
                                                         ? WorkError::Maxmemory
                                                         : WorkError::InsertFailed);
                        }
                    } else {
                        state.status[pos] = static_cast<uint8_t>(store_xstring_selected(
                            notify, shard, op.arg(key.arg), key.hash, op.arg(key.arg + 1)));
                    }
                    if (plain_active) shard.store().atomic_finish_plain();
                }
                if (hold_local_readers)
                    shard.store().foreign_read_scope_close_span(group.count, group_key_hash);
                return ScatterTaskResult::Complete;
            }
            case Kind::Del:
            case Kind::Unlink:
                for (uint32_t i = 0; i < group.count; i++) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    const KeyRef& key = state.keys[pos];
                    bool plain_active = false;
                    if (shard.store().atomic_needs_version(key.hash, op.arg(key.arg))) {
                        const WorkError prepared =
                            begin_plain_version(*state.server, shard, op.arg(key.arg), key.hash,
                                                UINT64_MAX, state.origin_conn_id);
                        if (prepared != WorkError::None) {
                            group.error = prepared;
                            continue;
                        }
                        plain_active = true;
                    }
                    state.status[pos] = notify ? shard.store_erase<true>(key.hash, op.arg(key.arg))
                                               : shard.store().erase(key.hash, op.arg(key.arg));
                    if (plain_active) shard.store().atomic_finish_plain();
                }
                return ScatterTaskResult::Complete;
            case Kind::Exists:
            case Kind::Touch: {
                LookupNoTouch no_touch(shard.store(), state.kind == Kind::Exists);
                for (uint32_t i = 0; i < group.count; i++) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    const KeyRef& key = state.keys[pos];
                    state.status[pos] = find_value(key.hash, op.arg(key.arg), true) != nullptr;
                }
                return ScatterTaskResult::Complete;
            }
            case Kind::RandomKey:
                if (state.multi_child && state.nsub > 1 && state.selected == UINT32_MAX) {
                    group.random_weight = shard.store().database_keys(op.physical_db);
                    return ScatterTaskResult::Complete;
                }
                if (!group.aux) group.aux = new GroupAux;
#if TOMO_STRICT_BUILD
                if (state.strict_random_probe) {
                    // BUGS15: one owner invocation at the read cut. A miss fails this optimistic
                    // attempt (its single participant then fails validation): never a nil reply.
                    if (!shard.store().random_probe(group.aux->randomkey, op.physical_db)) {
                        // Probe mode is requested only for the strict single-reply reader, whose
                        // participant always collects (multi_execute.inc): a miss must fail it.
                        if (!order::read_collect) std::abort();
                        order::read_collect->failed = true;
                    }
                    return ScatterTaskResult::Complete;
                }
#endif
                // Use the parent's read context, including private versions and the pinned
                // expiry instant. Only a probe miss can need the resumable walk.
                if (!shard.store().random_live(group.aux->randomkey, op.physical_db))
                    return ScatterTaskResult::Retry;
                if (state.multi_child && state.probe_retries && group.aux->randomkey.seen)
                    group.aux->randomkey.seen = std::max<uint64_t>(
                        group.aux->randomkey.seen, shard.store().database_keys(op.physical_db));
                return ScatterTaskResult::Complete;
            case Kind::Keys: {
                if (!group.aux) group.aux = new GroupAux;
                const Slice pattern = op.arg(1);
                // KEYS * lists every name, the empty one too: the matcher is not asked.
                const bool all = command_glob_all(pattern);
                const auto started = slices::clock_ns();
                const auto n = slices::targets[slices::Keys].issue(UINT32_MAX, slices::grant);
                uint64_t progress[2]{};
#if TOMO_STRICT_BUILD
                const uint64_t cut = read_snapshot;
#else
                const uint64_t cut = state.snapshot;
#endif
                // Only the homes where this database has a key, if it is sparse in the table.
                group.scan_cursor = shard.store().atomic_list_keys(
                    op.physical_db, group.scan_cursor, n, cut, progress, [&](Slice key) {
                        if (all || command_glob_match(pattern, key))
                            group.aux->keys_result.emplace_back(key.p, key.n);
                    });
                slices::Measurement{slices::Keys, progress[0]}.finish(started, slices::clock_ns());
                if (group.scan_cursor) return ScatterTaskResult::Retry;
                // Every name is now owned by keys_result. No later merge
                // or retry can visit this participant at the old cut.
                if (state.shard_scoped) {
                    std::atomic_ref(group.cut_released).store(1, std::memory_order_release);
                    state.server->note_atomic_snapshot_complete(state.owner_io);
                }
                return ScatterTaskResult::Complete;
            }
            case Kind::Msetnx:
                for (uint32_t i = 0; i < group.count; i++) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    const KeyRef& key = state.keys[pos];
                    if (find_value(key.hash, op.arg(key.arg)))
                        state.values[pos].kind = ValueKind::Inline;
                }
                return ScatterTaskResult::Complete;
            case Kind::Lmpop:
            case Kind::Zmpop:
                for (uint32_t i = 0; i < group.count; i++) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    const KeyRef& key = state.keys[pos];
                    KvObj* object = find_value(key.hash, op.arg(key.arg));
                    ObjectImage& probe = state.images[pos];
                    if (!object) continue;
                    probe.present = true;
                    probe.type = static_cast<Type>(object->type);
                    const Type wanted = state.kind == Kind::Lmpop ? Type::List : Type::Zset;
                    if (probe.type == wanted) probe.entries = CollectionRef(object).entries();
                }
                return ScatterTaskResult::Complete;
            case Kind::Rename:
            case Kind::Renamenx:
            case Kind::Copy:
                if (state.atomic_apply) {
                    for (uint32_t i = 0; i < group.count; i++) {
                        const uint32_t pos = state.key_order[group.begin + i];
                        const KeyRef& key = state.keys[pos];
                        KvObj* object = find_value(key.hash, op.arg(key.arg),
                                                   state.kind == Kind::Copy && pos == 0);
                        ObjectImage& image = state.images[pos];
                        if (!object) continue;
                        image.present = true;
                        image.type = static_cast<Type>(object->type);
                        image.expire_at_ms = object->expire_at_ms();

                        // The destination image is needed only for its existence verdict. A
                        // string source can be cloned directly for the destination and carried as
                        // an unlinked object, while collections retain the generic image path.
                        if (pos != 0) continue;
                        if (image.type != Type::String ||
                            state.keys[1].shard != uint32_t(shard.id())) {
                            if (!serialize_object(object, image))
                                state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                            continue;
                        }
                        KeyRef& destination = state.keys[1];
                        KvObjRawReadBuffer raw;
                        const bool reserve_ttl_slot =
                            state.kind != Kind::Copy && object->has_ttl_slot();
                        KvObj* clone =
                            object->is_int()
                                ? kvobj_new_int(op.arg(destination.arg), object->int_value(),
                                                image.expire_at_ms, reserve_ttl_slot)
                                : xshard_make_string(
                                      op.arg(destination.arg), kvobj_string_value(object, raw),
                                      image.expire_at_ms, false, reserve_ttl_slot, &shard.store());
                        if (!clone) {
                            state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                            continue;
                        }
                        destination.stable_object = clone;
                        destination.key_anchor = clone;
                    }
                    return ScatterTaskResult::Complete;
                }
                [[fallthrough]];
            default: {
                std::vector<GatherPart> parts;
                const bool sliced = may_go_on_in_slices(state);
                for (uint32_t i = 0; i < group.count; i++) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    const KeyRef& key = state.keys[pos];
                    // SORT expands a zset source in place before reading it (see
                    // zset_sort_promote). This runs on the OWNER of that key, the only thread
                    // allowed to mutate it, and BEFORE find_value so the image is taken from the
                    // promoted object: the source sits at key 1 when STORE moved the destination
                    // into key 0, and at key 0 otherwise.
                    const bool sort_source =
                        state.kind == Kind::Sort && pos == (state.sort_options.store ? 1u : 0u);
                    if (sort_source) {
                        zset_sort_promote(shard, key.hash, op.arg(key.arg), notify);
#if !TOMO_STRICT_BUILD
                        sort_keep_source(state, shard, key.hash);
#endif
                    }
                    const bool source_read =
                        state.kind == Kind::Pfcount || state.kind == Kind::Pfmerge ||
                        state.kind == Kind::Lcs || (state.kind == Kind::Bitop && pos != 0) ||
                        (is_plain_setop(state.kind) || state.kind == Kind::Sintercard) ||
                        (is_store_setop(state.kind) && pos != 0) ||
                        (is_plain_zsetop(state.kind) || state.kind == Kind::Zintercard) ||
                        (is_store_zsetop(state.kind) && pos != 0) ||
                        (state.kind == Kind::Zrangestore && pos != 0) ||
                        (state.kind == Kind::Sort && sort_source) ||
                        (is_geo_kind(state.kind) && pos == (state.geo_store ? 1u : 0u));
                    KvObj* object = find_value(key.hash, op.arg(key.arg), source_read);
                    // The MVCC probe bypasses FlatStore's notification sink.
                    // Preserve the source read's keymiss when an atomic STORE
                    // encounters absence (including a retained tombstone).
                    if (notify && pending_reads && source_read && !object)
                        notify_flat_emit(&shard, NOTIFY_KEY_MISS, NotifyEventId::Keymiss,
                                         op.arg(key.arg));
                    // A retained pre-image belongs to its record. Never
                    // fold a previous move into it or debit the live store
                    // for changes to a historical wrapper.
                    if (object && is_element_mover(state.kind) &&
                        (object->is_type(Type::Set) || object->is_type(Type::List)) &&
                        shard.store().find_resident(key.hash, op.arg(key.arg)) != object) {
                        auto& image = state.images[pos];
                        if (!serialize_object(object, image))
                            state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                        image.expanded = false;  // ordinary encoded mover input
                        continue;
                    }
                    if ((state.kind == Kind::Lmove || state.kind == Kind::Rpoplpush) &&
                        !op.arg(1).key_mem_eq(op.arg(2)) && object && object->is_type(Type::List) &&
                        CollectionRef(object).encoding() == CollectionEncoding::Deque) {
                        auto& image = state.images[pos];
                        image.present = image.expanded = true;
                        image.type = Type::List;
                        image.entries = CollectionRef(object).entries();
                        if (pos == 0) {
                            auto* result = ensure_result(state);
                            if (!result ||
                                xshard_peek_list(object, state.from_left, result->bulk) !=
                                    XshardElementResult::Ok) {
                                state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                                continue;
                            }
                        }
                        if (pos || image.entries > 1) {
                            auto& ref = state.keys[pos];
                            if (!xshard_list_candidate(shard, object, ref.key_anchor))
                                state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                            ref.stable_object = ref.key_anchor;
                        }
                        continue;
                    }
                    if (state.kind == Kind::Smove && object && object->is_type(Type::Set) &&
                        CollectionRef(object).encoding() == CollectionEncoding::Hashtable) {
                        auto& image = state.images[pos];
                        image.present = image.expanded = true;
                        image.type = Type::Set;
                        image.entries = CollectionRef(object).entries();
                        xshard_set_contains(object, op.arg(3), image.member_present);
                        const bool add = pos != 0;
                        if (image.member_present != add && (add || image.entries > 1) &&
                            !op.arg(1).key_mem_eq(op.arg(2))) {
                            auto& ref = state.keys[pos];
                            if (!xshard_set_candidate(shard, object, op.arg(3), add,
                                                      ref.key_anchor))
                                state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                            ref.stable_object = ref.key_anchor;
                        }
                        continue;
                    }
                    if (sliced && pin_for_gather(state.kind, object, state.images[pos], parts))
                        continue;
                    if (!serialize_object(object, state.images[pos])) {
                        state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                        break;
                    }
                    // General forms that read no derived key can finish immediately on this
                    // executor. Actual dereferences are expanded only after this source wave and
                    // reduced after their owner-grouped gather completes.
                    if (!sort_source || !state.sort_options.general() || state.sort_options.deref)
                        continue;
                    ResultHeap* result = ensure_result(state);
                    if (!result) {
                        state.status[pos] = static_cast<uint8_t>(WorkError::Oom);
                        break;
                    }
                    bool conversion_error = false;
                    const WorkError sorted =
                        sort_image(state.images[pos], op, state.sort_options, nullptr,
                                   result->members, result->present, conversion_error);
                    if (sorted != WorkError::None) {
                        state.status[pos] = static_cast<uint8_t>(sorted);
                        break;
                    }
                    state.sort_conversion_error = conversion_error;
                    state.sort_general_done = true;
                    state.server->note_sort_scatter_general();
                }
                if (parts.empty()) return ScatterTaskResult::Complete;
                long_gather_request(group, std::move(parts));
                return ScatterTaskResult::Paused;
            }
        }
    } catch (const std::bad_alloc&) {
        group.error = WorkError::Oom;
        return ScatterTaskResult::Complete;
    }
}

// The cut of a script's attempt, drawn once all its keys are reserved. A write that is over by now
// belongs to it, and every later one leaves the value that the script reads behind.
void script_draw_cut(Server& server, ScatterState& state) {
#if TOMO_STRICT_BUILD
    state.script_cut = server.atomic_snapshot();
#else
    state.script_cut = 0;  // before it is drawn, so that no owner is late to know
    const ReadMoment moment = read_moment_draw(server);
    state.script_cut = moment.cut;
    state.now_cut_ms = std::max(state.now_cut_ms, moment.instant_ms);
#endif
}

void script_snapshot_done(Server& server, ScatterState& state) {
    script_window_release(state);
    read_cut_done(server, state, state.owner_io);
}

void script_engine_error_reply(Op& op, ScatterState& state, WorkError error) {
    op.clear_reply();
    if (state.script_stage_limit) {
        reply_err(op.sink(), "ERR cross-shard script staging limit exceeded");
    } else if (state.script_workbench_limit) {
        reply_err(op.sink(), "ERR cross-shard script workbench limit exceeded");
    } else {
        reply_work_error(op, error == WorkError::None ? WorkError::Oom : error);
    }
}

// Drives one activation from wave to wave. Exactly ONE thread is inside the switch below at any
// moment: the one that took `pending` to zero, which cannot happen until the poster has released
// its own reference. An empty wave, or a wave whose tasks all finished before the poster let go,
// is driven onward by this thread in the loop rather than by recursion.
template <bool IofusedPrivateQueue>
ScatterFinish xshard_complete_script(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                                     Op& op, ScatterState& state) {
    ScatterFinish outcome = ScatterFinish::Waiting;
    bool driving = false;

    // Publishes `next`; returns true when THIS thread still owns the activation afterwards.
    auto launch = [&](ScriptPhase next) -> bool {
        // A queue-full retry re-enters on a synthetic poster task. Clear its marker before making
        // any new owner task visible; otherwise a fast peer can mistake itself for that poster,
        // skip APPLY's owner-sentinel completion, and recursively republish the wave.
        state.script_resume_post = false;
        const ScriptPostResult result =
            script_post_phase<IofusedPrivateQueue>(server, self, ring, task, state, next);
        if (result == ScriptPostResult::Full) {
            // No task slots anywhere. Nothing else references the activation, so the poster's
            // reference simply survives the requeue and the retry resumes this same publication.
            state.script_resume_post = true;
            outcome = ScatterFinish::Retry;
            return false;
        }
        if (result == ScriptPostResult::Empty) return true;  // nothing posted; keep driving
        if (state.pending.fetch_sub(1, std::memory_order_acq_rel) == 1) return true;
        outcome = ScatterFinish::Waiting;
        return false;
    };

    for (;;) {
        if (!driving) {
            if (state.script_resume_post) {
                if (!launch(state.script_phase)) return outcome;
            }
#ifdef TOMO_ONEWAVE_TEST
            else if (TOMO_ONEWAVE_TEST(9) && state.aborted.load(std::memory_order_acquire)) {
                return ScatterFinish::Waiting;
            }
#endif
            else if (state.pending.fetch_sub(1, std::memory_order_acq_rel) != 1) {
                return ScatterFinish::Waiting;
            }
        }
        driving = false;

        switch (state.script_phase) {
            case ScriptPhase::Place: {
                // The escalated attempt's PLACE+READ wave has completed on every owner.
                auto* attempt = state.group_attempt();
                if (!attempt) std::abort();
                // A script never consumes
                // a failed placement as an engine result or commits it.
                if (
#ifdef TOMO_ONEWAVE_TEST
                    !TOMO_ONEWAVE_TEST(4) &&
#endif
                    attempt->phase.load(std::memory_order_acquire) == TxnPhase::Wounded)
                    return script_escalate_handoff(server, self, ring, task, op);
                WorkError error = WorkError::None;
                if (script_group_error(state, error) ||
                    state.aborted.load(std::memory_order_acquire))
                    return script_group_final(server, self, ring, task, op,
                                              error == WorkError::None ? WorkError::Oom : error);
                if (attempt->phase.load(std::memory_order_acquire) != TxnPhase::Executing)
                    std::abort();
                if (!launch(ScriptPhase::Run)) return outcome;
                driving = true;
                continue;
            }
            case ScriptPhase::Pin: {
                WorkError error = WorkError::None;
                if (script_group_error(state, error) ||
                    state.aborted.load(std::memory_order_acquire)) {
                    server.note_script_abort_oom();
                    script_engine_error_reply(op, state, error);
                    if (!launch(ScriptPhase::Unpin)) return outcome;
                    driving = true;
                    continue;
                }
                state.script_pins_live = true;
                // All intents now exist. A write before this point is part of the new
                // cut; every write after it is forced through MVCC and can be validated.
                script_draw_cut(server, state);
                // TEST HOOK: the park window opens HERE, not at prepare. The point of the
                // hook is to expose the interval between "every declared key is reserved
                // and the cut is chosen" and "the owners actually read", which is the
                // interval AMENDMENT 1 is about.
                if (__builtin_expect(state.debug_script_defer_us != 0, false) &&
                    state.debug_script_defer_deadline == 0)
                    state.arm_delay(state.debug_script_defer_deadline,
                                    now_ns() + static_cast<uint64_t>(state.debug_script_defer_us) * 1000ull);
                if (!launch(ScriptPhase::Read)) return outcome;
                driving = true;
                continue;
            }
            case ScriptPhase::Read: {
                WorkError error = WorkError::None;
                if (script_group_error(state, error) ||
                    state.aborted.load(std::memory_order_acquire)) {
                    server.note_script_abort_oom();
                    script_engine_error_reply(op, state, error);
                    if (!launch(ScriptPhase::Unpin)) return outcome;
                    driving = true;
                    continue;
                }
                if (!launch(ScriptPhase::Run)) return outcome;
                driving = true;
                continue;
            }
            case ScriptPhase::Run:
                if (state.group_attempt()) {
                    if (state.aborted.load(std::memory_order_acquire))
                        return script_group_final(server, self, ring, task, op, state.final_error);
                    // It holds Write claims on every declared key, so APPLY has nothing to check.
                    state.script_has_writes = false;
                    for (uint32_t i = 0; i < state.key_count; ++i)
                        state.script_has_writes |= (state.status[i] & 2u) != 0;
                    if (!state.script_has_writes)
                        return script_group_final(server, self, ring, task, op, WorkError::None);
                    if (!launch(ScriptPhase::Apply)) return outcome;
                    driving = true;
                    continue;
                }
                if (state.aborted.load(std::memory_order_acquire)) {
                    server.note_script_abort_oom();
                    script_engine_error_reply(op, state, state.final_error);
                    notify_discard_speculative(state.notify, state.origin_conn_id);
                    if (!launch(ScriptPhase::Unpin)) return outcome;
                    driving = true;
                    continue;
                }
                state.script_has_writes = false;
                for (uint32_t i = 0; i < state.key_count; i++)
                    state.script_has_writes |= (state.status[i] & 2u) != 0;
                // A read-only activation already has a legal serialization point at script_cut: PIN
                // forced every later writer to preserve the predecessor read by STAGE. It therefore
                // needs neither a validation wave nor a commit ticket.
                if (!state.script_has_writes) {
#if TOMO_STRICT_BUILD
                    state.script_conflict.store(false, std::memory_order_relaxed);
                    if (!launch(ScriptPhase::Validate)) return outcome;
#else
                    server.note_script_activation();
                    if (!launch(ScriptPhase::Unpin)) return outcome;
#endif
                    driving = true;
                    continue;
                }
                // Taken for a reader (script_readonly_hint), it has written. A reader stands at its cut, where
                // nothing changes any more. A writer stands at its ticket, and what it has read must hold
                // there. To check that before it installs is not enough: a unit under claims that has read the
                // key we write, and writes one that we have read, can begin to install after our check and be
                // gone before our installation. Then each of the two had come before the other. So it runs again
                // as every writer does: with a claim on each key before it reads it, kept until its decision.
                server.note_script_retry();
                state.script_escalate_after_unpin = true;
                if (!launch(ScriptPhase::Unpin)) return outcome;
                driving = true;
                continue;

            case ScriptPhase::Validate:
                // Strict order, a script that only read. If its keys have changed it reads once more, under claims.
                if (state.script_conflict.load(std::memory_order_acquire))
                    state.script_escalate_after_unpin = true;
                else
                    server.note_script_activation();
                if (!launch(ScriptPhase::Unpin)) return outcome;
                driving = true;
                continue;

            case ScriptPhase::Unpin:
                state.script_pins_live = false;
                if (state.script_escalate_after_unpin)
                    return script_escalate_handoff(server, self, ring, task, op);
                script_snapshot_done(server, state);
                return ScatterFinish::Final;

            case ScriptPhase::Apply: {
                // Under claims, as every script that writes.
                if (state.script_conflict.load(std::memory_order_acquire))
                    return script_escalate_handoff(server, self, ring, task, op);
                WorkError error = state.final_error;
                const bool failed = script_group_error(state, error) ||
                                    state.aborted.load(std::memory_order_acquire);
                return script_group_final(
                    server, self, ring, task, op,
                    failed && error == WorkError::None ? WorkError::Oom : error);
            }
            case ScriptPhase::None:
                std::abort();
        }
        std::abort();
    }
}

// SAVE may be draining on this script's IO. Its last owner closes the apply window before
// publishing a Final completion; no owner wave (including an error UNPIN) can remain at Final.
// Out of line and tail-called, so xshard_complete_impl keeps PRE's code for every other kind.
template <bool IofusedPrivateQueue>
[[gnu::noinline]] ScatterFinish xshard_complete_script_final(Server& server, ThreadCtx& self,
                                                             Ring& ring, const Task& task, Op& op,
                                                             ScatterState& state) {
    const auto result =
        xshard_complete_script<IofusedPrivateQueue>(server, self, ring, task, op, state);
    if (result == ScatterFinish::Final) {
        if (state.script_pins_live) std::abort();
        server.atomic_apply_close(self.id(), state.apply_open);
    }
    return result;
}

template <bool IofusedPrivateQueue>
ScatterFinish xshard_complete_impl(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                                   Op& op) {
    ScatterState& state = *task.scatter;
    // Normal multi-key commands have one owner wave per attempt. Publish each
    // fragment before the next slow-command start can expose this owner as busy.
    // Retries get fresh groups and re-arm their IO-owned route masks before post.
    // Preserve completion for a previously short IO prediction even when
    // this owner has since protected the shape. Its fragment is no longer queued.
    const auto tell_io = [&](ShardGroup& group) {
        if (!server.wb_group_thread(self.id()) || cost::mandatory(*op.spec)) return;
        const auto& table = server.reorder_learning()->workers[self.id()].table;
        const uint8_t completed = table.late(cost::shape(op)) ? 2 : 1;
        std::atomic_ref<uint8_t>(group.wb_done).store(completed, std::memory_order_release);
    };
    if (!state.units) tell_io(*group_for(state, task.shard));
    if (state.kind == Kind::Script) {
        if (state.script_phase == ScriptPhase::Apply && !state.script_resume_post &&
            !complete_owner_record_wave(state, self.id()))
            return ScatterFinish::Waiting;
        return xshard_complete_script_final<IofusedPrivateQueue>(server, self, ring, task, op,
                                                                 state);
    }
    auto final = [&]() {
        if (op.spec->flags & CmdFlags::NotifySelected)
            notify_xshard_finished(server.shard(task.shard), op, state);
        // Every participating owner has installed its share of this group -- this is the last
        // owner, running on an EX thread. That is the instant the group stops being able to
        // straddle a snapshot cut, and it is much earlier than reply retirement, which happens on
        // the admitting IO thread (the very thread a blocking SAVE occupies).
        server.atomic_apply_close(self.id(), state.apply_open);
        return ScatterFinish::Final;
    };
    if (__builtin_expect(state.atomic_pop, false)) return pop_complete(server, self, ring, task);
    if (state.atomic_write || state.atomic_apply) {
        if (state.group_attempt())
            return txn_group_complete<IofusedPrivateQueue>(server, self, ring, task, op);
        if ((state.atomic_write || state.phase == 2) &&
            !complete_owner_record_wave(state, self.id()))
            return ScatterFinish::Waiting;
    }
    // A worker counts its own parts, and only the last of them tells anybody else. (Those of an atomic
    // write are counted with its records, above.)
    if (state.units) {
        ShardGroup& first = state.groups[group_for(state, task.shard)->unit.first];
        if (!state.atomic_write && first.unit.parts > 1 && --first.unit.left)
            return ScatterFinish::Waiting;
        tell_io(first);
    }
#if TOMO_STRICT_BUILD && defined(TOMO_STRICT14_NC_R2IO_EARLY)
    // NEGATIVE-CONTROL (never a product build): the coordinator's check is requested at the
    // SECOND-TO-LAST completion of a first gather wave, i.e. before the last completion is
    // acquired (the IO checks the groups sampled so far, strict14_round2_io); if it accepted, the
    // last completer releases the reply with no check. tests/strict14_checks.inc must fail.
    bool strict14_nc_accepted = false;
    {
        const uint32_t before = state.pending.fetch_sub(1, std::memory_order_acq_rel);
        if (state.strict_lean && before == 2 && state.nsub > 1 && !state.strict_lean->wave &&
            state.strict_lean->attempt == 1 && !state.strict_lean->nc_early &&
            self.id() != state.owner_io) {
            state.strict_lean->nc_early = 3;
            state.strict_lean->node.next = nullptr;
            state.strict_lean->node.unit = &state;
            state.strict_lean->node.kind = MultiRetryNode::Kind::StrictLeanRound2;
            state.strict_lean->node.owner_io = state.owner_io;
            multi_post_node(server, self, &ring, state.owner_io, state.strict_lean->node);
            return ScatterFinish::Waiting;
        }
        if (before != 1) return ScatterFinish::Waiting;
        if (state.strict_lean && state.strict_lean->nc_early == 1) strict14_nc_accepted = true;
    }
#else
    if (state.pending.fetch_sub(1, std::memory_order_acq_rel) != 1) return ScatterFinish::Waiting;
#endif
#if TOMO_STRICT_BUILD
    // STRICT14 R2IO: round 2 on the coordinator IO (strict14_lean_complete); inline only when this
    // owner is the coordinator or the row is an armed notification row.
    if (__builtin_expect(state.strict_lean != nullptr, false) &&
#if defined(TOMO_STRICT14_NC_R2IO_EARLY)
        !strict14_nc_accepted &&
#endif
        strict14_lean_complete<IofusedPrivateQueue>(server, self, ring, state, op) ==
            StrictLeanStep::Waiting)
        return ScatterFinish::Waiting;
    // STRICT14 LEANWIN: accepted on this owner: the IO frees the reader's slot (strict14_window_done).
    if (__builtin_expect(state.strict_lean != nullptr, false)) strict14_window_done(server, state);
#endif
    if (state.kind == Kind::Sort && state.sort_options.deref && state.phase == 1) {
        const auto error = advance_sort_deref(state, op);
        if (error != WorkError::None) {
            state.final_reply = FinalReply::Work;
            state.final_error = error;
            return final();
        }
        if (sort_deref_gathering(state)) {
            if (publish_sort_deref<IofusedPrivateQueue>(server, self, ring, task, state))
                return ScatterFinish::Waiting;
            return final();
        }
    }
    if (state.atomic_write) {
        WorkError error;
        if (first_error(state, error)) {
            state.aborted.store(true, std::memory_order_release);
            aof_abort_scatter_group(state);
            state.final_reply = FinalReply::Work;
            state.final_error = error;
            return final();
        }
        if (state.aborted.load(std::memory_order_acquire)) {
            aof_abort_scatter_group(state);
            // MSETNX existence is a normal failed condition, not a work error. Its installed
            // candidates (if another owner got that far) remain forever invisible at epoch zero.
            if (state.kind == Kind::Msetnx) {
                state.final_reply = FinalReply::Integer;
                state.final_integer = 0;
            } else {
                state.final_reply = FinalReply::Internal;
            }
            return final();
        }
        if (state.kind == Kind::Msetnx) {
            state.final_reply = FinalReply::Integer;
            state.final_integer = 1;
        }
        if (!state.multi_child) return ScatterFinish::CommitQueued;
        return final();
    }
    if (state.kind == Kind::Xread && blocking_is_unit(state.blocking_origin)) {
        WorkError error;
        bool nothing = !first_error(state, error);
        for (uint32_t i = 0; i < state.key_count; ++i) nothing &= !state.images[i].present;
        if (!nothing) return final();
        if (state.phase == 1 && !blocking_registered(*state.blocking_origin)) {
            state.phase = 2;  // the same owners again, to put the client down
            state.pending.store(state.nsub, std::memory_order_release);
            publish_owner_wave(server, self, ring, task, state);
            return ScatterFinish::Waiting;
        }
        blocking_note_registered(*state.blocking_origin);
        state.final_reply = FinalReply::NullArray;
        (void)blocking_scatter_repark(server, self, ring, state);
        return ScatterFinish::Waiting;
    }
    if (state.phase == 2) {
        if (finish_phase2(state)) return ScatterFinish::CommitQueued;
        if (state.blocking_origin && blocking_scatter_repark(server, self, ring, state))
            return ScatterFinish::Waiting;
        if (state.aof_group) {
            const uint64_t ticket = state.epoch.load(std::memory_order_acquire);
            if (ticket && !state.aborted.load(std::memory_order_acquire))
                aof_commit_scatter_group(state, self, ring, ticket);
            else
                aof_abort_scatter_group(state);
        }
        blocking_wake_published(server, self, ring, state);
        return final();
    }
    if (state.kind == Kind::Pfcount) {
        finish_pfcount(state);
        return final();
    }
    if (long_read_kind(state)) {
        // The images are private and complete: nothing below reads a store. The cut goes now, not when
        // the reply does, however long the answer takes (Final closes the instant, close_finished).
        read_cut_done(server, state, state.owner_io);
        const auto finished = long_answer(state, op);
        final();
        return finished;
    }
    if (!state.two_hop) return final();
    if (finish_phase1(state, op)) {
        if (state.blocking_origin && blocking_scatter_repark(server, self, ring, state))
            return ScatterFinish::Waiting;
        return final();
    }
    if (publish_phase2<IofusedPrivateQueue>(server, self, ring, task, op, state))
        return ScatterFinish::Waiting;
    return final();
}

// The IO attached zc_ptr and alone changes it at retry/retirement. Do not read
// zc_shard: an owner can publish the final reply marker before Done. A kind with one
// wave keeps its groups and routing immutable until then.
bool xshard_wb_queued(const Op& op, uint64_t owners_lo, uint64_t owners_hi) {
    const auto* state = reinterpret_cast<const ScatterState*>(op.zc_ptr);
    // Between waves an owner rebuilds nsub and groups in place. kind never changes, so a kind
    // that can have a second wave counts as queued until Done without a look at the table.
    if (is_two_hop(state->kind) || state->kind == Kind::RandomKey) return true;
    const uint32_t tasks = state->units ? state->units : state->nsub;
    for (uint32_t i = 0; i < tasks; ++i) {
        auto& group = state->groups[i];
        const auto owner = state->server->worker_of_shard(group.shard);
        const auto mask = owner < 64 ? owners_lo : owners_hi;
        if ((mask & (uint64_t{1} << (owner & 63))) &&
            !std::atomic_ref<uint8_t>(group.wb_done).load(std::memory_order_acquire))
            return true;
    }
    return false;
}

// A part of a unit is through and the unit is refused, by this part or by another. Whoever waits for
// its keys can go on now. Its other parts can take long: one may be on a worker that is busy.
static void announce_refusal(const ScatterState& state, uint32_t worker) {
    if (__builtin_expect(state.aborted.load(std::memory_order_relaxed), false))
        step_taken(state, worker);
}
// The last owner is done with the unit's instant and its cut, whichever way the unit has ended and however
// long its reply then waits for older slots or a slow reader. Value borrows have their own pins. A save can
// wait for the cut on the very worker that would retire the reply. The state stays alive until the caller
// publishes Done or the commit.
static ScatterFinish close_finished(const Task& task, ScatterFinish finish, uint32_t worker) {
    // Paused: the images are private and complete, and the answer that goes on in slices reads no store.
    if (finish == ScatterFinish::Final || finish == ScatterFinish::CommitQueued ||
        finish == ScatterFinish::Paused) {
        ScatterState& unit = *task.scatter;
        expiry_instant_close(unit);
        read_cut_done(*unit.server, unit, unit.owner_io);
    }
    // A script, or a write that is refused: this was its decision. The others have theirs in the flush.
    const ScatterState& state = *task.scatter;
    if (finish == ScatterFinish::Final &&
        (state.atomic_write || state.atomic_apply || state.kind == Kind::Script))
        step_taken(state, worker);
    return finish;
}

// Scan in insertion order. A dependency on a full lane must not prevent
// another holder from releasing dependencies on a different lane. The first
// remaining demand is installed before the next fresh parser visit.
uint32_t xshard_resume_posts(Server& server, ThreadCtx& self, Ring& ring) {
    auto& line = self.task_line();
    uint32_t posted = 0;
    ScatterState* previous = nullptr;
    auto** link = &line.waves;
    while (*link) {
        auto& state = **link;
        OwnerWave wave(server, state);
        if (!wave.ready(server, self)) {
            if (!previous) line.holder.assign(wave.needed, server.nthreads());
            previous = &state;
            link = &state.commit_next;
            continue;
        }
        *link = state.commit_next;
        if (!*link) line.last_wave = previous;
        state.commit_next = nullptr;
        auto* client = std::exchange(state.commit_client, nullptr);
        wave.post(server, self, ring, client, state.commit_op_id, state);
        ++posted;
    }
    if (!line.waves) line.holder = {};
    return posted;
}

void ring_step_sleepers(const ScatterState& state, uint32_t worker) {
    Server& server = *state.server;
    uint64_t owners[2] = {};
    for (uint32_t i = 0; i < state.key_count; ++i) {
        const uint32_t owner = server.worker_of_shard(state.keys[i].shard);
        owners[owner >> 6] |= uint64_t{1} << (owner & 63);
    }
    // These reach beyond their keys.
    if (!state.key_count || state.kind == Kind::Script || state.kind == Kind::Sort ||
        state.kind == Kind::Flush)
        owners[0] = owners[1] = ~uint64_t{0};
    server.ring_step_sleepers(worker, owners);
}
void step_taken(const ScatterState& state, uint32_t worker) {
    if (__builtin_expect(state.server->step_sleepers().any(), false))
        ring_step_sleepers(state, worker);
}

bool xshard_participants(const ScatterState& state, uint64_t owners[2]) {
    // These run in one wave. Others can regroup for the next one and forget who was in the first.
    if ((state.kind < Kind::Mget || state.kind > Kind::Touch) && state.kind != Kind::Xread)
        return false;
    for (uint32_t i = 0; i < state.nsub; ++i) {
        const uint32_t owner = state.server->worker_of_shard(state.groups[i].shard);
        owners[owner >> 6] |= uint64_t{1} << (owner & 63);
    }
    return true;
}

ScatterFinish xshard_complete(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                              Op& op) {
    announce_refusal(*task.scatter, self.id());
    return close_finished(task, xshard_complete_impl<false>(server, self, ring, task, op),
                          self.id());
}

ScatterFinish xshard_complete_iofused(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                                      Op& op) {
    announce_refusal(*task.scatter, self.id());
    return close_finished(task, xshard_complete_impl<true>(server, self, ring, task, op),
                          self.id());
}

void xshard_queue_commit(Server& server, ThreadCtx& self, const Task& task) {
    if (!task.client || !task.scatter || task.shard < 0) std::abort();
    ScatterState& state = *task.scatter;
    const uint64_t decision = state.epoch.load(std::memory_order_relaxed);
    if (state.commit_client || state.commit_next ||
        (decision != 0 && !(state.group_attempt() && decision == kAtomicCancelledEpoch)))
        std::abort();

    XshardCommitBatch& batch = xshard_commit_batch;
    if (!batch.head) {
        if (batch.tail || batch.count || batch.server || batch.owner != UINT32_MAX) std::abort();
        batch.server = &server;
        batch.owner = self.id();
        batch.head = &state;
    } else if (batch.server != &server || batch.owner != self.id() || !batch.tail) {
        std::abort();
    } else {
        batch.tail->commit_next = &state;
    }
    batch.tail = &state;
    batch.count++;
    state.commit_client = task.client;
    state.commit_op_id = task.op_id;
    state.commit_shard = task.shard;
}

template <bool Timed>
__attribute__((always_inline)) inline void xshard_flush_commits_impl(Server& server,
                                                                     ThreadCtx& self, Ring& ring,
                                                                     void* notify_context,
                                                                     XshardCommitNotify notify) {
    if (!notify) std::abort();
    for (;;) {
        XshardCommitBatch& pending = xshard_commit_batch;
        if (!pending.head) {
            if (pending.tail || pending.count || pending.server || pending.owner != UINT32_MAX)
                std::abort();
            return;
        }
        if (!pending.tail || !pending.count || pending.server != &server ||
            pending.owner != self.id())
            std::abort();

#if TOMO_STRICT_BUILD && defined(TOMO_STRICT3_GATE_AT_DECISION)
        // Negative-control: candidates/claims were installed before this gate.
        // A held commit keeps its real batch and claims, creating the NC7 cycle.
        for (auto* state = pending.head; state; state = state->commit_next) {
            auto& rob = state->commit_client->rob();
            const auto prev = rob.at(state->commit_op_id).ord_prev;
            if (prev == order::none || rob.flush_id() > prev) continue;
            const auto status = rob.at(prev).state.load(order::sc);
            if ((status != OpState::Done && status != OpState::AofWait) ||
                server.atomic_snapshot() < rob.at(prev).ord_x.load(order::sc))
                return;
        }
#endif
        // Detach before any AOF or completion callback can re-enter the fused executor. A nested
        // completion starts a fresh list, which the outer loop drains under a separate bracket.
        ScatterState* head = pending.head;
        const bool notified = server.shard(head->commit_shard).notify_mask() != 0;
        const bool heard = notified && notify_any_interest();
        const uint64_t count = heard ? 1 : pending.count;
        if (count == pending.count) {
            pending = XshardCommitBatch{};
        } else {
            // One at a time: an MSET that somebody hears keeps lines closed while it is decided.
            pending.head = std::exchange(head->commit_next, nullptr);
            --pending.count;
        }

        CommandClock::Deciding deciding;
        for (auto* state = head; state; state = state->commit_next) {
#if TOMO_STRICT_BUILD
            order::assert_gate(state->commit_client->rob().at(state->commit_op_id), self.id(),
                               "group commit draw");
#endif
            if (state->group_attempt()) txn_group_check_lifetimes(*state, deciding, self.id());
#if !TOMO_STRICT_BUILD
            aof_deciding(state->aof_group);
#endif
        }
#if TOMO_STRICT_BUILD
        // strict13aof: reserve each group's GCMT (its commit-order slot) before the batch's
        // tickets can become visible; an abort below turns it into an abort record.
        // A group whose slot the log refuses has no place in that order: abort it here, while no
        // ticket names it.
        bool aof_prepared_abort = false;
        if (server.aof().configured()) {
            AofOwnerContext aof_context{self.id(), &ring, &self.sig()};
            for (auto* state = head; state; state = state->commit_next) {
                if (!state->aof_group || state->aborted.load(std::memory_order_acquire) ||
                    aof_prepare_commit(server.aof(), state->aof_group, aof_context))
                    continue;
                state->final_reply = FinalReply::Work;
                state->final_error = WorkError::LogClosed;
                state->aborted.store(true, std::memory_order_release);
            }
        }
#endif
        // The events take their places before the decision, while claims keep everybody else from the
        // keys. An MSET has no claims: its places and its ticket are one step (docs/design/keyspace-events.md).
        const auto record_events = [&](bool mset) {
            for (auto* state = head; state; state = state->commit_next) {
                Op& op = state->commit_client->rob().at(state->commit_op_id);
                if ((state->kind == Kind::Mset) == mset &&
                    (op.spec->flags & CmdFlags::NotifySelected))
                    notify_xshard_finished(server.shard(state->commit_shard), op, *state);
            }
        };
        std::vector<std::unique_lock<std::mutex>> lines;
        if (__builtin_expect(notified, false)) record_events(false);
        if (__builtin_expect(heard, false)) lines = notify_place_mset(server, *head);
        const uint64_t first = server.atomic_commit_batch(count, [&](uint64_t ticket) {
            uint64_t stored = 0;
            for (ScatterState* state = head; state; state = state->commit_next) {
                if (stored == count || !state->commit_client) std::abort();
                if (state->group_attempt()) {
                    txn_group_decide(*state, ticket + stored);
                } else {
                    if (state->epoch.load(std::memory_order_relaxed) != 0) std::abort();
                    state->epoch.store(ticket + stored, std::memory_order_release);
                }
                stored++;
            }
            if (stored != count) std::abort();
        });
        deciding.done();
        lines.clear();
        if (__builtin_expect(notified, false)) record_events(true);
        const bool awaited = server.step_sleepers().any();

        uint64_t completed = 0;
        for (ScatterState* state = head; state;) {
            ScatterState* next = state->commit_next;
            if (__builtin_expect(awaited, false)) ring_step_sleepers(*state, self.id());
            Client* client = state->commit_client;
            Op& op = client->rob().at(state->commit_op_id);
            const uint64_t ticket = first + completed++;
#if TOMO_STRICT_BUILD
            op.ord_record_x(ticket);
#endif

            if (!state->aborted.load(std::memory_order_acquire))
                aof_commit_scatter_group(*state, self, ring, ticket);
            else {
#if TOMO_STRICT_BUILD
                if (state->aof_group &&
                    state->aof_group->commit_enqueued.load(std::memory_order_acquire))
                    aof_prepared_abort = true;
#endif
#if !TOMO_STRICT_BUILD
                aof_abort_decided(server.aof(), state->aof_group, ring);
#endif
                if (state->group_attempt() &&
                    state->epoch.load(std::memory_order_acquire) == kAtomicCancelledEpoch &&
                    state->kind != Kind::Flush) {
                    txn_group_retry(server, self, ring,
                                    Task{client, state->commit_op_id, state->commit_shard, state});
                    state = next;
                    continue;
                }
                aof_abort_scatter_group(*state);
            }
            // Reuse MSET's existing reply-kind branch: ordinary atomic MSET
            // does not execute an extra FLUSH discriminator at commit.
            if (state->kind == Kind::Mset && !state->aborted.load(std::memory_order_acquire)) {
                reply_ok(op.sink());
                op.zc_shard = Op::kScatterReplyMarker;
            } else if (state->kind == Kind::Flush) {
                flush_after_decision(server, self, ring, *state);
                state = next;
                continue;
            } else if (state->blocking_origin &&
                       blocking_scatter_repark(server, self, ring, *state)) {
                state = next;
                continue;
            }
            // Atomic MSET/DEL publish in phase one as well: replacement of a
            // stream must reprobe its group readers at the commit decision.
            blocking_wake_published(server, self, ring, *state);
            server.atomic_apply_close(self.id(), state->apply_open);

            // Capture `next` above: a fused self-notification may immediately retire the Op and
            // destroy this arena state. The release store remains the one reply-visibility edge.
            if constexpr (Timed) slowlog_complete(op);
            const auto wait_for_log = [&] {
                if (!server.aof().configured()) return false;
                AofManager::Owners participants;
                const bool known = xshard_participants(*state, participants.words);
                return server.aof().defer_completion(self.id(), op, client,
                                                     known ? &participants : nullptr);
            };
#if TOMO_STRICT_BUILD
            const auto completed_id = state->commit_op_id;
            const bool nb_completion = op.ord_flags & order::NB;
            const bool aof_wait = wait_for_log();
            if (!aof_wait) op.state.store(OpState::Done, std::memory_order_release);
            if (nb_completion)
                order::wake_successor(server.strict_iop(), *client, completed_id, self.id());
            if (!aof_wait || client->wants_executed()) notify(notify_context, client);
#else
            if (!wait_for_log()) {
                op.state.store(OpState::Done, std::memory_order_release);
                notify(notify_context, client);
            } else if (client->wants_executed()) {
                notify(notify_context, client);
            }
#endif
            state = next;
        }
        if (completed != count) std::abort();
#if TOMO_STRICT_BUILD
        if (aof_prepared_abort) server.aof().nudge_writer(ring);
#endif
    }
}

void xshard_flush_commits(Server& server, ThreadCtx& self, Ring& ring, void* notify_context,
                          XshardCommitNotify notify) {
    xshard_flush_commits_impl<false>(server, self, ring, notify_context, notify);
}

void xshard_flush_commits_timed(Server& server, ThreadCtx& self, Ring& ring, void* notify_context,
                                XshardCommitNotify notify) {
    xshard_flush_commits_impl<true>(server, self, ring, notify_context, notify);
}

enum class MultiChildFinish : uint8_t { Waiting, PhaseAdvanced, Final };

void xshard_multi_child_bind(ScatterState& state, const void* parent, Client* client) {
    // xshard_prepare does not yet know that this state will be driven by an outer EXEC. Undo its
    // standalone phantom pins before publication; child installs retain lazy first-node accounting.
    clear_unpublished_owner_record_refs(state);
    // The EXEC takes one instant for all its children when it is published. Until then it holds
    // none, however long it waits.
    expiry_instant_close(state);
    // From here the enclosing attempt owns this allocation. It leaves the
    // client at EXEC retirement even if MVCC keeps the child alive longer.
    if (std::exchange(state.arena_charged, false))
        command_client_arena(state.origin_conn_id, client, arena_charge(state), false);
    state.multi_child = true;
    state.multi_parent = parent;
}

void xshard_multi_child_capture_groups(ScatterState& state, std::array<uint64_t, 4>& mask) {
    mask.fill(0);
    for (uint32_t i = 0; i < state.nsub; i++) {
        const int32_t shard = state.groups[i].shard;
        if (shard < 0 || shard >= 256) std::abort();
        const uint32_t sid = static_cast<uint32_t>(shard);
        if (state.kind == Kind::RandomKey && !randomkey_child_member(state, sid)) continue;
        mask[sid >> 6] |= 1ull << (sid & 63);
    }
}

bool xshard_multi_child_records_done(const ScatterState& state) {
    return state.record_refs.load(std::memory_order_acquire) == 0 &&
           state.watch_refs.load(std::memory_order_acquire) == 0;
}

MultiChildFinish xshard_multi_child_complete(ScatterState& state, Op& op,
                                             uint32_t owner_thread_id) {
    if (state.atomic_write || (state.atomic_apply && state.phase == 2)) {
        if (!complete_owner_record_wave(state, owner_thread_id)) return MultiChildFinish::Waiting;
    }
    if (state.pending.fetch_sub(1, std::memory_order_acq_rel) != 1)
        return MultiChildFinish::Waiting;
    if (state.kind == Kind::RandomKey)
        return randomkey_child_next(state) ? MultiChildFinish::PhaseAdvanced
                                           : MultiChildFinish::Final;
    if (state.kind == Kind::Sort && state.sort_options.deref && state.phase == 1) {
        const auto error = advance_sort_deref(state, op);
        if (error != WorkError::None) {
            state.final_reply = FinalReply::Work;
            state.final_error = error;
            return MultiChildFinish::Final;
        }
        if (sort_deref_gathering(state)) {
            state.pending.store(state.nsub, std::memory_order_release);
            return MultiChildFinish::PhaseAdvanced;
        }
    }
    if (state.atomic_write) {
        WorkError error;
        if (first_error(state, error)) {
            state.aborted.store(true, std::memory_order_release);
            state.final_reply = FinalReply::Work;
            state.final_error = error;
            return MultiChildFinish::Final;
        }
        if (state.aborted.load(std::memory_order_acquire)) {
            if (state.kind == Kind::Msetnx) {
                state.final_reply = FinalReply::Integer;
                state.final_integer = 0;
            } else {
                state.final_reply = FinalReply::Internal;
            }
            return MultiChildFinish::Final;
        }
        if (state.kind == Kind::Msetnx) {
            state.final_reply = FinalReply::Integer;
            state.final_integer = 1;
        }
        return MultiChildFinish::Final;
    }
    if (state.phase == 2) {
        finish_phase2(state);
        return MultiChildFinish::Final;
    }
    if (state.kind == Kind::Pfcount) {
        finish_pfcount(state);
        return MultiChildFinish::Final;
    }
    // Gather kinds must reduce their fragments into a final_reply HERE, exactly as xshard_finish
    // does for the same command run bare. LCS was missing: its child reached assemble_final with
    // final_reply still None, fell through that function's `default:` and answered
    // "ERR internal cross-shard completion error" for two keys on different shards, while the
    // identical bare LCS answered correctly. Kinds that reduce in a finish_* hook belong in this
    // list; single-fragment and two-hop kinds are handled below.
    if (state.kind == Kind::Lcs) {
        finish_lcs(state);
        return MultiChildFinish::Final;
    }
    if (!state.two_hop) return MultiChildFinish::Final;
    if (finish_phase1(state, op)) return MultiChildFinish::Final;

    reset_groups(state);
    build_groups(state, state.hop2, state.hop2_count);
    state.phase = 2;
    arm_debug_off_hop_delay(state, op);
    state.pending.store(initialize_owner_completion(state), std::memory_order_release);
    return MultiChildFinish::PhaseAdvanced;
}

void xshard_discard_joined(Server& server, ScatterState* state, ScatterArenaPool& pool,
                           uint32_t owner_io) {
    if (state && state->kind == Kind::Mget) {
        collect_mget(*state);
        for (uint32_t i = 0; i < state->key_count; ++i) {
            auto& slot = state->values[i];
            if (slot.kind != ValueKind::Borrow) continue;
            server.shard(slot.shard).store().unborrow(slot.ptr);
            slot.kind = ValueKind::Nil;
        }
    }
    xshard_destroy(state, pool, owner_io);
}

void xshard_retire(Server& server, ThreadCtx& self, Ring& ring, Client& client, Op& op,
                   ScatterArenaPool& pool, uint32_t owner_io, void* release_ctx,
                   void (*release_fn)(void*, int32_t, const char*), void (*suppressed_fn)(void*)) {
    (void)self;
    (void)ring;
    ScatterState* state = op.scatter_state();
    if (!state) return;
    if (op.zc_shard != Op::kScatterReplyMarker)
        assemble_final(client, op, *state, release_ctx, release_fn, suppressed_fn);
    // A terminal error can bypass normal MGET assembly. Return any already-gathered borrows through
    // the same IO->owner channel used by send completion and teardown.
    if (state->kind == Kind::Mget && state->values) {
        collect_mget(*state);
        uint32_t longest = 0;  // of the copied values. A long copy is worth a block of its own
        for (uint32_t i = 0; i < state->key_count; i++) {
            ValueSlot& slot = state->values[i];
            if (slot.kind == ValueKind::Borrow && release_fn) {
                release_fn(release_ctx, slot.shard, slot.ptr);
                slot.kind = ValueKind::Nil;
            } else if (slot.kind == ValueKind::Owned && slot.len <= FlatStore::kValueHint) {
                longest = std::max(longest, slot.len);
            }
        }
        pool.learn_value(longest);
    }
    if (state->kind == Kind::Script) {
        script_copies_release(*state);
        script_record_hint(server, owner_io, *state);
        const auto epoch = state->epoch.load(std::memory_order_acquire);
        if (state->script_claim_first && epoch && epoch != kAtomicCancelledEpoch &&
            !state->aborted.load(std::memory_order_acquire))
            server.script_claim_first_lane(owner_io).commits.fetch_add(1,
                                                                       std::memory_order_relaxed);
    }
#if !TOMO_STRICT_BUILD
    // MSET does not look at what it replaces, and its connection finds its versions. Only reads of several
    // keys need its ticket. Without this rule the ticket of every MSET would push the watermark.
    if (state->kind != Kind::Mset || server.read_local_enabled()) {
        if (state->atomic_group || (op.spec->flags & (CmdFlags::Write | CmdFlags::ScriptRoute)))
            client.saw(unit_ticket(server, state->epoch));
    } else if (OpenWrites* writes = client.rob().open_writes()) {
        writes->mset_over(unit_ticket(server, state->epoch));
    }
#endif
    if (state->atomic_group) {
        if (state->kind == Kind::Msetnx) txn_group_barrier_witness(*state, client);
        // Installed nodes retain only the compact group decision fields. Reclamation is batched by
        // each owner on later passes; retirement posts no per-group cleanup fan-out.
        free_state_contents(*state);
        if (state->snapshot_registered) pool.unregister_snapshot(server, state, owner_io);
        client.atomic_group_finished();
    }
    if (state->blocking_origin) blocking_scatter_retire(server, client, *state);
    op.detach_scatter_state();
    xshard_destroy(state, pool, owner_io, &client);
}

}  // namespace tomo
