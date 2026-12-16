#include "client_pause.h"
// scatter_engine.inc — arena-backed scatter/gather state and execution engine.
//
// This file is textually included by xshard.cc. It deliberately remains part of that one
// translation unit and shares its anonymous namespace; there are no new external symbols or
// build-system inputs.

#include <type_traits>

namespace tomo {
namespace {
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

// Place: an escalated attempt's first wave (AT4.12 TO-B placement, then the read at UINT64_MAX).
enum class ScriptPhase : uint8_t { None, Pin, Read, Run, Validate, Apply, Unpin, Place };
#if TOMO_STRICT_BUILD
void strict_collect_enter(order::ReadCollect&, Shard&, uint64_t, int64_t, bool);
bool strict_collect_validate(order::ReadCollect&, Shard&, Server&, uint64_t);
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
    GeoMember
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
    // CD5.4: an atomic-0 RENAME/RENAMENX/MOVE destination; its source may already be erased.
    bool mover_install = false;
    uint32_t entries = 0;
    int64_t expire_at_ms = -1;
    std::vector<uint8_t> payload;
};

// Integers are at most 20 bytes including the sign.  Tiny raw strings use the same inline lane;
// anything larger is cheaper to retain through FlatStore's existing borrow registry.
struct ValueSlot {
    // Inline-copy cutover for gathered values. 24 was sized for integers; at 64B-class values it
    // pushed EVERY gather through the borrow path, whose bookkeeping (registry entry + segment
    // iov + release round-trip through the owner channel) costs more than a small memcpy — the
    // fork copies once at reassembly for exactly this reason (its OPT-1 keeps refs, but its
    // values cross as one copy into the reply). Borrow now reserves for genuinely large values
    // where wire zero-copy pays, mirroring the zc-min philosophy on the single-shard path.
    static constexpr uint32_t kInline = 1024;
    const char* ptr = nullptr;
    uint32_t len = 0;
    int32_t shard = -1;
    ValueKind kind = ValueKind::Nil;
    // Deliberately UNINITIALIZED: placement-new value-init was zeroing kInline bytes per slot per
    // op (8KB of memset per MGET-8 at the 1KB slot -- measured -34% at 64B values). Only the first
    // `len` bytes are ever written and read.
    char small[kInline];

    // Disabling zero-copy still needs stable gather bytes beyond the inline capacity. This
    // allocation is reply storage, with no FlatStore borrow or owner-release registration.
    char* copy_buffer(uint32_t length) {
        len = length;
        if (length <= kInline) {
            kind = ValueKind::Inline;
            return small;
        }
        char* buffer = new char[length];
        ptr = buffer;
        kind = ValueKind::Owned;
        return buffer;
    }
};

struct GroupAux {
    std::vector<DatabaseKey> flush_keys;
    std::vector<std::string> keys_result;
    bool flush_keys_built = false;
    AtomicEntry* flush_range = nullptr;
    bool flush_changed = false;
    std::unique_ptr<DatabaseStatsTable> database_stats;
    FlatStore::RandomKeyCursor randomkey;
};

// Groups are dense (one record per touched shard), and each owns one range in key_order[].
// No per-group vector exists on the common path.
struct ShardGroup {
    int32_t shard = -1;
    uint32_t begin = 0;
    uint32_t count = 0;
    uint64_t membership = 0;
    uint32_t snapshot_pos = 0;
    uint64_t scan_cursor = 0;
    bool swap_ready = false;
    WorkError error = WorkError::None;
    uint8_t wb_done = 0;  // former padding: policy-2 per-fragment release/acquire via atomic_ref
    GroupAux* aux = nullptr;  // KEYS / capture-safe FLUSH only
};
static_assert(sizeof(ShardGroup) == 56 && offsetof(ShardGroup, aux) == 48);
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

enum class XshardKeyUse : uint8_t { Read, SnapshotWrite };

struct XshardKeySpan {
    uint32_t first = 0;
    uint32_t count = 0;
    uint32_t step = 1;
    XshardKeyUse use = XshardKeyUse::Read;
};

// Every supported argv shape is at most two ordered spans: destination/source forms deliberately
// keep their execution-sensitive order. This is stack-only classification state, not arena state.
struct XshardKeyPlan {
    XshardKeySpan spans[2];
    uint32_t span_count = 0;
    uint32_t key_count = 0;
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

constexpr uint32_t kRouteStack = 32;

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
    // neither `#` nor globless. These forms take a source wave followed by an owner-grouped gather
    // wave and therefore always carry the cross-shard engine's read/time cuts.
    bool deref = false;
    // True once the command needs the general path: any BY (including a `BY nosort`, which
    // suppresses ordering) or any GET (including `GET #`, which changes the reply shape).
    bool general() const { return by_arg != 0 || !get_args.empty(); }
};

enum class SortDerefWave : uint8_t { Source, Gather, Resolved };

struct SortDerefRequest {
    uint8_t ns = 0;
    std::string key;
    std::string field;
    std::string value;
    uint64_t hash = 0;
    size_t output = 0;
    int32_t shard = -1;
    bool by = false;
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
    std::vector<std::string> by_values;
    std::vector<uint8_t> by_present;
    std::vector<std::string> get_values;
    std::vector<uint8_t> get_present;
    SortDerefWave wave = SortDerefWave::Source;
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

bool serialize_object(KvObj* object, ObjectImage& image) {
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
        cursor.total > UINT32_MAX)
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

SnapshotHookStatus load_object_image(Slice key, const ObjectImage& image, const TypeLimits& limits,
                                     KvObj*& object, FlatStore& store) {
    object = nullptr;
    const SnapshotTypeHooks& hooks = snapshot_type_hooks(image.type);
    if (!hooks.load) return SnapshotHookStatus::Corrupt;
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
    loaded = hooks.load(key, image.encoding, construction_deadline, payload, limits, object);
    if (loaded != SnapshotHookStatus::Ok || !object || !materialize_slot) return loaded;
    if (!object->has_ttl_slot()) {
        kvobj_free(object);
        object = nullptr;
        return SnapshotHookStatus::Corrupt;
    }
    if (object->expire_at_ms() == kReserveSlotDeadline) object->set_expire_at_ms(kNoTtlDeadline);
    return SnapshotHookStatus::Ok;
}

// CD5.4. Redis takes the OOM decision once, before a command changes anything (DENYOOM), and
// never refuses a running command half way; SMOVE, RENAME, RENAMENX and MOVE have no DENYOOM at
// all. A two-key mover's owner task therefore installs with this shard's budget lifted, so a
// refused destination can never follow an applied source change. The eviction cycle and the
// next gated write pay any overshoot back, exactly as for an admitted FUNCTION.
class MoverMemoryScope {
    FlatStore& store_;
    uint64_t previous_;

public:
    explicit MoverMemoryScope(FlatStore& store)
        : store_(store), previous_(store.script_exchange_memory_limit(UINT64_MAX)) {}
    ~MoverMemoryScope() { store_.script_exchange_memory_limit(previous_); }
    MoverMemoryScope(const MoverMemoryScope&) = delete;
    MoverMemoryScope& operator=(const MoverMemoryScope&) = delete;
};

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
    const SnapshotHookStatus loaded = load_object_image(key, image, shard.type_limits(), object, shard.store());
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
    TxnPlaceBlocker place_blocker;
    std::vector<TxnClaim> claims;
    std::vector<TxnClaim> retire_claims;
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
template <auto Member> struct TxnGroupField {
    TxnGroupSlots* slots;
    decltype(auto) operator[](uint32_t sid) const { return slots->at(sid).*Member; }
};

struct TxnGroupAttempt {
    alignas(64) std::atomic<TxnPhase> phase{TxnPhase::Placing};
    alignas(64) uint64_t age_ns = 0;
    uint32_t age_io = 0;
    uint32_t age_seq = 0;
    uint32_t attempt = 0;
    alignas(64) MultiRetryNode retry{nullptr, nullptr, MultiRetryNode::Kind::Group};
    // The high bit is a front-run close signal, used only once Executing makes the
    // retry deadline immutable. Monotonic retry deadlines occupy the low 63 bits.
    static constexpr uint64_t kFrontCancelled = uint64_t{1} << 63;
    alignas(64) std::atomic<uint64_t> retry_after_ns{0};
    alignas(64) std::atomic<uint32_t> arrivals{0};
    alignas(64) std::atomic<uint32_t> placements{0};
    alignas(64) uint32_t participants = 0;
    // Declared before slots so bytes also outlive every claim's destructor.
    std::unique_ptr<char[]> claim_bytes;
    std::vector<Slice> claim_keys;
    TxnGroupSlots slots;
    TxnGroupField<&TxnGroupSlot::arrived> arrived{&slots};
    TxnGroupField<&TxnGroupSlot::place_blocker> place_blockers{&slots};
    TxnGroupField<&TxnGroupSlot::claims> claims{&slots};
    TxnGroupField<&TxnGroupSlot::retire_claims> retire_claims{&slots};
    std::unique_ptr<ShardGroup[]> placement_groups;
    // Activation-owned handoff/config snapshot; never a foreign shard reference.
    alignas(64) bool script_front_waiting = false;
    bool script_memory_admitted = false;
    TypeLimits script_type_limits{};
    StreamLimits script_stream_limits{};
    uint32_t script_notify_mask = 0;
    uint64_t script_lookup_hits = 0, script_lookup_misses = 0;
    Task script_front_task{};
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
    MultiRetryNode node;                 // claim-fallback hand-off to the owning IO
    uint32_t map_epoch = 0;              // the database map the keys were routed with
    uint8_t attempt = 0;                 // optimistic attempts started
    uint8_t wave = 0;                    // 0: gather wave, 1: owner validation wave
    std::atomic<bool> failed{false};     // an owner validation fragment failed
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
    bool script_ticket_live = false;
    bool script_apply_after_unpin = false;
    bool script_commit_after_unpin = false;
    bool script_has_writes = false;
    std::atomic<bool> script_stage_limit{false};
    bool script_certifier = false;
    bool runtime_loading = false;
    // Set for a child lowered inside EXEC. The child keeps its own decision words, but the parent
    // publishes their common ticket and owns the outer transaction decision.
    bool multi_child = false;
    // AT4.12: one byte of the padding before multi_parent (offset 61), so no established member
    // moves and MGET/MSET keep their field displacements. Both flags share that byte, which the
    // constructor's existing store of multi_child (offset 60) widens to cover: the constructor
    // executes PRE's instruction count. Never written concurrently: the IO writes slot_live
    // before publication or after Done; the driving EX writes both inside the state machine.
    bool script_slot_live : 1 = false;
    bool script_escalate_after_unpin : 1 = false;
    bool script_claim_first : 1 = false;
    bool script_hint_live : 1 = false;
    bool script_front_run : 1 = false;
    const void* multi_parent = nullptr;  // WATCH readiness uses the enclosing EXEC's token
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
    bool pop_missed = false;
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
    // A MULTI child's records deliberately point at the CHILD epoch/abort words: a runtime error
    // cancels that one queued command without turning the whole EXEC into EXECABORT. The parent
    // finalizer installs one common ticket into every successful decision word before advancing
    // the safe watermark.
    bool contents_freed = false;
    bool retired = false;
    bool two_hop = false;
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
    uint32_t pop_retries = 0;
    uint32_t script_retries = 0;
    int32_t script_coordinator_shard = -1;
    // TEST HOOK budget copied from Server::debug_atomic_direct_defer() when this group takes the
    // direct-RENAME path. Touched only by the destination task's owner. Zero in production.
    uint32_t debug_direct_defer = 0;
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
    uint64_t script_cut = UINT64_MAX;
#if TOMO_STRICT_BUILD
    std::unique_ptr<order::ReadCollect[]> strict_script_reads;
    std::atomic<uint32_t> strict_script_ready{0};
    std::atomic<bool> strict_script_cut_ready{false};
    uint64_t strict_script_claim_cut = 0;
    int64_t strict_script_claim_now = 0;
#endif
    uint64_t script_ticket = 0;
    // IO-prepared advisory identity survives owner execution and escalation to retirement.
    uint64_t script_hint_identity = 0;
    std::atomic<uint64_t> script_staged_bytes{0};
    // THE OPERATION'S EXPIRY CUT. A cross-shard command pins a commit cut so it cannot straddle a
    // foreign write; without this it could still straddle a DEADLINE, because expiry is time-driven
    // and each owner otherwise answers against its own executor's per-pass clock. Absolute
    // CLOCK_REALTIME milliseconds, stamped once at prepare in the connection's program order and
    // installed on every participating owner by xshard_execute. Zero means "no cut stamped", which
    // is a safety net only: a zero cut would read as 1970 and hide the whole keyspace.
    int64_t now_cut_ms = 0;
    uint64_t pop_retry_snapshot = UINT64_MAX;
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
static_assert(sizeof(ScatterState) + 8 * (sizeof(ShardGroup) + sizeof(KeyRef) + sizeof(uint32_t) +
                                          sizeof(ValueSlot)) <=
                  16384,
              "MGET-8 ScatterState no longer fits ScatterArenaPool::kCommonBytes");

namespace {

#include "randomkey.inc"

#if TOMO_SINGLE_DATABASE
[[gnu::noinline]]
#else
[[gnu::cold, gnu::noinline]]
#endif
bool txn_scatter_write_ready(const Task&, Shard&, Op&);
[[gnu::noinline]] bool txn_group_prepare(ScatterState&, Server&, uint32_t,
                                         ScatterArenaPool* = nullptr);
enum class TxnGroupRead : uint8_t { Ready, Done, Wait };
[[gnu::noinline]] TxnGroupRead txn_group_read_prepare(ScatterState&, Shard&, Op&);
template <bool IofusedPrivateQueue>
[[gnu::noinline]] ScatterFinish txn_group_complete(Server&, ThreadCtx&, Ring&, const Task&, Op&);
[[gnu::noinline]] bool txn_group_release(ScatterState&);
[[gnu::noinline]] void txn_group_barrier_witness(ScatterState&, Client&);
[[gnu::noinline]] bool txn_group_touch(ScatterState&, Shard&, uint64_t, Slice, bool intent = true);
[[gnu::noinline]] void txn_group_cancel(ScatterState&, uint32_t);
[[gnu::noinline]] ScatterFinish txn_group_retry(Server&, ThreadCtx&, Ring&, const Task&);
[[gnu::noinline]] bool txn_group_decide(ScatterState&, uint64_t);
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
    if (!state.script_hint_live ||
        state.aborted.load(std::memory_order_acquire)) return;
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
// Drain = true is the snapshot drain's own instantiation (flush.inc), which also submits the IO
// ring: each keeps a single caller, so the IO pass's copy compiles as when it was the only one.
template <bool IofusedPrivateQueue, bool Drain = false>
void script_front_resume(Server&, ThreadCtx&, Ring&, ScatterState&, Op&);
void multi_enqueue_node(Server&, uint32_t, MultiRetryNode&);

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

std::atomic<uint64_t>* publish_epoch(ScatterState& state) { return &state.epoch; }

std::atomic<bool>* publish_aborted(ScatterState& state) { return &state.aborted; }

ResultHeap* ensure_result(ScatterState& state) {
    if (!state.result) state.result = new (std::nothrow) ResultHeap;
    return state.result;
}

[[gnu::cold, gnu::noinline]] ScatterTaskResult execute_flush(const Task&, Shard&, Op&);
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

void aof_commit_scatter_group(ScatterState& state, ThreadCtx& owner, Ring& ring, uint64_t ticket) {
    if (!state.aof_group) return;
    AofOwnerContext context{owner.id(), &ring, &owner.sig()};
    (void)aof_commit_group(state.server->aof(), state.aof_group, ticket, context);
}

// Whole-function moves put the engine before command and atomic helpers in the concatenation.
// These internal declarations preserve the original signatures and anonymous-namespace linkage.
bool name_is(const Op& op, const char* name);
bool parse_u64(Slice s, uint64_t& value);
bool parse_i64(Slice s, int64_t& out);
bool parse_mpop(Op& op, Kind kind, uint32_t& numkeys, bool& edge, uint64_t& count);
bool parse_zrangestore_options(Op& op, ImageRangeOptions& options);
bool parse_zrangestore_range(Op& op, const ImageRangeOptions& options, ImageRangeSpec& range);
bool parse_sort_options(Op& op, SortOptions& options);
WorkError sort_image(const ObjectImage& image, const Op& op, const SortOptions& options,
                     const SortResolved* resolved, std::vector<std::string>& values,
                     std::vector<uint8_t>& present, bool& conversion_error);
WorkError sort_image_prepare(const ObjectImage& image, const Op& op, const SortOptions& options,
                             SortSpec& spec, std::vector<std::string>& elements);
WorkError sort_image_finish(const SortSpec& spec, const SortResolved* resolved,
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
                              uint64_t snapshot, uint64_t origin_conn_id);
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
[[gnu::noinline]] ScatterTaskResult execute_live_pop(const Task&, Shard&, Op&);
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
        if (state.sort_deref && state.sort_deref->wave == SortDerefWave::Gather) continue;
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

// Preparation has two instantiations. Keep its formerly singleton leaves inline so ordinary
// scatters do not gain calls just because the script specialization also uses these helpers.
[[gnu::always_inline]] inline uint32_t key_arg_for(const XshardKeyPlan& keys, uint32_t key,
                                                   bool snapshot_writes_only = false) {
    for (uint32_t i = 0; i < keys.span_count; i++) {
        const XshardKeySpan& span = keys.spans[i];
        if (snapshot_writes_only && span.use != XshardKeyUse::SnapshotWrite) continue;
        if (key < span.count) return span.first + key * span.step;
        key -= span.count;
    }
    std::abort();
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

[[gnu::always_inline]] inline size_t arena_layout_bytes(Kind kind, uint32_t key_count,
                                                        uint32_t group_cap, uint32_t shard_slots,
                                                        bool atomic_write, bool atomic_apply,
                                                        uint32_t owner_slots, bool sort_deref) {
    const bool atomic_install = atomic_write || atomic_apply;
    size_t off = sizeof(ScatterState);
    carve_size<ShardGroup>(off, group_cap);
    carve_size<KeyRef>(off, key_count);
    carve_size<uint32_t>(off, key_count);  // key_order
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
}

void build_groups(ScatterState& state, const uint32_t* positions, uint32_t count) {
    uint32_t counts[256] = {};
    for (uint32_t i = 0; i < count; i++) counts[state.keys[positions[i]].shard]++;
    uint32_t cursor = 0;
    // Shard ids are dense below nshards(); scanning all 256 ran ~190 useless iterations per op.
    // Ascending shard order is preserved exactly (groups[0] is the fan-out lead).
    const uint32_t nshards = state.server->nshards();
    for (uint32_t sid = 0; sid < nshards; sid++) {
        if (!counts[sid]) continue;
        ShardGroup& group = state.groups[state.nsub++];
        group.shard = static_cast<int32_t>(sid);
        group.begin = cursor;
        group.count = counts[sid];
        if (state.shard_groups) state.shard_groups[sid] = static_cast<uint16_t>(state.nsub - 1);
        cursor += counts[sid];
    }
    uint32_t fill[256] = {};
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t pos = positions[i];
        ShardGroup* group = group_for(state, state.keys[pos].shard);
        if (state.atomic_apply) group->membership |= atomic_membership_bit(state.keys[pos].hash);
        state.key_order[group->begin + fill[group->shard]++] = pos;
    }
}

void build_initial_groups(ScatterState& state) {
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
    uint32_t counts[256] = {};
    for (uint32_t pos = state.phase1_first; pos < state.key_count; pos++)
        counts[state.keys[pos].shard]++;
    uint32_t cursor = 0;
    const uint32_t nshards = state.server->nshards();  // see build_groups
    for (uint32_t sid = 0; sid < nshards; sid++) {
        if (!counts[sid]) continue;
        ShardGroup& group = state.groups[state.nsub++];
        group.shard = static_cast<int32_t>(sid);
        group.begin = cursor;
        group.count = counts[sid];
        if (state.shard_groups) state.shard_groups[sid] = static_cast<uint16_t>(state.nsub - 1);
        cursor += counts[sid];
    }
    uint32_t fill[256] = {};
    if (state.atomic_write) {
        for (uint32_t pos = state.phase1_first; pos < state.key_count; pos++) {
            ShardGroup* group = group_for(state, state.keys[pos].shard);
            group->membership |= atomic_membership_bit(state.keys[pos].hash);
            state.key_order[group->begin + fill[group->shard]++] = pos;
        }
    } else {
        for (uint32_t pos = state.phase1_first; pos < state.key_count; pos++) {
            ShardGroup* group = group_for(state, state.keys[pos].shard);
            state.key_order[group->begin + fill[group->shard]++] = pos;
        }
    }
}

bool sort_deref_gathering(const ScatterState& state) {
    return state.sort_deref && state.sort_deref->wave == SortDerefWave::Gather;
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
    uint32_t counts[256] = {};
    for (const SortDerefRequest& request : sort.requests)
        counts[static_cast<uint32_t>(request.shard)]++;
    uint32_t cursor = 0;
    const uint32_t nshards = state.server->nshards();  // see build_groups
    for (uint32_t sid = 0; sid < nshards; sid++) {
        if (!counts[sid]) continue;
        ShardGroup& group = state.groups[state.nsub++];
        group.shard = static_cast<int32_t>(sid);
        group.begin = cursor;
        group.count = counts[sid];
        if (state.shard_groups) state.shard_groups[sid] = static_cast<uint16_t>(state.nsub - 1);
        cursor += counts[sid];
    }
    uint32_t fill[256] = {};
    for (uint32_t pos = 0; pos < sort.requests.size(); pos++) {
        const SortDerefRequest& request = sort.requests[pos];
        ShardGroup* group = group_for(state, request.shard);
        group->membership |= atomic_membership_bit(request.hash);
        sort.key_order[group->begin + fill[static_cast<uint32_t>(request.shard)]++] = pos;
    }
}

void restore_sort_source_groups(ScatterState& state) {
    reset_groups(state);
    build_initial_groups(state);
}

WorkError prepare_sort_deref(ScatterState& state, Op& op) {
    SortDerefState& sort = *state.sort_deref;
    const uint32_t source_pos = state.sort_options.store ? 1u : 0u;
    WorkError prepared = sort_image_prepare(state.images[source_pos], op, state.sort_options,
                                            sort.spec, sort.elements);
    if (prepared != WorkError::None) return prepared;

    try {
        const size_t elements = sort.elements.size();
        const size_t gets = sort.spec.gets.size();
        if (gets && elements > std::numeric_limits<size_t>::max() / gets) return WorkError::Oom;
        const size_t get_slots = elements * gets;
        sort.by_values.resize(elements);
        sort.by_present.assign(elements, 0);
        sort.get_values.resize(get_slots);
        sort.get_present.assign(get_slots, 0);
        sort.resolved.by_values = &sort.by_values;
        sort.resolved.by_present = &sort.by_present;
        sort.resolved.get_values = &sort.get_values;
        sort.resolved.get_present = &sort.get_present;

        uint64_t request_count = sort.spec.by_given && sort.spec.by.has_star ? elements : 0;
        for (const SortPattern& pattern : sort.spec.gets)
            if (!pattern.self && pattern.has_star) request_count += elements;
        if (request_count > UINT32_MAX) return WorkError::Oom;
        sort.requests.reserve(static_cast<size_t>(request_count));

        auto add_request = [&](const SortPattern& pattern, Slice element, bool by, size_t output) {
            SortDerefRequest request;
            if (!sort_pattern_key(pattern, element, request.key)) return;
            if (pattern.field.n) request.field.assign(pattern.field.p, pattern.field.n);
            request.ns = op.physical_db;
            const Slice key(request.key.data(), static_cast<uint32_t>(request.key.size()),
                            request.ns);
            request.hash = FlatStore::hash_key(key);
            request.shard = state.server->router().shard_of(request.hash);
            request.output = output;
            request.by = by;
            sort.requests.push_back(std::move(request));
        };
        for (size_t element_index = 0; element_index < elements; element_index++) {
            const std::string& value = sort.elements[element_index];
            const Slice element(value.data(), static_cast<uint32_t>(value.size()));
            if (sort.spec.by_given && sort.spec.by.has_star)
                add_request(sort.spec.by, element, true, element_index);
            for (size_t get = 0; get < gets; get++) {
                const SortPattern& pattern = sort.spec.gets[get];
                if (!pattern.self && pattern.has_star)
                    add_request(pattern, element, false, element_index * gets + get);
            }
        }
        sort.key_order.resize(sort.requests.size());
    } catch (const std::bad_alloc&) {
        return WorkError::Oom;
    }

    if (sort.requests.empty()) {
        sort.wave = SortDerefWave::Resolved;
        return WorkError::None;
    }
    sort.wave = SortDerefWave::Gather;
    build_sort_deref_groups(state);
    return WorkError::None;
}

WorkError finish_sort_deref(ScatterState& state) {
    SortDerefState& sort = *state.sort_deref;
    for (uint32_t i = 0; i < state.nsub; i++)
        if (state.groups[i].error != WorkError::None) return state.groups[i].error;
    for (SortDerefRequest& request : sort.requests) {
        if (!request.present) continue;
        if (request.by) {
            sort.by_values[request.output] = std::move(request.value);
            sort.by_present[request.output] = 1;
        } else {
            sort.get_values[request.output] = std::move(request.value);
            sort.get_present[request.output] = 1;
        }
    }
    ResultHeap* result = ensure_result(state);
    if (!result) return WorkError::Oom;
    bool conversion_error = false;
    const WorkError finished =
        sort_image_finish(sort.spec, &sort.resolved, sort.elements, result->members,
                          result->present, conversion_error);
    if (finished != WorkError::None) return finished;
    state.sort_conversion_error = conversion_error;
    state.sort_general_done = true;
    sort.wave = SortDerefWave::Resolved;
    state.server->note_sort_scatter_general();
    return WorkError::None;
}

uint32_t initialize_owner_completion(ScatterState& state) {
    if (!state.atomic_write && !(state.atomic_apply && state.phase == 2)) return state.nsub;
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
                state.debug_hop_deadline = deadline | kDebugHopHold;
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
    state.debug_hop_deadline = now_ns() + static_cast<uint64_t>(delay_us) * 1000ull;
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

template <bool IofusedPrivateQueue>
bool publish_sort_deref(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                        ScatterState& state) {
    uint32_t needed[kMaxThreads] = {};
    uint32_t participants[kMaxThreads];
    uint16_t routed_owner[256];
    uint32_t nparticipants = 0;
    for (uint32_t i = 0; i < state.nsub; i++) {
        const uint32_t tid = server.worker_of_shard(state.groups[i].shard);
        routed_owner[i] = static_cast<uint16_t>(tid);
        if (needed[tid]++ == 0) participants[nparticipants++] = tid;
    }
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        if (scatter_task_free_slots<IofusedPrivateQueue>(server.thread(tid), self.id()) <
            needed[tid]) {
            state.final_reply = FinalReply::QueueFull;
            return false;
        }
    }
    state.pending.store(state.nsub, std::memory_order_release);
    Task posts[256];
    uint16_t participant_begin[kMaxThreads];
    uint32_t cursor = 0;
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        participant_begin[p] = static_cast<uint16_t>(cursor);
        cursor += needed[tid];
        needed[tid] = participant_begin[p];
    }
    for (uint32_t i = 0; i < state.nsub; i++)
        posts[needed[routed_owner[i]]++] =
            Task{task.client, task.op_id, state.groups[i].shard, &state};
    if (cursor != state.nsub) std::abort();
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        const uint32_t begin = participant_begin[p];
        const uint32_t end = p + 1 < nparticipants ? participant_begin[p + 1] : state.nsub;
        ThreadCtx& owner = server.thread(tid);
        if (!scatter_post_tasks_quiet<IofusedPrivateQueue>(owner, self.id(), posts + begin,
                                                           end - begin, self.sig()))
            std::abort();
        owner.flush_task_notify(self.id(), ring, self.sig());
    }
    return true;
}

template <bool IofusedPrivateQueue>
bool publish_phase2(Server& server, ThreadCtx& self, Ring& ring, const Task& task, Op& op,
                    ScatterState& state) {
    if (state.kind == Kind::RandomKey)
        return publish_sort_deref<IofusedPrivateQueue>(server, self, ring, task, state);
    reset_groups(state);
    build_groups(state, state.hop2, state.hop2_count);
    uint32_t needed[kMaxThreads] = {};
    uint32_t participants[kMaxThreads];
    uint16_t routed_owner[256];
    uint32_t nparticipants = 0;
    for (uint32_t i = 0; i < state.nsub; i++) {
        const uint32_t tid = server.worker_of_shard(state.groups[i].shard);
        routed_owner[i] = static_cast<uint16_t>(tid);
        if (needed[tid]++ == 0) participants[nparticipants++] = tid;
    }
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        if (scatter_task_free_slots<IofusedPrivateQueue>(server.thread(tid), self.id()) <
            needed[tid]) {
            state.final_reply = FinalReply::QueueFull;
            return false;
        }
    }
    state.phase = 2;
    if (!state.multi_child && !aof_prepare_scatter_group(state)) {
        state.aborted.store(true, std::memory_order_release);
        state.final_reply = FinalReply::Work;
        state.final_error = WorkError::Oom;
        return false;
    }
    arm_debug_off_hop_delay(state, op);
    state.pending.store(initialize_owner_completion(state), std::memory_order_release);
    Task posts[256];
    uint16_t participant_begin[kMaxThreads];
    uint32_t cursor = 0;
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        participant_begin[p] = static_cast<uint16_t>(cursor);
        cursor += needed[tid];
        needed[tid] = participant_begin[p];
    }
    for (uint32_t i = 0; i < state.nsub; i++)
        posts[needed[routed_owner[i]]++] =
            Task{task.client, task.op_id, state.groups[i].shard, &state};
    if (cursor != state.nsub) std::abort();
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        const uint32_t begin = participant_begin[p];
        const uint32_t end = p + 1 < nparticipants ? participant_begin[p + 1] : state.nsub;
        ThreadCtx& owner = server.thread(tid);
        if (!scatter_post_tasks_quiet<IofusedPrivateQueue>(owner, self.id(), posts + begin,
                                                           end - begin, self.sig()))
            std::abort();
        owner.flush_task_notify(self.id(), ring, self.sig());
    }
    return true;
}

template <bool IofusedPrivateQueue>
bool publish_pop_retry(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                       ScatterState& state) {
    for (uint32_t i = 0; i < state.key_count; i++) {
        state.hop2[i] = i;
        state.images[i] = ObjectImage{};
    }
    if (state.status) std::memset(state.status, 0, state.key_count);
    if (state.result) {
        state.result->members.clear();
        state.result->scores.clear();
    }
    state.selected = std::numeric_limits<uint32_t>::max();
    state.pop_missed = false;
    reset_groups(state);
    build_groups(state, state.hop2, state.key_count);

    uint32_t needed[kMaxThreads] = {};
    uint32_t participants[kMaxThreads];
    uint16_t routed_owner[256];
    uint32_t nparticipants = 0;
    for (uint32_t i = 0; i < state.nsub; i++) {
        const uint32_t tid = server.worker_of_shard(state.groups[i].shard);
        routed_owner[i] = static_cast<uint16_t>(tid);
        if (needed[tid]++ == 0) participants[nparticipants++] = tid;
    }
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        if (scatter_task_free_slots<IofusedPrivateQueue>(server.thread(tid), self.id()) <
            needed[tid]) {
            state.final_reply = FinalReply::QueueFull;
            return false;
        }
    }

    state.phase = 1;
    state.pop_retry_snapshot = server.atomic_snapshot();
    // Atomic-off pops can still carry a cut while older MVCC records exist.
    // Their retry must not keep selecting an image from the original cut.
    if (!state.atomic_pop) state.snapshot = state.pop_retry_snapshot;
    state.pending.store(state.nsub, std::memory_order_release);
    Task posts[256];
    uint16_t participant_begin[kMaxThreads];
    uint32_t cursor = 0;
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        participant_begin[p] = static_cast<uint16_t>(cursor);
        cursor += needed[tid];
        needed[tid] = participant_begin[p];
    }
    for (uint32_t i = 0; i < state.nsub; i++)
        posts[needed[routed_owner[i]]++] =
            Task{task.client, task.op_id, state.groups[i].shard, &state};
    if (cursor != state.nsub) std::abort();
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        const uint32_t begin = participant_begin[p];
        const uint32_t end = p + 1 < nparticipants ? participant_begin[p + 1] : state.nsub;
        ThreadCtx& owner = server.thread(tid);
        if (!scatter_post_tasks_quiet<IofusedPrivateQueue>(owner, self.id(), posts + begin,
                                                           end - begin, self.sig()))
            std::abort();
        owner.flush_task_notify(self.id(), ring, self.sig());
    }
    return true;
}

void free_state_contents(ScatterState& state) {
    if (state.contents_freed) return;
    for (uint32_t i = 0; state.values && i < state.key_count; ++i)
        if (state.values[i].kind == ValueKind::Owned) delete[] state.values[i].ptr;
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

bool xshard_weave_unit(const Task& task, const Op& op) {
    // Task::scatter also carries blocking and control payloads. The issued ROB
    // marker, not bytes in that opaque payload, establishes its type.
    if (!task.client || task.op_id == UINT64_MAX || !task.scatter || op.has_blocking_state())
        return false;
    return multi_task_tagged(task) || task.scatter->kind == Kind::Script || task.scatter->multi_child;
}

uint32_t xshard_weave_keys_impl(const Task& task, const Op& op, int32_t shard,
                           WeaveKey* out, uint32_t cap, bool* keyless) {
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
    if (keyless && !unit && command_length_class(*op.spec) == CommandLengthClass::Long) return 0;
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
            state.script_phase != ScriptPhase::Validate && state.script_phase != ScriptPhase::Apply) {
            if (keyless) *keyless = true;
            return 0;
        }
    } else if (state.kind != Kind::Mget && state.kind != Kind::Mset) return 0;
    uint32_t n = 0;
    // Ordinary MGET/MSET metadata is immutable for its full lifetime. Script
    // group/order metadata is immutable for the lifetime of this posted wave.
    const ShardGroup* group = group_for(*task.scatter, shard);
    if (!group) return 0;
    if (!out) return std::min(group->count, cap); // Admission only: no key-slice copies.
    for (uint32_t i = 0; i < group->count && n < cap; ++i) {
        const auto& key = state.keys[state.key_order[group->begin + i]];
        const bool write = !unit && state.kind == Kind::Mset;
        out[n++] = {key.hash, op.arg(key.arg), write ? op.arg(key.arg + 1).n : 0, write, unit};
    }
    return n;
}

#if TOMO_STRICT_BUILD
void xshard_weave_warm(const Task* batch, uint32_t n, uint32_t self_id, const Server& server) {
    // Stage 0 selects the plain MGET/MSET fragments this owner runs (the weave's own filter, and
    // before any metadata read: no tagged MULTI carrier, no blocking payload) and warms their Op
    // and state header lines; every later stage reads only what an earlier stage warmed and
    // warms the next level for every selected fragment before any of it is read.
    constexpr uint32_t kMax = 32;
    const ScatterState* states[kMax];
    const Op* ops[kMax];
    int32_t shards[kMax];
    const ShardGroup* groups[kMax];
    uint32_t m = 0;
    for (uint32_t i = 0; i < n && m < kMax; ++i) {
        const Task& task = batch[i];
        if (!task.client || task.op_id == UINT64_MAX || !task.scatter || multi_task_tagged(task) ||
            task.shard < 0 || static_cast<uint32_t>(task.shard) >= server.nshards() ||
            server.worker_of_shard(task.shard) != self_id)
            continue;
        const Op& op = task.client->rob().at(task.op_id);
        __builtin_prefetch(&op, 0, 3);
        __builtin_prefetch(&task.scatter->kind, 0, 3);
        __builtin_prefetch(&task.scatter->shard_groups, 0, 3);
        __builtin_prefetch(&task.scatter->keys, 0, 3);
        states[m] = task.scatter;
        ops[m] = &op;
        shards[m] = task.shard;
        ++m;
    }
    uint32_t k = 0;
    for (uint32_t i = 0; i < m; ++i) {  // stage 1: the shard -> group index
        const ScatterState& state = *states[i];
        if (ops[i]->has_blocking_state() || (state.kind != Kind::Mget && state.kind != Kind::Mset) ||
            state.multi_child)
            continue;
        if (state.shard_groups) {
            if (static_cast<uint32_t>(shards[i]) >= state.shard_slots) continue;
            __builtin_prefetch(&state.shard_groups[shards[i]], 0, 3);
        }
        __builtin_prefetch(ops[i]->arg_slots(), 0, 3);
        states[k] = states[i]; ops[k] = ops[i]; shards[k] = shards[i]; ++k;
    }
    m = k;
    for (uint32_t i = 0; i < m; ++i) {  // stage 2: the group
        const ShardGroup* group = group_for(const_cast<ScatterState&>(*states[i]), shards[i]);
        groups[i] = group;
        if (group) __builtin_prefetch(group, 0, 3);
    }
    for (uint32_t i = 0; i < m; ++i)  // stage 3: the group's key order
        if (groups[i]) __builtin_prefetch(&states[i]->key_order[groups[i]->begin], 0, 3);
    for (uint32_t i = 0; i < m; ++i) {  // stage 4: key refs
        if (!groups[i]) continue;
        const ScatterState& state = *states[i];
        for (uint32_t j = 0; j < groups[i]->count && j < 4; ++j)
            __builtin_prefetch(&state.keys[state.key_order[groups[i]->begin + j]], 0, 3);
    }
    for (uint32_t i = 0; i < m; ++i) {  // stage 5: each key's argument slot, table slot and side words
        if (!groups[i]) continue;
        const ScatterState& state = *states[i];
        const FlatStore& store = server.shard(shards[i]).store();
        for (uint32_t j = 0; j < groups[i]->count && j < 4; ++j) {
            const KeyRef& key = state.keys[state.key_order[groups[i]->begin + j]];
            __builtin_prefetch(ops[i]->arg_slot(key.arg), 0, 3);
            store.prefetch(key.hash);
            store.strict_prefetch_side(key.hash);
        }
    }
}
#endif

ScatterArenaPool::~ScatterArenaPool() {
#if TOMO_STRICT_BUILD
    // POOL20: a pool destroyed while it still holds a floor leaves its IO's list; the slot keeps
    // the lower value until that IO's next publication (conservative: cleanup waits, nothing is
    // freed early). Every ordinary path drains its cuts first and is no longer linked here.
    if (floor_linked_) floor_unlink();
#endif
    reap_deferred(UINT32_MAX);
    while (count_) {
        void* memory = cached_[0];
        cached_[0] = *static_cast<void**>(memory);
        --count_;
        std::free(memory);
    }
}

void* ScatterArenaPool::acquire(size_t bytes, bool& pooled) {
    pooled = bytes <= kCommonBytes;
    if (pooled && count_) {
        void* memory = cached_[0];
        cached_[0] = *static_cast<void**>(memory);
        --count_;
        return memory;
    }
    void* memory = nullptr;
    if (::posix_memalign(&memory, alignof(OwnerRecordRefs), pooled ? kCommonBytes : bytes) != 0)
        return nullptr;
    return memory;
}

void ScatterArenaPool::release(void* ptr, bool pooled) {
    if (!ptr) return;
    if (!pooled) {
        std::free(ptr);
        return;
    }
    // Retain the common arenas this IO actually needed, up to its observed high-water
    // demand across every connection/ROB it serves. A 64-block FREE-list bound is not a
    // 64-operation live bound: deep pipelines freed and reacquired most arenas each lap.
    // Returned ScatterStates have been destroyed and have no lifetime pins. Reuse their
    // first word for the free link, without allocating a second container or changing the
    // pool/IoLoop layout. The remaining legacy cached_ slots stay reserved and untouched.
    std::construct_at(static_cast<void**>(ptr), count_ ? cached_[0] : nullptr);
    cached_[0] = ptr;
    ++count_;
}

[[gnu::noinline]] ScatterPrepare xshard_prepare_script(Server&, Op&, ScatterArenaPool&, uint32_t,
                                                       uint64_t, ScatterDispatch&, bool, Client*);

// One implementation, two compiled routes. The ordinary route classifies once and hands scripts
// off before constructing the reload lifetime guard. The FIFO call and its argument liveness
// belong only to the script route; no script admission state is added to an ordinary command.
namespace {
// Keep file recovery and its cleanup out of the common cross-shard dispatch body.
// The cold attribute keeps this recovery branch out of the normal hot block layout.
[[gnu::cold, gnu::noinline]] bool prepare_debug_loadaof(
    Server& server, Op& op, uint32_t owner_io, Client* origin_client,
    std::unique_ptr<SnapshotLoadPlan>& aof_reload_base,
    std::vector<std::unique_ptr<AofReplayPlan>>& aof_reload_increments) {
    if (!debug_command_allowed(server, origin_client)) {
        reply_debug_command_denied(op);
        return false;
    }
    ThreadCtx& caller = server.thread(owner_io);
    Ring* caller_ring = caller.ring();
    if (server.aof().configured() && server.aof().writer_is(owner_io) && caller_ring) {
        // This thread is the writer, so nothing else submits its writes or reaps their CQEs.
        // writer_pass alone only prepares SQEs, and io_uring retires pending chunks at the CQE,
        // so the old loop spun forever (F13). The writer's existing pumped drain submits, reaps
        // and retires persistence CQEs only; bound it like the wait below.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
        while (server.aof().pending_chunks() && !server.aof().failed() &&
               std::chrono::steady_clock::now() < deadline) {
            server.aof().runtime_pump(caller, *caller_ring);
            std::this_thread::yield();
        }
        if (server.aof().pending_chunks()) {
            reply_err(op.sink(), "ERR timed out flushing AOF before reload");
            return false;
        }
    } else if (server.aof().configured() && !server.aof().wait_until_drained(5000)) {
        reply_err(op.sink(), "ERR timed out flushing AOF before reload");
        return false;
    }
    std::string warning;
    std::string error;
    if (!aof_read_recovery(server.cfg(), server.nshards(), aof_reload_base, aof_reload_increments,
                           warning, error) ||
        (!aof_reload_base && aof_reload_increments.empty())) {
        // DEBUG LOADAOF flushes even when recovery fails. Carry the
        // outcome through the owner barrier, then report it at retire.
        aof_reload_base.reset();
        aof_reload_increments.clear();
    }
    return true;
}
}  // namespace

#if TOMO_STRICT_BUILD
// STRICT7STARVE (prototype A): the atomic window never refuses an atomic group of a connection
// that holds no admitted group; such a group takes one credit above the full window.
//
// Why. Prototype A lets a connection keep up to depth/2 atomic MSETs in flight (its lean MGETs no
// longer serialize the pipeline), and the write gate runs a connection's MSETs one at a time, so
// every MSET waiting at the gate holds a window credit. At 256 connections x depth 32, 1:1, that is
// up to 4,096 groups against a 1,024-credit window: the window stays full (docs/mkopt/starve:
// 365,407 refusals in one 15 s c8d32k8x11 run of the unfixed image; zero in the switch-off strict
// and default builds). Admission to a full window is unordered, and a refused frame is re-tried
// only in its IO's visit of active connections, after that pass's receive completions have
// parsed the fresh frames of every connection that is still flowing; those frames take each
// credit the previous pass's retirements freed. A refused connection (empty ROB, its whole
// pipeline unparsed) therefore waited until a credit happened to survive a pass: 0.5-4.5 s in the
// diagnostic dumps, p99.9 2.2-3.5 s on MGET and MSET, client timeouts.
// The waiver bounds every such wait by the connection's own groups: a refused frame waits only
// while its connection has an admitted group in flight, and each of those completes and retires
// without a credit and without the refused frame (which is unconsumed, so nothing younger exists);
// after the last retires, the frame's next visit admits it. The window then holds at most one
// group per connection above its limit (INT10A: and at most the limit in total, bugs9's bound),
// and the snapshot barrier still refuses everyone. Admission is scheduling: the contract
// (STRICTORDER3 + AMEND) does not depend on it.
// The demand bound (kLeanGroupsPerConnection, strict_reads.h): with two groups per connection the
// window saturates only beyond 512 connections, and no connection queues more than one group at
// the gate. Measured at c16d32k32x11 (docs/mkopt/starve): the waiver alone left every connection
// active with gate queues up to 16 deep, 3x the deferred-head polls (344-399M per run vs 136M)
// and 15% less throughput than the waiver with this bound.
inline bool strict_lean_group_cap(const Client* client) {
#ifdef TOMO_STRICT7STARVE_NC_UNFAIR
    (void)client;
    return false;  // negative-control: the unfixed admission (no per-connection bound)
#else
    return client && client->atomic_groups_io() >= order::kLeanGroupsPerConnection;
#endif
}
#endif
// BUGS9: the waiver above for the default (and switch-off strict) engine (Server::
// atomic_admit_over): a group of a connection that holds no admitted group is admitted above a
// window that refuses only because it is full; the overshoot is bounded by the limit. A resumed
// blocking move has no origin client; its IO names the connection in waiver_client.
// INT10A: one mechanism for every engine. The lean engine had its own copy (strict_lean_admit_over
// over an unbounded AtomicAdmissionCredits::admit_over), applied only where an origin client was
// passed (scatter groups, scripts, EXEC): its resumed blocking moves and its FLUSH had no waiver,
// the shape that starved a resumed BLMOVE behind MSET hogs (blockwake f8). Every engine now takes
// this one function on every admission path bugs9 covers (scatter groups and scripts, resumed
// blocking moves, FLUSH; EXEC and script_window_resume test the same predicate and bound), with
// bugs9's overshoot bound; the lean engine's telemetry (LeanWindowOver) and its negative-control
// (TOMO_STRICT7STARVE_NC_UNFAIR) live in Server::atomic_admit_over.
inline bool atomic_window_waiver(Server& server, uint32_t owner_io, const Client* client,
                                 uint64_t& admission_token, bool force) {
    if (!client) client = server.thread(owner_io).atomic_admission_state().waiver_client;
    return client && !client->has_atomic_group_io() &&
           server.atomic_admit_over(owner_io, admission_token, force);
}

template <bool ScriptOnly>
[[gnu::always_inline]] inline ScatterPrepare xshard_prepare_body(
    Server& server, Op& op, ScatterArenaPool& pool, uint32_t owner_io, uint64_t origin_conn_id,
    ScatterDispatch& dispatch, bool force_atomic, Client* origin_client) {
    const bool all_shards = !ScriptOnly && ((op.spec->flags & CmdFlags::AllShards) ||
                                            ((op.spec->flags & CmdFlags::ConfigRoute) &&
                                             command_config_routes_all_shards(op, force_atomic)));
    Kind kind;
    if constexpr (ScriptOnly)
        kind = Kind::Script;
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

    // MOVE is classified as Renamenx. Keep its name decoding in that cold
    // branch so RANDOMKEY's extra setup cannot enlarge ordinary read scopes.
    if constexpr (!ScriptOnly)
        if (kind == Kind::Renamenx && op.cmd_name().eq_icase("move")) {
            // Both ordinary dispatch and EXEC already identified this operation's
            // keys from one map. Never resolve a second map during lowering.
            if (!multidb_prepare_move(server, op)) return ScatterPrepare::Error;
        }

    if constexpr (!ScriptOnly) {
        if (kind == Kind::Script)
            return xshard_prepare_script(server, op, pool, owner_io, origin_conn_id, dispatch,
                                         force_atomic, origin_client);
    }

    // DEBUG RELOAD/LOADAOF are asynchronous all-owner loads. Publish that fact before any file
    // planning so FLIP refuses instead of entering a quiescence transaction concurrently. A count
    // (not a bool) makes overlapping refused/debug attempts unable to clear each other's witness.
    struct RuntimeLoadingGuard {
        Server* server = nullptr;
        bool active = false;
        ~RuntimeLoadingGuard() {
            if (active) server->loading_end();
        }
    } loading_guard;
    if (kind == Kind::DebugReload || kind == Kind::DebugLoadAof) {
        if (!server.loading_begin()) {
            reply_err(op.sink(), "ERR loading is not allowed while FLIP is in progress");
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
        if (!command_validate_script_route(op, script_first, script_count,
                                           claim_first_enabled ? &script_metadata : nullptr))
            return ScatterPrepare::Error;
        // Zero/one-key and feature-off activations retain the established local route. The later
        // ScriptRoute pass owns the exact CROSSSLOT refusal when a disabled boot sees >1 owner.
        if (script_count <= 1 || server.script_crossshard_max_bytes() == 0 ||
            server.script_crossshard_workbench_bytes() == 0 ||
            server.script_crossshard_cut_slots() == 0)
            return ScatterPrepare::NotScatter;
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
                if (!prepare_debug_loadaof(server, op, owner_io, origin_client, aof_reload_base,
                                           aof_reload_increments))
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
    if (kind == Kind::Bitop) {
        BitOperation operation;
        if (!bitop_operation(op.arg(1), operation)) {
            reply_syntax(op.sink());
            return ScatterPrepare::Error;
        }
        if (operation == BitOperation::Not && op.argc() != 4) {
            reply_err(op.sink(), "ERR BITOP NOT must be called with a single source key.");
            return ScatterPrepare::Error;
        }
    }

    uint64_t sinter_limit = 0;
    LcsOptions lcs_options;
    uint32_t sinter_count = 0;
    // LCS parses its trailing option words on IO, exactly like SINTERCARD: the owners receive a
    // fully validated request and the parsed scalars ride in the arena header.
    if (kind == Kind::Lcs && !lcs_parse_options(op, lcs_options)) return ScatterPrepare::Error;
    if (kind == Kind::Sintercard) {
        // Both scalars come from getRangeLongFromObject with a message of their own, so an
        // unparseable numkeys and a numkeys of 0 answer alike, and likewise for LIMIT. Only the
        // "more keys than arguments" case has its own text.
        int64_t parsed = 0;
        if (!parse_i64(op.arg(1), parsed) || parsed < 1) {
            reply_err(op.sink(), "ERR numkeys should be greater than 0");
            return ScatterPrepare::Error;
        }
        if (static_cast<uint64_t>(parsed) > op.argc() - 2) {
            reply_err(op.sink(), "ERR Number of keys can't be greater than number of args");
            return ScatterPrepare::Error;
        }
        sinter_count = static_cast<uint32_t>(parsed);
        const uint32_t tail = 2 + sinter_count;
        if (tail < op.argc()) {
            int64_t parsed_limit = 0;
            if (tail + 2 != op.argc() || !op.arg(tail).eq_icase("limit")) {
                reply_syntax(op.sink());
                return ScatterPrepare::Error;
            }
            if (!parse_i64(op.arg(tail + 1), parsed_limit) || parsed_limit < 0) {
                reply_err(op.sink(), "ERR LIMIT can't be negative");
                return ScatterPrepare::Error;
            }
            sinter_limit = static_cast<uint64_t>(parsed_limit);
        }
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

    uint32_t mpop_count = 0;
    bool pop_edge = false;
    uint64_t pop_count = 1;
    if ((kind == Kind::Lmpop || kind == Kind::Zmpop) &&
        !parse_mpop(op, kind, mpop_count, pop_edge, pop_count))
        return ScatterPrepare::Error;
    if (kind == Kind::Lmpop || kind == Kind::Zmpop) key_hints.count = mpop_count;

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
    const bool atomic_pop = (atomic_enabled || script_guard) && is_atomic_pop_kind(kind);
    const bool atomic_group = atomic_write || atomic_apply || atomic_pop;
    const bool atomic_direct = atomic_apply && kind == Kind::Rename;

    bool copy_replace = false, from_left = false, to_left = false;
    if (kind == Kind::Copy) {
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
                    return ScatterPrepare::Error;
                }
                if (db < INT32_MIN || db > INT32_MAX) {
                    reply_err(op.sink(),
                              "ERR value is out of range, value must between "
                              "-2147483648 and 2147483647");
                    return ScatterPrepare::Error;
                }
                if (db < 0 || uint64_t(db) >= server.cfg().databases) {
                    reply_err(op.sink(), "ERR DB index is out of range");
                    return ScatterPrepare::Error;
                }
                i += 2;
            } else {
                reply_syntax(op.sink());
                return ScatterPrepare::Error;
            }
        }
    }
    if (kind == Kind::Lmove) {
        if (!(op.arg(3).eq_icase("left") || op.arg(3).eq_icase("right")) ||
            !(op.arg(4).eq_icase("left") || op.arg(4).eq_icase("right"))) {
            reply_syntax(op.sink());
            return ScatterPrepare::Error;
        }
        from_left = op.arg(3).eq_icase("left");
        to_left = op.arg(4).eq_icase("left");
    } else if (kind == Kind::Rpoplpush) {
        from_left = false;
        to_left = true;
    }

    XshardKeyPlan classified_keys;
    if (!classify_keys(op, kind, key_hints, classified_keys)) {
        reply_err(op.sink(), "ERR internal cross-shard key classification error");
        return ScatterPrepare::Error;
    }
    const uint32_t key_count = key_count_for(classified_keys);
    RouteKey route_stack[kRouteStack];
    RouteKey* routes = route_stack;
    if (key_count > kRouteStack) {
        routes = new (std::nothrow) RouteKey[key_count];
        if (!routes) {
            set_oom(op);
            return ScatterPrepare::Error;
        }
    }
    for (uint32_t i = 0; i < key_count; i++) {
        const uint32_t arg = key_arg_for(classified_keys, i);
        const uint64_t hash = FlatStore::hash_key(op.arg(arg));
        routes[i] = RouteKey{hash, arg, server.router().shard_of(hash)};
    }

    // Only top-level IO dispatch can prebuild. MULTI child preparation (no origin_client)
    // keeps its owner materialization. MSETNX must probe existence before building anything.
    const bool io_prebuild =
        kind == Kind::Mset && origin_client && server.thread_mode() == ThreadMode::Fused;
    bool foreign_external = false;
    if (io_prebuild) {
        for (uint32_t i = 0; i < key_count; i++) {
            if (server.worker_of_shard(routes[i].shard) != owner_io &&
                l4prebuild_policy(op.arg(routes[i].arg + 1).n)) {
                foreign_external = true;
                break;
            }
        }
    }

    // Every explicit key, including a STORE destination, must agree before taking localfast.
    if (key_count) {
        bool same_owner = true;
        for (uint32_t i = 1; i < key_count; i++) same_owner &= routes[i].shard == routes[0].shard;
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
        if (same_owner && !force_atomic && !sort_deref_group && !foreign_external &&
            kind != Kind::Pfcount && kind != Kind::Pfmerge && !op.cmd_name().eq_icase("move") &&
            (!(op.spec->flags & CmdFlags::Blocking) || xread_local) &&
            (!xread_kind || xread_local)) {
            op.shard = routes[0].shard;
            op.hash = routes[0].hash;
            op.mark_local_xshard();
            if (atomic_group) server.thread(owner_io).note_atomic_localfast();
            if (routes != route_stack) delete[] routes;
            return ScatterPrepare::NotScatter;
        }
    }

    uint32_t phase1_first =
        (is_store_setop(kind) || is_store_zsetop(kind) || (is_geo_kind(kind) && geo_route.store) ||
         kind == Kind::Bitop || kind == Kind::Zrangestore ||
         (kind == Kind::Sort && sort_options.store))
            ? 1u
            : 0u;
    uint32_t group_cap = 0;
    if (kind == Kind::AllShards || kind == Kind::DebugReload || kind == Kind::DebugLoadAof ||
        kind == Kind::DebugBorrowCount || kind == Kind::DbsizeExact || kind == Kind::Keys ||
        kind == Kind::RandomKey || kind == Kind::DatabaseInfo || kind == Kind::Swapdb) {
        group_cap = kind == Kind::RandomKey && !force_atomic ? 1 : server.nshards();
    } else if (atomic_write) {
        bool seen[256] = {};
        for (uint32_t i = phase1_first; i < key_count; i++)
            if (!seen[static_cast<uint32_t>(routes[i].shard)]) {
                seen[static_cast<uint32_t>(routes[i].shard)] = true;
                group_cap++;
            }
    } else {
        for (uint32_t i = phase1_first; i < key_count; i++) {
            bool first = true;
            for (uint32_t prior = phase1_first; prior < i; prior++)
                if (routes[prior].shard == routes[i].shard) {
                    first = false;
                    break;
                }
            group_cap += first;
        }
    }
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
    const bool read_fanout =
        group_cap > 1 && !(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite));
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
        claim_first_enabled = (op.spec->flags & CmdFlags::Write) &&
            script_metadata.can_write;
#ifdef TOMO_CLAIMFIRST_RO_NEGATIVE_CONTROL
        claim_first_enabled = true;
#endif
        if (claim_first_enabled) {
            if (function_is_fcall(op)) hint_identity = FlatStore::hash_key(op.arg(1));
            else if (op.cmd_name().eq_icase("evalsha"))
                hint_identity = script_hint_identity(op.arg(1));
            else hint_identity = script_hint_identity(Slice(script_metadata.eval_digest, 16));
        }
    }
#ifdef TOMO_CLAIMFIRST_IDENTITY_NEGATIVE_CONTROL
        // Falsifier: remove the shared EVAL/EVALSHA identity at dispatch.
        if (op.cmd_name().eq_icase("evalsha")) hint_identity ^= 1;
#endif
    const bool claim_first = claim_first_enabled &&
#if TOMO_STRICT_BUILD
        true; // R5: a writing script never leaves a certification bracket open across waves.
#else
        !script_readonly_hint(server, owner_io, hint_identity);
#endif
#if TOMO_STRICT_BUILD
    // MKOPT item 3: an optimistic lean attempt reads each key at its owner's current M and copies
    // every value at collect time, so it holds no per-IO cut slot (only the claim fallback does).
    const bool strict_lean = order::strict_lean_request &&
        (kind == Kind::Mget || kind == Kind::Exists || kind == Kind::Touch) && !force_atomic;
#endif
    const bool needs_snapshot = !claim_first &&
#if TOMO_STRICT_BUILD
                                !strict_lean &&
#endif
                                (kind == Kind::Script || sort_deref_snapshot ||
#if TOMO_STRICT_BUILD
                                kind == Kind::Pfcount || kind == Kind::RandomKey ||
#endif
                                (!force_atomic && (tracking || read_fanout) &&
                                 (key_count || kind == Kind::Keys || kind == Kind::DbsizeExact) &&
                                 !(atomic_write && kind == Kind::Mset) && !latest_msetnx));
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
    // AT4.12 §3.2: a cross-shard script never refuses. It waits for one of four optimistic slots
    // on its IO (per-IO FIFO, frame left unconsumed) instead of the old BUSY, and jumps over the
    // general 8-cut window (its own slots bound it). The slot is counted in txn_group_prepare,
    // after the last exit that could still refuse it.
    if constexpr (ScriptOnly) {
        if (!script_window_admissible(server, owner_io, origin_client, force_atomic || claim_first)) {
            if (routes != route_stack) delete[] routes;
            return ScatterPrepare::Backpressure;
        }
    } else if (needs_snapshot &&
               (server.multi_retry_lane(owner_io).cut_waiting ||
                ((atomic_mode & ~Server::kAtomicEnabledBit) && !pool.can_register_snapshot())) &&
               !cut_window_admits(server, pool, owner_io, origin_client, op)) {
        if (routes != route_stack) delete[] routes;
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
        if (routes != route_stack) delete[] routes;
        return ScatterPrepare::Backpressure;
    }
#endif
    if (claim_first && origin_client->rob().in_flight() != 0) {
        if (routes != route_stack) delete[] routes;
        return ScatterPrepare::Backpressure;
    }
    bool admitted = false;
    uint64_t admission_generation = 0;
#if TOMO_STRICT_BUILD
    // STRICT7STARVE: at most kLeanGroupsPerConnection admitted groups per connection; the frame
    // waits unconsumed until one of its connection's groups retires (script_window_resume).
    if (atomic_group && !force_atomic && strict_lean_group_cap(origin_client)) {
        if (routes != route_stack) delete[] routes;
        return ScatterPrepare::Backpressure;
    }
#endif
    if (atomic_group && !force_atomic) {
        const bool force = kind == Kind::Script || script_guard;
        if (!server.atomic_try_admit(owner_io, admission_generation, force)) {
#if !TOMO_STRICT_BUILD
            // A waiver here often admits just one frame. The next needs a
            // normal credit and closes the parser's writeback group. Retry
            // on normal credits up to the original FIFO deadline, including
            // when earlier groups have retired since the first refusal.
            if (kind == Kind::Mset && dispatch.buffered_suffix && origin_client &&
                !origin_client->has_atomic_group_io() && !origin_client->capacity_expired() &&
                server.atomic_window_full_only(force)) {
                if (routes != route_stack) delete[] routes;
                return ScatterPrepare::BatchWait;
            }
#endif
            if (!atomic_window_waiver(server, owner_io, origin_client, admission_generation, force)) {
                if (routes != route_stack) delete[] routes;
                return ScatterPrepare::Backpressure;
            }
        }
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
    const size_t bytes =
        arena_layout_bytes(kind, key_count, group_cap, server.nshards(), atomic_write, atomic_apply,
                           server.nthreads(), sort_options.deref);
#endif
    if (bytes == std::numeric_limits<size_t>::max() || bytes > UINT32_MAX) {
        if (admitted) server.atomic_retire_group(owner_io, admission_generation);
        if (routes != route_stack) delete[] routes;
        set_oom(op);
        return ScatterPrepare::Error;
    }
    bool pooled = false;
    void* memory = pool.acquire(bytes, pooled);
    if (!memory) {
        if (admitted) server.atomic_retire_group(owner_io, admission_generation);
        if (routes != route_stack) delete[] routes;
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
    state->atomic_direct = atomic_direct;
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
    if (__builtin_expect(admitted, false)) server.atomic_apply_open(owner_io, state->apply_open);
    state->pooled = pooled;
    state->owner_io = owner_io;
    state->owner_slots = server.nthreads();
    state->admission_generation = admission_generation;
    state->origin_conn_id = origin_conn_id;
    state->script_coordinator_shard = kind == Kind::Script && key_count ? routes[0].shard : -1;
    // One wall-clock read per cross-shard group, taken here because this is the point the
    // connection's program order already uses for the commit cut a few lines below. Every owner of
    // this group then answers deadlines against this one instant, which is what the reference does
    // for a multi-key read (redis pins server.mstime for the whole command).
    state->now_cut_ms = now_realtime_ms();
    state->arena_bytes = static_cast<uint32_t>(bytes);
    state->key_count = key_count;
    state->group_cap = group_cap;
    state->shard_slots = (atomic_write || atomic_apply) ? server.nshards() : 0;
    state->phase1_first = phase1_first;
    state->copy_replace = copy_replace;
    state->from_left = from_left;
    state->to_left = to_left;
    state->pop_edge = pop_edge;
    state->pop_count = pop_count;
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
    // MSET is a blind replacement. Registering a read cut for it only pins predecessors across a
    // deep pipeline; atomic-ON MSETNX and delete keep their dispatch snapshot for existence.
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
    for (uint32_t i = 0; i < key_count; i++)
        state->keys[i] = KeyRef{routes[i].hash, routes[i].arg, routes[i].shard};
    if (routes != route_stack) delete[] routes;

    // Carry finished foreign external MSET values through the existing candidate ownership.
    // Local/embedded values, MSETNX and split mode retain owner-side materialization. No arena
    // pointer is captured, and the usual unpublished/abort cleanup frees every unused anchor.
    if (foreign_external) {
        for (uint32_t i = 0; i < key_count; i++) {
            KeyRef& key = state->keys[i];
            if (server.worker_of_shard(key.shard) == owner_io ||
                !l4prebuild_policy(op.arg(key.arg + 1).n))
                continue;
            key.key_anchor = xshard_make_string(op.arg(key.arg), op.arg(key.arg + 1));
            key.stable_object = key.key_anchor;
            if (!key.key_anchor) {
                set_oom(op);
                xshard_abandon_unpublished(state, pool, owner_io);
                return ScatterPrepare::Error;
            }
        }
    }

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
        if (prepared_kind == Kind::RandomKey && !force_atomic)
            randomkey_begin(*state, op);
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
    } else {
        build_initial_groups(*state);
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
            state->debug_conditional_deadline = conditional_deadline;
    }
    // TEST HOOK arming, after the groups exist so a lead shard can be named. Only cross-shard READS
    // arm it: they are the commands whose fragments each answer at their own moment.
    if (__builtin_expect(state->nsub > 1, false) && prepared_kind != Kind::DatabaseInfo &&
        prepared_kind != Kind::DebugBorrowCount &&
        !(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))) {
        const uint32_t fanout_defer = server.debug_atomic_fanout_defer();
        if (__builtin_expect(fanout_defer != 0, false)) {
            state->debug_fanout_lead = state->groups[0].shard;
            state->debug_fanout_deadline = now_ns() + static_cast<uint64_t>(fanout_defer) * 1000ull;
        }
    }
    // TEST HOOK arming for the cross-owner script GATHER wave. A script is a Write row, so it can
    // never reach the read-only arm above; it gets its own deadline, consumed in the Read phase.
    if (__builtin_expect(prepared_kind == Kind::Script, false)) {
        const uint32_t stage_defer = server.debug_script_stage_defer();
        if (__builtin_expect(stage_defer != 0, false)) state->debug_script_defer_us = stage_defer;
    }
    state->pending.store(initialize_owner_completion(*state), std::memory_order_relaxed);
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
        (((state->atomic_apply || state->kind == Kind::Msetnx) &&
          !claim_first && !txn_group_prepare(*state, server, owner_io, &pool)) ||
         ((state->atomic_write || state->atomic_direct) && !aof_prepare_scatter_group(*state)))) {
        xshard_abandon_unpublished(state, pool, owner_io);
        set_oom(op);
        return ScatterPrepare::Error;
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
        // Split hands RUN to IO; fused retains an owner RUN task.
        state->script_front_run = server.thread_mode() == ThreadMode::Split;
#ifdef TOMO_FRONTLUA_NEGATIVE_CONTROL
        state->script_front_run = false;
#endif
        server.script_claim_first_lane(owner_io).starts.fetch_add(1, std::memory_order_relaxed);
    } else if (claim_first_enabled) {
        server.script_claim_first_lane(owner_io).readonly_uses.fetch_add(1, std::memory_order_relaxed);
    }
    dispatch.state = state;
    dispatch.nshards = state->nsub;
    dispatch.barrier = state->barrier;
    dispatch.atomic_write = state->atomic_group;
    if (prepared_kind == Kind::Swapdb && !server.databases().admit_swap(state)) {
        xshard_abandon_unpublished(state, pool, owner_io);
        dispatch = {};
        return ScatterPrepare::Backpressure;
    }
    return ScatterPrepare::Ready;
}

int32_t xshard_dispatch_shard(const ScatterDispatch& dispatch, uint32_t index) {
    if (!dispatch.state) return -1;
    return index < dispatch.state->nsub ? dispatch.state->groups[index].shard : -1;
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

void xshard_abandon_unpublished(ScatterState* state, ScatterArenaPool& pool, uint32_t owner_io) {
    if (!state) return;
    if (state->kind == Kind::Script) script_window_retire(*state);
    // No task was published, hence no AtomicEntry can name these counts. Clear only the pre-counted
    // phantom pins; ordinary destruction must leave installed-node lifetime accounting untouched.
    clear_unpublished_owner_record_refs(*state);
    xshard_destroy(state, pool, owner_io);
}

void xshard_destroy(ScatterState* state, ScatterArenaPool& pool, uint32_t owner_io) {
    if (state && state->server && state->kind == Kind::Swapdb)
        state->server->databases().release_swap(state);
    if (!state) return;
    if (__builtin_expect(atomic_tripwire_enabled(), false)) atomic_tripwire_forget_scope(state);
    if (state->owner_io != owner_io) std::abort();
    if (state->snapshot_registered && state->server)
        pool.unregister_snapshot(*state->server, state, state->owner_io);
#if TOMO_STRICT_BUILD
    // STRICT14 LEANWIN: a lean reader still holding its slot (abandoned before publication, a
    // closing connection, shutdown, or retired before the IO's refresh saw window_done) returns it.
    if (state->strict_lean) pool.lean_slot_release(state);
#endif
    // Ordinary completions closed this on the owner that installed the last record; this arm is the
    // one that matters for a group torn down BEFORE dispatch (no owner ever sees it).
    if (state->server) state->server->atomic_apply_close(owner_io, state->apply_open);
    if (state->admitted && state->server) {
        state->server->atomic_retire_group(state->owner_io, state->admission_generation);
        state->admitted = false;
        state->server->atomic_credit_doorbell(state->owner_io);
    }
    if (state->script_certifier && state->server) {
        state->server->script_finish_certification();
        state->script_certifier = false;
    }
    // BUGS15: a FLUSH destroyed while it still holds its admission-barrier count drops it here
    // (this IO's own thread rings the IOs parked behind the barrier).
    if (TxnGroupAttempt* attempt = state->group_attempt(); __builtin_expect(
            attempt && attempt->flush_barrier.load(std::memory_order_relaxed), false) &&
        state->server && attempt->flush_barrier.exchange(false, std::memory_order_acq_rel))
        state->server->census_barrier_lower(owner_io, true);
    if (state->runtime_loading && state->server) {
        state->server->loading_end();
        state->runtime_loading = false;
    }
    if (state->aof_group && state->aof_group->ticket.load(std::memory_order_acquire) == 0)
        aof_abort_scatter_group(*state);
    const bool pooled = state->pooled;
    free_state_contents(*state);
    state->retired = true;
    if (state->record_refs.load(std::memory_order_acquire) != 0 ||
        state->watch_refs.load(std::memory_order_acquire) != 0) {
        pool.defer_destroy(state);
        return;
    }
    free_state_key_anchors(*state);
    state->~ScatterState();
    pool.release(state, pooled);
}

bool xshard_is_local(const Op& op) { return op.local_xshard(); }

void xshard_aof_emit(const Task& task, Shard& shard, Op& op, AofOwnerContext& context) {
    ScatterState& state = *task.scatter;
    if (state.kind == Kind::Flush) {
        flush_aof_emit(state, shard, op);
        return;
    }
    if (!xshard_owner_mutation_phase(state, op)) return;
    if (state.atomic_group) {
        if (!state.aof_group) return;
        ShardGroup* group = group_for(state, shard.id());
        if (!group || !group->count) return;
        AofProducer& producer = shard.store().aof();
        if (!producer.begin_group(state.aof_group)) return;
        bool ok = true;
        for (uint32_t i = 0; i < group->count; i++) {
            const uint32_t pos = state.key_order[group->begin + i];
            const KeyRef& key = state.keys[pos];
            ok &= state.atomic_pop
                      ? producer.record_group_visible_post_image(shard.store(), key.hash,
                                                                 op.arg(key.arg))
                      : producer.record_group_post_image(shard.store(), key.hash, op.arg(key.arg));
        }
        ok &= producer.finish_group();
        if (!ok) aof_abort_scatter_group(state);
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
#if TOMO_STRICT_BUILD
    const bool unit = group->count > 1;  // strict13aof: this shard's records replay whole
    if (unit) shard.store().aof().begin_unit();
#endif
    for (uint32_t i = 0; i < group->count; i++) {
        const uint32_t pos = state.key_order[group->begin + i];
        const KeyRef& key = state.keys[pos];
        (void)shard.store().aof().record_post_image(shard.store(), key.hash, op.arg(key.arg),
                                                    context);
    }
#if TOMO_STRICT_BUILD
    if (unit) (void)shard.store().aof().end_unit(&context);
#endif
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
    auto emit = [&](uint32_t arg) {
        if (arg >= op.argc()) return;
        const Slice key = op.arg(arg);
        (void)shard.store().aof().record_post_image(shard.store(), FlatStore::hash_key(key), key,
                                                    context);
    };
#if TOMO_STRICT_BUILD
    // strict13aof: a local multi-key command's records replay whole or not at all (one unit).
    bool unit = false;
    switch (kind) {
        case Kind::Mset:
        case Kind::Msetnx: unit = op.argc() > 3; break;
        case Kind::Del:
        case Kind::Unlink: unit = op.argc() > 2; break;
        case Kind::Rename:
        case Kind::Renamenx:
        case Kind::Copy:
        case Kind::Smove:
        case Kind::Lmove:
        case Kind::Rpoplpush:
        case Kind::Lmpop:
        case Kind::Zmpop: unit = true; break;
        default: break;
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
#endif
    switch (kind) {
        case Kind::Mset:
        case Kind::Msetnx:
            for (uint32_t arg = 1; arg < op.argc(); arg += 2) emit(arg);
            break;
        case Kind::Del:
        case Kind::Unlink:
            for (uint32_t arg = 1; arg < op.argc(); arg++) emit(arg);
            break;
        case Kind::Rename:
        case Kind::Renamenx:
        case Kind::Copy:
        case Kind::Smove:
        case Kind::Lmove:
        case Kind::Rpoplpush:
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
            uint32_t numkeys = 0;
            bool edge = false;
            uint64_t count = 1;
            if (!parse_mpop(op, kind, numkeys, edge, count)) return;
            for (uint32_t i = 0; i < numkeys; i++) emit(2 + i);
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

void script_clear_attempt(ScatterState& state, Op& op) {
#if TOMO_STRICT_BUILD
    if (state.strict_script_reads)
        for (uint32_t sid = 0; sid < state.server->nshards(); ++sid)
            state.strict_script_reads[sid] = order::ReadCollect{};
#endif
    op.clear_reply();
    if (state.status) std::memset(state.status, 0, state.key_count);
    for (uint32_t i = 0; i < state.key_count; i++) {
        state.images[i] = ObjectImage{};
        state.apply[i] = ObjectImage{};
        state.keys[i].stable_object = nullptr;
        if (state.keys[i].key_anchor) {
            kvobj_free(state.keys[i].key_anchor);
            state.keys[i].key_anchor = nullptr;
        }
    }
    state.script_staged_bytes.store(0, std::memory_order_relaxed);
    state.script_conflict.store(false, std::memory_order_relaxed);
    notify_discard_speculative(state.notify);
    // Re-arm on fresh staged state. A nine-conflict witness must open nine
    // different READ windows, rather than race an already expired deadline.
    if (state.debug_script_defer_us)
        state.debug_script_defer_deadline = now_ns() + uint64_t{state.debug_script_defer_us} * 1000;
}

uint32_t script_select_positions(ScatterState& state, ScriptPhase phase) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < state.key_count; i++) {
        bool selected = phase == ScriptPhase::Read || phase == ScriptPhase::Unpin;
        if (phase == ScriptPhase::Validate) selected =
#if TOMO_STRICT_BUILD
            !state.script_has_writes ||
#endif
            (state.status[i] & 1u) != 0;
        if (phase == ScriptPhase::Apply) selected = (state.status[i] & 2u) != 0;
        if (selected) state.hop2[count++] = i;
    }
    return count;
}

template <bool IofusedPrivateQueue>
ScriptPostResult script_post_phase(Server& server, ThreadCtx& self, Ring& ring, const Task& source,
                                   ScatterState& state, ScriptPhase phase) {
    state.script_phase = phase;
    state.phase = phase == ScriptPhase::Apply ? 2 : 1;
    // AT4.12 TEST HOOKS, armed here so the shared deferral gate (xshard_task_should_defer) keeps
    // PRE's code. DEBUG SCRIPT-APPLY-DEFER parks every APPLY owner but the coordinator's through
    // the generic fan-out park (one lead, one deadline); DEBUG SCRIPT-STAGE-WATCH counts READ
    // launches of the watched connection, after its cut is chosen.
    if (phase == ScriptPhase::Apply) {
        if (const uint32_t us = server.debug_script_apply_defer()) {
            state.debug_fanout_lead = state.script_coordinator_shard;
            state.debug_fanout_deadline = now_ns() + uint64_t{us} * 1000;
        }
    } else if (phase == ScriptPhase::Read) {
        server.note_debug_script_stage_watch(state.origin_conn_id);
    }

    int32_t one_shard = -1;
    if (phase == ScriptPhase::Run) {
        one_shard = state.script_coordinator_shard;
    } else {
        const uint32_t count = script_select_positions(state, phase);
        reset_groups(state);
        build_groups(state, state.hop2, count);
        if (!state.nsub) return ScriptPostResult::Empty;
    }

    uint32_t needed[kMaxThreads] = {};
    uint32_t participants[kMaxThreads];
    uint32_t nparticipants = 0;
    if (phase == ScriptPhase::Run) {
        const uint32_t tid = server.worker_of_shard(one_shard);
        participants[nparticipants++] = tid;
        needed[tid] = 1;
    } else {
        for (uint32_t i = 0; i < state.nsub; i++) {
            const uint32_t tid = server.worker_of_shard(state.groups[i].shard);
            if (needed[tid]++ == 0) participants[nparticipants++] = tid;
        }
    }
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        if (scatter_task_free_slots<IofusedPrivateQueue>(server.thread(tid), self.id()) <
            needed[tid])
            return ScriptPostResult::Full;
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
    if (phase == ScriptPhase::Run) {
        ThreadCtx& owner = server.thread(participants[0]);
        const Task post{source.client, source.op_id, one_shard, &state};
        if (!scatter_post_task_quiet<IofusedPrivateQueue>(owner, self.id(), post, self.sig()))
            std::abort();
        owner.flush_task_notify(self.id(), ring, self.sig());
        return ScriptPostResult::Posted;
    }

    Task posts[256];
    uint16_t begin[kMaxThreads];
    uint32_t cursor = 0;
    for (uint32_t p = 0; p < nparticipants; p++) {
        begin[p] = static_cast<uint16_t>(cursor);
        cursor += needed[participants[p]];
        needed[participants[p]] = begin[p];
    }
    for (uint32_t i = 0; i < state.nsub; i++) {
        const uint32_t tid = server.worker_of_shard(state.groups[i].shard);
        posts[needed[tid]++] = Task{source.client, source.op_id, state.groups[i].shard, &state};
    }
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        const uint32_t end = p + 1 < nparticipants ? begin[p + 1] : cursor;
        ThreadCtx& owner = server.thread(tid);
        if (!scatter_post_tasks_quiet<IofusedPrivateQueue>(owner, self.id(), posts + begin[p],
                                                           end - begin[p], self.sig()))
            std::abort();
        owner.flush_task_notify(self.id(), ring, self.sig());
    }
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
    // except the zero-copy borrow, which zc_min == UINT32_MAX already makes unreachable here --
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

struct ScriptAccessScope {
    explicit ScriptAccessScope(Op& op, uint8_t* access, uint32_t count) {
        script_cross_access_begin(op, access, count);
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

void notify_script_expiries(Shard&, Op&, ScatterState&, ShardGroup&);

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
                shard.store().atomic_script_unpin(key.hash, op.arg(key.arg));
                state.server->note_script_key_released();
                state.script_pinned[pos] = 0;
            }
        }
    } pins{state, shard, op, group};
    state.server->note_script_apply_owner();
    const bool admitted =
        group.count && (state.status[state.key_order[group.begin]] & kScriptFunctionAdmitted);
    FunctionMemoryScope memory_scope(shard.store(), admitted);
    const auto result = execute_atomic_apply(task, shard, op, execution_owner);
    if (result == ScatterTaskResult::Complete && !state.aborted.load(std::memory_order_acquire))
        notify_script_expiries(shard, op, state, group);
    return result;
}

#ifdef TOMO_STORE_REGRESSION_TEST
void (*script_front_test_run)() = nullptr;
#endif

[[gnu::noinline]] ScatterTaskResult script_run_body(ScatterState& state, Op& op,
    const TypeLimits& limits, const StreamLimits& stream_limits, uint32_t notify_mask,
    Shard* owner) {
    if (owner) state.server->note_script_run();
    Shard* work = script_workbench(*state.server, state.script_coordinator_shard,
                                   limits, stream_limits);
#if TOMO_STRICT_BUILD
    // This is a private copy of the accepted owner images. Its nested Redis
    // calls must still carry a finite read context (including _RO activations).
    work->store().atomic_set_read_context(state.server->atomic_snapshot(), state.origin_conn_id);
#endif
    work->store().clear();
    // The private shard is outside owner config publication. Refresh its
    // observers for every attempt, including escalated and same-owner
    // multi-shard scripts. The scatter's batch publishes only at commit.
    work->set_notify_mask(notify_mask);
    // The workbench is a shard object of its own, so xshard_execute's cut does not reach
    // it; give it the same instant explicitly.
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
        state.now_cut_ms);
#endif
    for (uint32_t pos = 0; pos < state.key_count; pos++) {
        const KeyRef& key = state.keys[pos];
        const WorkError loaded =
            apply_image<false>(*work, op.arg(key.arg), key.hash, state.images[pos], true);
        if (loaded != WorkError::None) {
            state.final_error = loaded;
            state.aborted.store(true, std::memory_order_release);
            return ScatterTaskResult::Complete;
        }
    }
    if (work->store().object_bytes() > state.server->script_crossshard_workbench_bytes()) {
        state.final_error = WorkError::Maxmemory;
        state.aborted.store(true, std::memory_order_release);
        return ScatterTaskResult::Complete;
    }
    op.clear_reply();
    const uint64_t workbench_hits = work->stats().hits;
    const uint64_t workbench_misses = work->stats().misses;
    {
        ScriptAccessScope access(op, state.status, state.key_count);
        struct Admission {
            bool armed;
            explicit Admission(const bool* value) : armed(value != nullptr) {
                if (armed) script_memory_admission(value);
            }
            ~Admission() { if (armed) script_memory_admission(nullptr); }
        } admission(owner ? nullptr : &state.group_attempt()->script_memory_admitted);
#ifdef TOMO_STORE_REGRESSION_TEST
        if (script_front_test_run) script_front_test_run();
#endif
        if (!owner) state.server->note_script_run();
        script_run_with_observers(*work, op);
    }
    // Front runs return lookup deltas through the activation; the coordinator's owner
    // folds them when releasing its anchor after the decision. Never touch a foreign shard.
    if (owner) {
        owner->stats().hits += work->stats().hits - workbench_hits;
        owner->stats().misses += work->stats().misses - workbench_misses;
    } else {
        state.group_attempt()->script_lookup_hits = work->stats().hits - workbench_hits;
        state.group_attempt()->script_lookup_misses = work->stats().misses - workbench_misses;
    }
    if (work->store().object_bytes() > state.server->script_crossshard_workbench_bytes()) {
        state.final_error = WorkError::Maxmemory;
        state.aborted.store(true, std::memory_order_release);
        return ScatterTaskResult::Complete;
    }
    for (uint32_t pos = 0; pos < state.key_count; pos++) {
        if (!(state.status[pos] & 2u)) continue;
        const KeyRef& key = state.keys[pos];
        // Image collection is a physical copy, not another script read.
        // Preserve an elapsed SET for its real owner to reap and notify.
        KvObj* value = work->store().find_resident(key.hash, op.arg(key.arg));
        if (!serialize_object(value, state.apply[pos])) {
            state.final_error = WorkError::Oom;
            state.aborted.store(true, std::memory_order_release);
            break;
        }
    }
    return ScatterTaskResult::Complete;
}

// Histogram slices must include RUN even though there is no executor RUN task.
// The existing recorder merges physical-thread slices at IO retirement.
// Drain: the snapshot drain's own copy (see script_front_resume), never folded with the IO pass's.
template <bool Drain = false>
[[gnu::no_icf]] void script_run_front_body(Server& server, ThreadCtx& self, ScatterState& state,
                                           Op& op) {
    server.script_claim_first_lane(self.id()).front_runs.fetch_add(1, std::memory_order_relaxed);
    const auto& attempt = *state.group_attempt();
    auto run = [&] {
        script_run_body(state, op, attempt.script_type_limits, attempt.script_stream_limits,
                        attempt.script_notify_mask, nullptr);
    };
    if (server.latency_tracking()) {
        LatencyTrackingPart latency(self.id(), &op);
        run();
    } else run();
}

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
                if (!shard.store().atomic_script_pin(key.hash, op.arg(key.arg))) {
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
            strict_collect_enter(collect, shard, state.server->atomic_snapshot(), state.now_cut_ms, false);
            PinnedNowMs strict_time(shard, collect.now);
            order::ReadCollectScope scope(&collect);
            shard.store().atomic_set_read_context(collect.cut, state.origin_conn_id);
#else
            shard.store().atomic_set_read_context(state.script_cut, state.origin_conn_id);
#endif
            uint64_t local_bytes = 0;
            for (uint32_t i = 0; i < group->count; i++) {
                const uint32_t pos = state.key_order[group->begin + i];
                const KeyRef& key = state.keys[pos];
                KvObj* value = shard.store().find(key.hash, op.arg(key.arg));
                if (!serialize_object(value, state.images[pos])) {
                    group->error = WorkError::Oom;
                    state.aborted.store(true, std::memory_order_release);
                    break;
                }
                local_bytes +=
                    sizeof(ObjectImage) + op.arg(key.arg).n + state.images[pos].payload.size();
            }
            shard.store().atomic_clear_read_epoch();
            const uint64_t total =
                state.script_staged_bytes.fetch_add(local_bytes, std::memory_order_relaxed) +
                local_bytes;
            state.server->note_script_stage_owner(local_bytes);
            if (total > state.server->script_crossshard_max_bytes()) {
                state.script_stage_limit = true;
                group->error = WorkError::Oom;
                state.aborted.store(true, std::memory_order_release);
            }
            return ScatterTaskResult::Complete;
        }
        case ScriptPhase::Run: {
#if TOMO_STRICT_BUILD
            if (state.strict_script_reads && !state.group_attempt()) {
                auto& collect = state.strict_script_reads[shard.id()];
                strict_collect_enter(collect, shard, state.server->atomic_snapshot(), state.now_cut_ms, false);
            }
#endif
            return script_run_body(state, op, shard.type_limits(), shard.stream_limits(),
                                   shard.notify_mask(), &shard);
        }
        case ScriptPhase::Validate:
#if TOMO_STRICT_BUILD
            if (!state.script_has_writes) {
                auto& collect = state.strict_script_reads[shard.id()];
                strict_collect_enter(collect, shard, state.server->atomic_snapshot(), state.now_cut_ms, false);
                if (!strict_collect_validate(collect, shard, *state.server, state.origin_conn_id))
                    state.script_conflict.store(true, std::memory_order_release);
                return ScatterTaskResult::Complete;
            }
#endif
            state.server->note_script_validate_owner();
            for (uint32_t i = 0; i < group->count; i++) {
                const uint32_t pos = state.key_order[group->begin + i];
                const KeyRef& key = state.keys[pos];
                if (shard.store().atomic_script_changed(key.hash, op.arg(key.arg),
                                                        state.script_cut)) {
                    state.script_conflict.store(true, std::memory_order_release);
                    break;
                }
            }
            return ScatterTaskResult::Complete;
        case ScriptPhase::Unpin:
            for (uint32_t i = 0; i < group->count; i++) {
                const uint32_t pos = state.key_order[group->begin + i];
                if (!state.script_pinned[pos]) continue;
                if (state.script_apply_after_unpin && (state.status[pos] & 2u)) continue;
                const KeyRef& key = state.keys[pos];
                shard.store().atomic_script_unpin(key.hash, op.arg(key.arg));
                state.server->note_script_key_released();
                state.script_pinned[pos] = 0;
            }
            return ScatterTaskResult::Complete;
        case ScriptPhase::Place:
            // AT4.12: a separate phase and a cold callee keep the optimistic phases (inlined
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
//   * a failed check retries the whole wave once; a second failure hands the frame to its IO,
//     which runs today's claim fallback (synthetic read-only EXEC under read claims).
// No MultiExecState, participant ring or join polling exists on the optimistic path, no per-IO
// cut slot is held (values are copies taken inside the owner step that read them, so no MVCC
// cleanup can free anything this reader still references), and no wblat slow scope is taken
// (MGET/EXISTS/TOUCH are not Heavy rows).
enum class StrictLeanStep : uint8_t { Accept, Waiting };

void strict_lean_reset_values(ScatterState& state) {
    for (uint32_t i = 0; state.values && i < state.key_count; ++i) {
        ValueSlot& slot = state.values[i];
        if (slot.kind == ValueKind::Owned) delete[] slot.ptr;
        slot.ptr = nullptr;
        slot.len = 0;
        slot.kind = ValueKind::Nil;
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
    LookupNoTouch no_touch(store, state.kind == Kind::Exists);
    for (uint32_t i = 0; i < group.count; i++) {
        const uint32_t pos = state.key_order[group.begin + i];
        const KeyRef& key = state.keys[pos];
        const Slice name = op.arg(key.arg);
        order::resolved_versioned = false;
        order::resolved_ticket = 0;
        order::resolved_undecided = false;
        order::resolved_horizon = UINT64_MAX;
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
        if (state.kind != Kind::Mget) {
            state.status[pos] = object != nullptr;
            continue;
        }
        if (!object || static_cast<Type>(object->type) != Type::String) continue;
        ValueSlot& slot = state.values[pos];
        if (object->is_int()) {
            slot.len = i64_to_dec(slot.small, object->int_value());
            slot.kind = ValueKind::Inline;
            continue;
        }
        // Item 3: always a private copy, taken inside this owner step.
        KvObjRawReadBuffer raw;
        const Slice value = kvobj_string_value(object, raw);
        char* buffer = slot.copy_buffer(value.n);
        if (value.n) std::memcpy(buffer, value.p, value.n);
    }
    return ScatterTaskResult::Complete;
}

// The owner validation wave: strict_collect_validate's per-key certificate on the group's owner.
[[gnu::noinline]] ScatterTaskResult strict_lean_validate(ScatterState& state, ShardGroup& group,
                                                         Shard& shard, Op& op) {
    FlatStore& store = shard.store();
    const order::LeanGroup& lean = state.strict_lean->groups[&group - state.groups];
    bool equal = lean.marks != nullptr && store.strict_marks() == lean.marks &&
                 store.strict_epoch() == lean.epoch;
    const uint64_t cut = state.server->atomic_snapshot();
    // The common instant chosen by the coordinator, raised to this shard's watermark and clock.
    const int64_t now = std::max({state.now_cut_ms, order::read_wall_ms(),
                                  store.strict_expired_through()});
    if (now < lean.now) equal = false;
    if (equal && now != lean.now && store.field_expire_count() != 0) equal = false;
    for (uint32_t i = 0; equal && i < group.count; i++) {
        const KeyRef& key = state.keys[state.key_order[group.begin + i]];
        if (store.strict_key_mark(key.hash) != state.strict_lean->keys[state.key_order[group.begin + i]].mark)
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
//     except through an operation sequenced after that store on O_k. A shard-wide change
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
    int64_t now = order::read_wall_ms();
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
        if (scatter_task_free_slots<IofusedPrivateQueue>(server.thread(participants[p]), self.id()) <
            needed[participants[p]])
            return false;
    // Policy-2 per-fragment completion flags restart with the wave (atomic: the IO may read them).
    for (uint32_t g = 0; g < state.nsub; g++)
        if (!owner_check_only || state.strict_lean->groups[g].owner_check)
            std::atomic_ref<uint8_t>(state.groups[g].wb_done).store(0, std::memory_order_relaxed);
    state.pending.store(count, std::memory_order_release);
    for (uint32_t p = 0; p < nparticipants; p++) {
        const uint32_t tid = participants[p];
        Task posts[256];
        uint32_t n = 0;
        for (uint32_t g = 0; g < state.nsub; g++) {
            if (owner_check_only && !state.strict_lean->groups[g].owner_check) continue;
            if (server.worker_of_shard(state.groups[g].shard) != tid) continue;
            posts[n++] = Task{state.strict_lean->client, state.strict_lean->op, state.groups[g].shard,
                              &state};
        }
        ThreadCtx& owner = server.thread(tid);
        if (!scatter_post_tasks_quiet<IofusedPrivateQueue>(owner, self.id(), posts, n, self.sig()))
            std::abort();
        owner.flush_task_notify(self.id(), ring, self.sig());
    }
    return true;
}

// Second failed attempt, a database map change, or no task room: today's claim fallback,
// dispatched by the owning IO (strict_lean_fallback in multi.inc). The Op stays unfinished,
// so the connection's hold on its keys continues.
StrictLeanStep strict_lean_handoff(Server& server, ThreadCtx& self, Ring& ring, ScatterState& state) {
#ifdef TOMO_CORE_CONCURRENCY_TEST
    order::test_strict_lean_fallbacks.fetch_add(1, std::memory_order_relaxed);
#endif
    strict_lean_reset_values(state);
    state.strict_lean->node.next = nullptr;
    state.strict_lean->node.unit = &state;
    state.strict_lean->node.kind = MultiRetryNode::Kind::StrictLean;
    state.strict_lean->node.owner_io = state.owner_io;
    // The retry consumer may destroy the state as soon as it is published.
    const uint32_t owner_io = state.owner_io;
    multi_enqueue_node(server, owner_io, state.strict_lean->node);
    server.thread(owner_io).wake_if_parked(ring, self.sig());  // a parked IO polls no lane
    return StrictLeanStep::Waiting;
}

template <bool IofusedPrivateQueue>
StrictLeanStep strict_lean_retry(Server& server, ThreadCtx& self, Ring& ring, ScatterState& state) {
    strict_order_note(server, self.id(), StrictOrderEvent::MkreadRetries);
#ifdef TOMO_CORE_CONCURRENCY_TEST
    order::test_strict_lean_retries.fetch_add(1, std::memory_order_relaxed);
#endif
#ifndef TOMO_STRICT3_READ_NO_FALLBACK
    // MKOPT3 item 2: two more optimistic attempts than prototype A before the claim fallback.
    if (state.strict_lean->attempt >= order::kLeanAttempts)
        return strict_lean_handoff(server, self, ring, state);
#endif
    strict_lean_reset_values(state);
    state.strict_lean->wave = 0;
    ++state.strict_lean->attempt;
    state.now_cut_ms = now_realtime_ms();  // the new attempt's expiry cut
    strict_order_note(server, self.id(), StrictOrderEvent::MkreadAttempts);
    if (!strict_lean_post<IofusedPrivateQueue>(server, self, ring, state, false))
        return strict_lean_handoff(server, self, ring, state);
    return StrictLeanStep::Waiting;
}

// Runs on the thread that completed the wave's last fragment.
template <bool IofusedPrivateQueue>
StrictLeanStep strict_lean_round2(Server& server, ThreadCtx& self, Ring& ring,
                                  ScatterState& state) {
    if (state.strict_lean->wave) {
        state.strict_lean->wave = 0;
        if (!state.strict_lean->failed.load(std::memory_order_relaxed)) return StrictLeanStep::Accept;
        return strict_lean_retry<IofusedPrivateQueue>(server, self, ring, state);
    }
#ifdef TOMO_MKOPT_NC_SKIP_ROUND2
    return StrictLeanStep::Accept;  // negative-control: round 2 skipped
#endif
    // A database map published after routing makes the routed namespaces stale: re-route.
    if (DatabaseMap::Read(server.databases()).epoch() != state.strict_lean->map_epoch)
        return strict_lean_handoff(server, self, ring, state);
#ifndef TOMO_MKOPT_NC_ALWAYS_CHECK
    if (state.nsub == 1) {  // one owner step at one cut: one instant
        strict_order_note(server, self.id(), StrictOrderEvent::MkreadLeanSingle);
        return StrictLeanStep::Accept;
    }
#endif
    int64_t instant = 0;
    if (!strict_lean_remote_check(state, instant))
        return strict_lean_retry<IofusedPrivateQueue>(server, self, ring, state);
    bool owner = false, versioned = false;
    for (uint32_t g = 0; g < state.nsub; ++g) {
        owner |= state.strict_lean->groups[g].owner_check != 0;
        versioned |= state.strict_lean->groups[g].versioned != 0;
    }
    if (!owner) {
        strict_order_note(server, self.id(), StrictOrderEvent::MkreadLeanRemote);
        if (versioned) strict_order_note(server, self.id(), StrictOrderEvent::MkreadLeanVremote);
        return StrictLeanStep::Accept;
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
// Proof obligation (extends P1 (1) of strict_lean_remote_check and docs/mkopt/README.txt): the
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
    const uint32_t owner_io = state.owner_io;
    multi_enqueue_node(server, owner_io, state.strict_lean->node);
    server.thread(owner_io).wake_if_parked(ring, self.sig());  // a parked IO polls no lane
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
    // compile-only trials in docs/txnorder2/mget-trials count this store too:
    // stack residence restores MGET/DEL/UNLINK and scan instruction counts.
    std::conditional_t<TOMO_SINGLE_DATABASE, const volatile uint32_t, const uint32_t>
        execution_owner = owner_thread_id;
    const bool notify = (op.spec->flags & CmdFlags::NotifySelected) != 0 || shard.has_watches();
    NotifyExecutionScope notify_scope(shard, op, notify, shard.notify_order_base());
    ScatterState& state = *task.scatter;
    /* TOMO_TOOL_ANCHOR aoforder-expiry */
    // ONE EXPIRY CUT FOR THE WHOLE FAN-OUT. Before this, each fragment compared deadlines against
    // its own executor's per-pass clock, so an eight-owner MGET could report a key alive on one
    // owner and elapsed on another -- a keyspace that existed at no instant. Cheap enough to be
    // unconditional on the cross-shard path: two stores in, two out, and single-shard commands
    // never reach this function at all.
    PinnedNowMs now_cut(shard,
#if TOMO_STRICT_BUILD
        order::read_collect && order::read_collect->store == &shard.store()
            ? order::read_collect->now :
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
    ShardGroup& group = *group_for(state, shard.id()); /* TOMO_TOOL_ANCHOR lottery-read-fragment */
    if (shard.store().atomic_has_records() && xshard_owner_mutation_phase(state, op))
        for (uint32_t i = 0; i < group.count; ++i) {
            const KeyRef& key = state.keys[state.key_order[group.begin + i]];
            cancel_applied_scripts(shard.store(), key.hash, op.arg(key.arg), &state);
        }
    if (xshard_owner_mutation_phase(state, op) && shard.has_watches()) {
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
    if (!state.atomic_write && shard.store().atomic_has_records()) {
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
            ? state.server->atomic_snapshot() :
#endif
        state.atomic_pop && state.phase == 1 && state.pop_retry_snapshot != UINT64_MAX
            ? state.pop_retry_snapshot
            : state.snapshot;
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
            if (!shard.store().atomic_prepare_capacity(group.count)) {
                group.error = WorkError::InsertFailed;
                state.aborted.store(true, std::memory_order_release);
                return ScatterTaskResult::Complete;
            }
            const uint32_t owner_slot = state.server->executor_slot(execution_owner);
            if (owner_slot >= state.owner_slots) std::abort();
            auto* owner_refs = &state.owner_record_refs[owner_slot].nodes;
            const bool copy_record_keys = state.kind == Kind::Del || state.kind == Kind::Unlink;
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
            if (state.kind == Kind::Msetnx) {
                if (!txn_group_ready(state, shard, op)) {
                    shard.store().atomic_discard_group(pending_entry);
                    return state.aborted.load(std::memory_order_acquire)
                               ? ScatterTaskResult::Complete
                               : ScatterTaskResult::Defer;
                }
                for (uint32_t i = 0; i < group.count; i++) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    const KeyRef& key = state.keys[pos];
                    if (!txn_group_touch(state, shard, key.hash, op.arg(key.arg), false)) {
                        shard.store().atomic_discard_group(pending_entry);
                        return state.aborted.load(std::memory_order_acquire)
                                   ? ScatterTaskResult::Complete
                                   : ScatterTaskResult::Defer;
                    }
                    if (notify ? shard.store_find<true>(key.hash, op.arg(key.arg))
                               : shard.store().find(key.hash, op.arg(key.arg))) {
                        state.aborted.store(true, std::memory_order_release);
                        shard.store().atomic_discard_group(pending_entry);
                        return ScatterTaskResult::Complete;
                    }
                }
            }
            // Atomic string installs bypass FlatStore::insert(). Keep the common path to one
            // predicted-cold gate; only an enabled n class performs the visibility probes. The
            // records remain on the scatter sidecar and are discarded if the group later aborts.
            if (notify && __builtin_expect(notify_flat_enabled(&shard, NOTIFY_NEW), false) &&
                (state.kind == Kind::Mset || state.kind == Kind::Msetnx)) {
                for (uint32_t i = 0; i < group.count; i++) {
                    const uint32_t pos = state.key_order[group.begin + i];
                    const KeyRef& key = state.keys[pos];
                    const Slice key_slice = op.arg(key.arg);
                    bool duplicate = false;
                    for (uint32_t prior = 0; prior < i; prior++) {
                        const uint32_t p = state.key_order[group.begin + prior];
                        duplicate = state.keys[p].hash == key.hash &&
                                    op.arg(state.keys[p].arg) == key_slice;
                        if (duplicate) break;
                    }
                    if (!duplicate && !shard.store().atomic_find_tracked(key.hash, key_slice))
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
                    if (!shard.store().atomic_admit(op.arg(key.arg), key.key_anchor)) {
                        group.error = WorkError::Maxmemory;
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
            for (uint32_t i = 0; i < group.count; i++) {
                const uint32_t pos = state.key_order[group.begin + i];
                KeyRef& key = state.keys[pos];
                const Slice key_slice = op.arg(key.arg);
                KvObj* visible = (state.kind == Kind::Mset || state.kind == Kind::Msetnx)
                                     ? nullptr
                                     : (notify ? shard.store_find<true>(key.hash, key_slice)
                                               : shard.store().find(key.hash, key_slice));
                if (state.kind == Kind::Del || state.kind == Kind::Unlink) {
                    bool duplicate = false;
                    for (uint32_t prior = 0; prior < i; prior++) {
                        const uint32_t p = state.key_order[group.begin + prior];
                        const Slice prior_key = op.arg(state.keys[p].arg);
                        duplicate = state.keys[p].hash == key.hash && prior_key == key_slice;
                        if (duplicate) break;
                    }
                    state.status[pos] = visible && !duplicate;
                    // DEL installs no object of its own. atomic_install_group copies key identity
                    // into this owner span's packed record tail before the record is published.
                    KvObj* old = shard.store().atomic_install_group(pending_entry, key.hash,
                                                                    key_slice, nullptr);
                    if (old) parked_bytes += kvobj_size(old);
                    installed++;
                    continue;
                }

                KvObj* value = key.key_anchor;
                if (!value || key.stable_object != value) std::abort();
                KvObj* old =
                    shard.store().atomic_install_group(pending_entry, key.hash, key_slice, value);
                if (old) parked_bytes += kvobj_size(old);
                installed_bytes += kvobj_size(value);
                key.key_anchor = nullptr;
                installed++;
            }
            if (installed) {
                shard.store().atomic_finish_group_install(parked_bytes, installed_bytes);
                shard.store().atomic_publish_group(pending_entry, state.kind == Kind::Script || state.multi_child);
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

        // SORT's second read wave has concrete keys but no argv positions. Each request is executed
        // only by its routed owner, under the ReadEpochGuard and PinnedNowMs installed above.
        if (sort_deref_gathering(state)) {
            SortDerefState& sort = *state.sort_deref;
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
            auto gather = [&]<bool Tracked, bool Notify>() __attribute__((noinline)) {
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
                    ValueSlot& slot = state.values[pos];
                    if (object->is_int()) {
                        slot.len = i64_to_dec(slot.small, object->int_value());
                        slot.kind = ValueKind::Inline;
                        continue;
                    }
                    KvObjRawReadBuffer raw;
                    const Slice value = kvobj_string_value(object, raw);
                    slot.len = value.n;
                    const uint32_t cutover = std::min<uint32_t>(shard.zc_min(), ValueSlot::kInline);
                    bool copy = shard.zc_min() == UINT32_MAX || value.n < cutover;
                    if (copy) {
                        char* buffer = slot.copy_buffer(value.n);
                        if (value.n) std::memcpy(buffer, value.p, value.n);
                    } else {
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

        if (state.phase != 2 && state.kind == Kind::Xread) {
            for (uint32_t i = 0; i < group.count; i++) {
                const uint32_t pos = state.key_order[group.begin + i];
                const KeyRef& key = state.keys[pos];
                StreamID cursor{};
                StreamID upper{};
                bool latest = false;
                bool bounded = false;
                if (state.blocking_origin) {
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
                if (state.blocking_origin) {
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
                const StreamReadResult read = stream_xread_gather(
                    shard, op.arg(key.arg), key.hash, cursor, latest, state.xread_count,
                    image.payload, bounded ? &upper : nullptr);
                image.present = read == StreamReadResult::Ready;
                if (read == StreamReadResult::WrongType)
                    state.status[pos] = static_cast<uint8_t>(WorkError::WrongType);
                else if (read == StreamReadResult::Oom)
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
            // CD5.4: admit a DENYOOM mover on every participating owner before hop two
            // changes anything. An over-budget shard evicts or refuses, like Redis.
            if (__builtin_expect(op.spec->flags & CmdFlags::DenyOom, false))
                admit_denyoom_mover(shard, op, state, group);
            return ScatterTaskResult::Complete;
        }

        if (state.phase == 2) { /* TOMO_TOOL_ANCHOR lottery-move-remove */
            if (state.kind == Kind::Lmpop || state.kind == Kind::Zmpop)
                return execute_live_pop(task, shard, op);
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
                    shard.has_watches() && shard.store().find_no_touch(key.hash, op.arg(key.arg));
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
                op.spec->handler(shard, op);
                return ScatterTaskResult::Complete;
            }
            case Kind::DebugReload: {
#if TOMO_STRICT_BUILD
                shard.store().strict_mark_epoch();
#endif
                if (!shard.watch_all_write_ready(state.multi_parent)) {
                    if (!state.multi_child) shard.note_txn_boundary(Shard::TxnBlindNote);
                    return ScatterTaskResult::Defer;
                }
                if (!state.multi_child) shard.clear_txn_boundary_notes(Shard::TxnBlindNote);
                auto foreign_read_scope = shard.store().foreign_read_poison_guard();
                if (state.reload_plan && state.reload_plan->flush) {
                    if (!shard.store().atomic_tombstone_all()) return ScatterTaskResult::Retry;
                    shard.store().clear();
                }
                std::string error;
                if (!state.reload_plan ||
                    !snapshot_load_shard(*state.reload_plan, *state.server, shard, error)) {
                    group.error = WorkError::Corrupt;
                    return ScatterTaskResult::Complete;
                }
                return ScatterTaskResult::Complete;
            }
            case Kind::DebugLoadAof: {
#if TOMO_STRICT_BUILD
                shard.store().strict_mark_epoch();
#endif
                if (!shard.watch_all_write_ready(state.multi_parent)) {
                    if (!state.multi_child) shard.note_txn_boundary(Shard::TxnBlindNote);
                    return ScatterTaskResult::Defer;
                }
                if (!state.multi_child) shard.clear_txn_boundary_notes(Shard::TxnBlindNote);
                auto foreign_read_scope = shard.store().foreign_read_poison_guard();
                if (!shard.store().atomic_tombstone_all()) return ScatterTaskResult::Retry;
                shard.store().clear();
                if (!state.aof_reload_base && state.aof_reload_increments.empty()) {
                    group.error = WorkError::Corrupt;
                    return ScatterTaskResult::Complete;
                }
                std::string error;
                if (state.aof_reload_base &&
                    !snapshot_load_shard(*state.aof_reload_base, *state.server, shard, error)) {
                    std::fprintf(stderr, "DEBUG LOADAOF base failed on shard %d: %s\n", shard.id(),
                                 error.c_str());
                    group.error = WorkError::Corrupt;
                    return ScatterTaskResult::Complete;
                }
                for (const auto& increment : state.aof_reload_increments) {
                    if (!aof_load_shard(*increment, *state.server, shard, error)) {
                        std::fprintf(stderr, "DEBUG LOADAOF increment failed on shard %d: %s\n",
                                     shard.id(), error.c_str());
                        group.error = WorkError::Corrupt;
                        return ScatterTaskResult::Complete;
                    }
                }
                return ScatterTaskResult::Complete;
            }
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
                // F1 (rlorder): a single-shard MSET reaches this general path instead of the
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
                if (!group.aux) group.aux = new GroupAux;
#if TOMO_STRICT_BUILD
                if (state.strict_random_probe) {
                    // BUGS15: one owner invocation at the read cut. A miss fails this optimistic
                    // attempt (its single participant then fails validation): never a nil reply.
                    if (!shard.store().random_probe(group.aux->randomkey, op.physical_db,
                                                    order::kStrictRandomProbes)) {
                        // Probe mode is requested only for the strict single-reply reader, whose
                        // participant always collects (multi_execute.inc): a miss must fail it.
                        if (!order::read_collect) std::abort();
                        order::read_collect->failed = true;
                    }
                    return ScatterTaskResult::Complete;
                }
#endif
                // EXEC already owns an all-shard transaction image; retain its
                // fixed participant mask and reservoir counts, one key per shard.
                return shard.store().random_live(group.aux->randomkey, op.physical_db,
                                                 state.multi_child)
                           ? ScatterTaskResult::Complete
                           : ScatterTaskResult::Retry;
            case Kind::Keys: {
                if (!group.aux) group.aux = new GroupAux;
                const Slice pattern = op.arg(1);
#if TOMO_STRICT_BUILD
                // STRICT11INFO: a strict KEYS walks under whole-shard read claims under write load
                // (every writer of the shard waits): 4096 home slots per owner step, not 256, so the
                // walk takes 16x fewer owner passes (470 ms -> see docs/strict/info11 at 4 M keys).
                constexpr uint32_t kKeysStep = 4096;
#else
                constexpr uint32_t kKeysStep = 256;
#endif
                group.scan_cursor = shard.store().scan(group.scan_cursor, kKeysStep, [&](KvObj* object) {
                    const Slice key = object->key();
                    const uint64_t hash = FlatStore::hash_key(key);
                    if (key.ns == op.physical_db &&
                        shard.store().atomic_physical_key_visible(hash, key,
#if TOMO_STRICT_BUILD
                                                                 read_snapshot) &&
#else
                                                                 state.snapshot) &&
#endif
                        command_glob_match(pattern, key))
                        group.aux->keys_result.emplace_back(key.p, key.n);
                });
                if (group.scan_cursor) return ScatterTaskResult::Retry;
                shard.store().atomic_for_each_side_key(
#if TOMO_STRICT_BUILD
                    read_snapshot,
#else
                    state.snapshot,
#endif
                    [&](Slice key) {
                    if (key.ns == op.physical_db && command_glob_match(pattern, key))
                        group.aux->keys_result.emplace_back(key.p, key.n);
                });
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
                            shard.store().embed_budget_percent() != 25) {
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
                                : xshard_make_string(op.arg(destination.arg),
                                                     kvobj_string_value(object, raw),
                                                     image.expire_at_ms, false, reserve_ttl_slot,
                                                     &shard.store(), destination.shard != uint32_t(shard.id()));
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
            default:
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
                    if (sort_source) zset_sort_promote(shard, key.hash, op.arg(key.arg), notify);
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
                return ScatterTaskResult::Complete;
        }
    } catch (const std::bad_alloc&) {
        group.error = WorkError::Oom;
        return ScatterTaskResult::Complete;
    }
}

void script_snapshot_done(Server& server, ScatterState& state) {
    script_window_release(state);
    if (state.snapshot_registered &&
        !state.snapshot_complete.exchange(true, std::memory_order_acq_rel))
        server.note_atomic_snapshot_complete(state.owner_io);
}

// Reuse the attempt's retry word: Executing attempts cannot be wounded or change
// their deadline. Cancellation is consumed by the driver, so owners retain every
// claim until Lua has stopped and the normal decision is published.
void script_front_cancel(ScatterState& state) {
    if (state.script_front_run)
        state.group_attempt()->retry_after_ns.fetch_or(TxnGroupAttempt::kFrontCancelled,
                                                       std::memory_order_release);
}
bool script_front_cancelled(const ScatterState& state) {
    return state.script_front_run &&
        (state.group_attempt()->retry_after_ns.load(std::memory_order_acquire) &
         TxnGroupAttempt::kFrontCancelled);
}

void script_engine_error_reply(Op& op, ScatterState& state, WorkError error) {
    op.clear_reply();
    if (state.script_stage_limit) {
        reply_err(op.sink(), "ERR cross-shard script staging limit exceeded");
    } else if (error == WorkError::Maxmemory) {
        reply_maxmemory_oom(op);
    } else {
        reply_work_error(op, error == WorkError::None ? WorkError::Oom : error);
    }
}

// Drives one activation from wave to wave. Exactly ONE thread is inside the switch below at any
// moment: the one that took `pending` to zero, which cannot happen until the poster has released
// its own reference. An empty wave, or a wave whose tasks all finished before the poster let go,
// is driven onward by this thread in the loop rather than by recursion -- an OCC retry storm would
// otherwise recurse once per restart.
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
                // AT4-WOUND-1 is fixed elsewhere. A script never consumes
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
                if (state.script_front_run) {
                    state.script_phase = ScriptPhase::Run;
                    state.group_attempt()->script_front_task = task;
                    state.group_attempt()->script_front_waiting = true;
                    // The retry consumer may retire the state as soon as it is published.
                    const uint32_t owner_io = state.owner_io;
                    multi_enqueue_node(server, owner_io, attempt->retry);
                    server.thread(owner_io).wake_if_parked(ring, self.sig());
                    return ScatterFinish::Waiting;
                } else if (!launch(ScriptPhase::Run)) return outcome;
                driving = true;
                continue;
            }
            case ScriptPhase::Pin: {
                WorkError error = WorkError::None;
                if (script_group_error(state, error) ||
                    state.aborted.load(std::memory_order_acquire)) {
                    server.note_script_abort_oom();
                    script_engine_error_reply(op, state, error);
                    state.script_apply_after_unpin = false;
                    state.script_commit_after_unpin = false;
                    if (!launch(ScriptPhase::Unpin)) return outcome;
                    driving = true;
                    continue;
                }
                state.script_pins_live = true;
                // All intents now exist. A write before this point is part of the new
                // cut; every write after it is forced through MVCC and can be validated.
                state.script_cut = server.atomic_snapshot();
                state.script_staged_bytes.store(0, std::memory_order_relaxed);
                // TEST HOOK: the park window opens HERE, not at prepare. The point of the
                // hook is to expose the interval between "every declared key is reserved
                // and the cut is chosen" and "the owners actually read", which is the
                // interval AMENDMENT 1 is about.
                if (__builtin_expect(state.debug_script_defer_us != 0, false) &&
                    state.debug_script_defer_deadline == 0)
                    state.debug_script_defer_deadline =
                        now_ns() + static_cast<uint64_t>(state.debug_script_defer_us) * 1000ull;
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
                    state.script_apply_after_unpin = false;
                    state.script_commit_after_unpin = false;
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
                    if (script_front_cancelled(state))
                        return script_group_final(server, self, ring, task, op, WorkError::Oom);
                    if (state.aborted.load(std::memory_order_acquire))
                        return script_group_final(server, self, ring, task, op, state.final_error);
                    // The escalated attempt holds Write claims on every declared key, so its
                    // APPLY validates nothing: clearing the read-set bit makes the optimistic
                    // validation in execute_atomic_apply (shared with MSET) select no key.
                    state.script_has_writes = false;
                    for (uint32_t i = 0; i < state.key_count; ++i) {
                        state.script_has_writes |= (state.status[i] & 2u) != 0;
                        state.status[i] &= ~1u;
                    }
                    if (!state.script_has_writes)
                        return script_group_final(server, self, ring, task, op, WorkError::None);
                    if (!launch(ScriptPhase::Apply)) return outcome;
                    driving = true;
                    continue;
                }
                if (state.aborted.load(std::memory_order_acquire)) {
                    server.note_script_abort_oom();
                    script_engine_error_reply(op, state, state.final_error);
                    notify_discard_speculative(state.notify);
                    state.script_apply_after_unpin = false;
                    state.script_commit_after_unpin = false;
                    if (!launch(ScriptPhase::Unpin)) return outcome;
                    driving = true;
                    continue;
                }
                state.script_has_writes = false;
                for (uint32_t i = 0; i < state.key_count; i++)
                    state.script_has_writes |= (state.status[i] & 2u) != 0;
                // A read-only activation already has a legal serialization point at script_cut: PIN
                // forced every later writer to preserve the predecessor read by STAGE. It therefore
                // needs neither an OCC validation wave nor a commit ticket.
                if (!state.script_has_writes) {
#if TOMO_STRICT_BUILD
                    state.script_conflict.store(false, std::memory_order_relaxed);
                    if (!launch(ScriptPhase::Validate)) return outcome;
#else
                    server.note_script_activation();
                    state.script_apply_after_unpin = false;
                    state.script_commit_after_unpin = false;
                    if (!launch(ScriptPhase::Unpin)) return outcome;
#endif
                    driving = true;
                    continue;
                }
                // Certification through APPLY is deliberately exclusive. Two activations
                // can STAGE and RUN concurrently, but without this seam both can validate
                // the same predecessor before either has installed a candidate, producing a
                // classic lost update. A loser restages instead of parking an executor;
                // plain writers remain fully concurrent and are caught by the ordinary
                // read-set validation below.
                if (!server.script_try_certification()) {
                    if (__builtin_expect(server.debug_script_escalate_force(), false)) {
                        state.script_escalate_after_unpin = true;
                        state.script_apply_after_unpin = false;
                        if (!launch(ScriptPhase::Unpin)) return outcome;
                        driving = true;
                        continue;
                    }
                    if (state.script_retries++ < server.script_crossshard_conflict_retries()) {
                        server.note_script_retry();
                        script_clear_attempt(state, op);
                        state.script_cut = server.atomic_snapshot();
                        if (!launch(ScriptPhase::Read)) return outcome;
                        driving = true;
                        continue;
                    }
                    state.script_escalate_after_unpin = true;
                    state.script_apply_after_unpin = false;
                    state.script_commit_after_unpin = false;
                    if (!launch(ScriptPhase::Unpin)) return outcome;
                    driving = true;
                    continue;
                }
                state.script_certifier = true;
#if TOMO_STRICT_BUILD
                order::assert_gate(op, order::kThreads, "script certification draw");
#endif
                state.script_ticket = server.atomic_commit_reserve();
#if TOMO_STRICT_BUILD
                op.ord_record_x(state.script_ticket);
#endif
                state.script_ticket_live = true;
                state.script_conflict.store(false, std::memory_order_relaxed);
                if (!launch(ScriptPhase::Validate)) return outcome;
                driving = true;
                continue;

            case ScriptPhase::Validate:
#if TOMO_STRICT_BUILD
                if (!state.script_has_writes) {
                    if (state.script_conflict.load(std::memory_order_acquire)) {
#ifdef TOMO_STRICT3_READ_NO_FALLBACK
                        const bool retry = true;
#else
                        const bool retry = ++state.script_retries < order::kReadCollectAttempts;
#endif
                        if (retry) {
                            server.note_script_retry();
                            script_clear_attempt(state, op);
                            state.now_cut_ms = now_realtime_ms();
                            if (!launch(ScriptPhase::Read)) return outcome;
                        } else {
                            state.script_escalate_after_unpin = true;
                            state.script_apply_after_unpin = false;
                            state.script_commit_after_unpin = false;
                            if (!launch(ScriptPhase::Unpin)) return outcome;
                        }
                    } else {
                        server.note_script_activation();
                        state.script_apply_after_unpin = false;
                        state.script_commit_after_unpin = false;
                        if (!launch(ScriptPhase::Unpin)) return outcome;
                    }
                    driving = true;
                    continue;
                }
#endif
                if (state.script_conflict.load(std::memory_order_acquire)) {
                    if (!state.script_ticket_live) std::abort();

#if TOMO_STRICT_BUILD
                    server.atomic_commit_publish(state.script_ticket);
#else
                    server.atomic_commit_publish();
#endif  // publish the unused reservation
                    state.script_ticket_live = false;
                    if (!state.script_certifier) std::abort();
                    server.script_finish_certification();
                    state.script_certifier = false;
                    if (__builtin_expect(server.debug_script_escalate_force(), false)) {
                        state.script_escalate_after_unpin = true;
                        state.script_apply_after_unpin = false;
                        if (!launch(ScriptPhase::Unpin)) return outcome;
                        driving = true;
                        continue;
                    }
                    if (state.script_retries++ < server.script_crossshard_conflict_retries()) {
                        server.note_script_retry();
                        script_clear_attempt(state, op);
                        state.script_cut = server.atomic_snapshot();
                        if (!launch(ScriptPhase::Read)) return outcome;
                        driving = true;
                        continue;
                    }
                    state.script_escalate_after_unpin = true;
                    state.script_apply_after_unpin = false;
                    state.script_commit_after_unpin = false;
                    if (!launch(ScriptPhase::Unpin)) return outcome;
                    driving = true;
                    continue;
                }
                // Release read-only intents before rebuilding the APPLY groups. Write intents
                // survive until their owner's installation, so an intervening ordinary write
                // draws a ticket and the final owner-side validation can reject the stale image.
                state.script_apply_after_unpin = true;
                state.script_commit_after_unpin = false;
                if (!launch(ScriptPhase::Unpin)) return outcome;
                driving = true;
                continue;

            case ScriptPhase::Unpin:
                state.script_pins_live = false;
                if (state.script_escalate_after_unpin)
                    return script_escalate_handoff(server, self, ring, task, op);
                if (state.script_apply_after_unpin) {
                    state.script_apply_after_unpin = false;
                    if (!launch(ScriptPhase::Apply)) return outcome;
                    driving = true;
                    continue;
                }
                if (state.script_commit_after_unpin) {
                    state.script_commit_after_unpin = false;
                    if (!state.script_ticket_live) std::abort();

#if TOMO_STRICT_BUILD
                    server.atomic_commit_publish(state.script_ticket);
#else
                    server.atomic_commit_publish();
#endif
                    state.script_ticket_live = false;
                    server.note_script_activation();
                }
                script_snapshot_done(server, state);
                return ScatterFinish::Final;

            case ScriptPhase::Apply: {
                WorkError error = state.final_error;
                bool failed = script_group_error(state, error) ||
                              state.aborted.load(std::memory_order_acquire);
                if (state.group_attempt()) {
                    if (state.script_conflict.load(std::memory_order_acquire))
                        return script_escalate_handoff(server, self, ring, task, op);
                    return script_group_final(
                        server, self, ring, task, op,
                        failed && error == WorkError::None ? WorkError::Oom : error);
                }
                if (!failed) {
#if TOMO_STRICT_BUILD
                    // strict13aof: the GCMT's slot before the script's ticket is published.
                    if (state.aof_group) {
                        AofOwnerContext aof_context{self.id(), &ring, &self.sig()};
                        (void)aof_prepare_commit(server.aof(), state.aof_group, aof_context);
                    }
#endif
                    uint64_t undecided = 0;
                    if (!state.epoch.compare_exchange_strong(undecided, state.script_ticket,
                                                             std::memory_order_acq_rel)) {
                        if (undecided != kAtomicCancelledEpoch) std::abort();
                        state.script_conflict.store(true, std::memory_order_release);
                        state.aborted.store(true, std::memory_order_release);
                        failed = true;
                    }
                }
                if (failed) {
                    const bool conflict = state.script_conflict.load(std::memory_order_acquire);
                    if (!conflict) server.note_script_abort_oom();
                    state.aborted.store(true, std::memory_order_release);
#if TOMO_STRICT_BUILD
                    aof_abort_prepared(server.aof(), state.aof_group, ring);
#else
                    aof_abort_scatter_group(state);
#endif
                    notify_discard_speculative(state.notify);
                    if (state.script_ticket_live) {

#if TOMO_STRICT_BUILD
                    server.atomic_commit_publish(state.script_ticket);
#else
                    server.atomic_commit_publish();
#endif
                        state.script_ticket_live = false;
                    }
                    if (state.script_certifier) {
                        server.script_finish_certification();
                        state.script_certifier = false;
                    }
                    if (conflict) return script_escalate_handoff(server, self, ring, task, op);
                    script_engine_error_reply(op, state, error);
                    script_snapshot_done(server, state);
                    return ScatterFinish::Final;
                }
                if (!state.script_ticket_live) std::abort();

#if TOMO_STRICT_BUILD
                    server.atomic_commit_publish(state.script_ticket);
#else
                    server.atomic_commit_publish();
#endif
                state.script_ticket_live = false;
                if (!state.script_certifier) std::abort();
                server.script_finish_certification();
                state.script_certifier = false;
                aof_commit_scatter_group(state, self, ring, state.script_ticket);
                server.note_script_activation();
                server.note_script_group_commit();
                if (__builtin_expect(server.blocking_waiters() != 0, false))
                    blocking_atomic_published(server, self, ring, state);
                script_snapshot_done(server, state);
                return ScatterFinish::Final;
            }
            case ScriptPhase::None:
                std::abort();
        }
        std::abort();
    }
}

// S1/H2: SAVE may be draining on this script's IO. Its last owner closes the apply window before
// publishing a Final completion; no owner wave (including an error UNPIN) can remain at Final.
// Out of line and tail-called, so xshard_complete_impl keeps PRE's code for every other kind.
template <bool IofusedPrivateQueue>
[[gnu::noinline]] ScatterFinish xshard_complete_script_final(Server& server, ThreadCtx& self,
                                                             Ring& ring, const Task& task, Op& op,
                                                             ScatterState& state) {
    const auto result =
        xshard_complete_script<IofusedPrivateQueue>(server, self, ring, task, op, state);
    if (result == ScatterFinish::Final) {
        if (state.script_ticket_live || state.script_certifier || state.script_pins_live)
            std::abort();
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
    if (op.spec->wb_class() != wblat::Heavy && server.wb_group_thread(self.id()))
        std::atomic_ref<uint8_t>(group_for(state, task.shard)->wb_done).store(1, std::memory_order_release);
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
    if (state.atomic_write || state.atomic_apply) {
        if (state.group_attempt())
            return txn_group_complete<IofusedPrivateQueue>(server, self, ring, task, op);
        if ((state.atomic_write || state.phase == 2) &&
            !complete_owner_record_wave(state, self.id()))
            return ScatterFinish::Waiting;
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
            multi_enqueue_node(server, state.owner_io, state.strict_lean->node);
            server.thread(state.owner_io).wake_if_parked(ring, self.sig());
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
    if (state.pop_missed && state.phase == 2) {
        aof_abort_scatter_group(state);
        state.aof_group.reset();
        // A lost selected value is not evidence that the other listed keys
        // are empty. Only a complete empty probe may produce a null reply.
        if (publish_pop_retry<IofusedPrivateQueue>(server, self, ring, task, state))
            return ScatterFinish::Waiting;
        return final();
    }
    if (state.kind == Kind::Sort && state.sort_options.deref && state.phase == 1) {
        if (state.sort_deref->wave == SortDerefWave::Source) {
            WorkError source_error;
            if (first_error(state, source_error)) {
                state.final_reply = FinalReply::Work;
                state.final_error = source_error;
                return final();
            }
            const WorkError prepared = prepare_sort_deref(state, op);
            if (prepared != WorkError::None) {
                state.final_reply = FinalReply::Work;
                state.final_error = prepared;
                return final();
            }
            if (sort_deref_gathering(state)) {
                if (publish_sort_deref<IofusedPrivateQueue>(server, self, ring, task, state))
                    return ScatterFinish::Waiting;
                return final();
            }
            const WorkError finished = finish_sort_deref(state);
            if (finished != WorkError::None) {
                state.final_reply = FinalReply::Work;
                state.final_error = finished;
                return final();
            }
            restore_sort_source_groups(state);
        } else if (sort_deref_gathering(state)) {
            const WorkError finished = finish_sort_deref(state);
            if (finished != WorkError::None) {
                state.final_reply = FinalReply::Work;
                state.final_error = finished;
                return final();
            }
            restore_sort_source_groups(state);
        }
    }
    // Once the last owner has materialized its result, this read cut protects no future
    // dereference. Value borrows have their own store lifetime pins. Tell the owning IO to advance
    // its floor even if ordered reply retirement is still behind a deep pipeline.
    if ((!state.two_hop || state.phase == 2) && state.snapshot_registered &&
        !state.snapshot_complete.exchange(true, std::memory_order_acq_rel))
        server.note_atomic_snapshot_complete(state.owner_io);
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
    if (state.phase == 2) {
        const bool commit_ready = finish_phase2(state);
        const bool pop_commit_ready =
            state.aof_group && state.atomic_pop &&
            (state.final_reply == FinalReply::Lmpop || state.final_reply == FinalReply::Zmpop);
        if (commit_ready || pop_commit_ready) return ScatterFinish::CommitQueued;
        if (state.blocking_origin && blocking_scatter_repark(server, self, ring, state))
            return ScatterFinish::Waiting;
        if (state.aof_group) {
            const uint64_t ticket = state.epoch.load(std::memory_order_acquire);
            if (ticket && !state.aborted.load(std::memory_order_acquire))
                aof_commit_scatter_group(state, self, ring, ticket);
            else
                aof_abort_scatter_group(state);
        }
        if (__builtin_expect(server.blocking_waiters() != 0, false))
            blocking_atomic_published(server, self, ring, state);
        return final();
    }
    if (state.kind == Kind::Pfcount) {
        finish_pfcount(state);
        return final();
    }
    if (state.kind == Kind::Lcs) {
        finish_lcs(state);
        return final();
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
// zc_shard: an owner can publish the final reply marker before Done. Non-heavy
// multi-key commands keep groups/routing immutable throughout this one wave.
bool xshard_wb_queued(const Op& op, uint64_t owners_lo, uint64_t owners_hi) {
    const auto* state = reinterpret_cast<const ScatterState*>(op.zc_ptr);
    for (uint32_t i = 0; i < state->nsub; ++i) {
        auto& group = state->groups[i];
        const auto owner = state->server->worker_of_shard(group.shard);
        const auto mask = owner < 64 ? owners_lo : owners_hi;
        if ((mask & (uint64_t{1} << (owner & 63))) &&
            !std::atomic_ref<uint8_t>(group.wb_done).load(std::memory_order_acquire)) return true;
    }
    return false;
}

ScatterFinish xshard_complete(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                              Op& op) {
    return xshard_complete_impl<false>(server, self, ring, task, op);
}

ScatterFinish xshard_complete_iofused(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                                      Op& op) {
    return xshard_complete_impl<true>(server, self, ring, task, op);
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
        for (auto* state=pending.head; state; state=state->commit_next) {
            auto& rob=state->commit_client->rob();
            const auto prev=rob.at(state->commit_op_id).ord_prev;
            if(prev==order::none || rob.flush_id()>prev) continue;
            const auto status=rob.at(prev).state.load(order::sc);
            if((status!=OpState::Done && status!=OpState::AofWait) ||
               server.atomic_snapshot()<rob.at(prev).ord_x.load(order::sc)) return;
        }
#endif
        // Detach before any AOF or completion callback can re-enter the fused executor. A nested
        // completion starts a fresh list, which the outer loop drains under a separate bracket.
        ScatterState* head = pending.head;
        const uint64_t count = pending.count;
        pending = XshardCommitBatch{};

#if TOMO_STRICT_BUILD
        for (auto* state = head; state; state = state->commit_next)
            order::assert_gate(state->commit_client->rob().at(state->commit_op_id), self.id(),
                               "group commit draw");
        // strict13aof: reserve each group's GCMT (its commit-order slot) before the batch's
        // tickets can become visible; an abort below turns it into an abort record.
        bool aof_prepared_abort = false;
        if (server.aof().recording()) {
            AofOwnerContext aof_context{self.id(), &ring, &self.sig()};
            for (auto* state = head; state; state = state->commit_next)
                if (state->aof_group && !state->aborted.load(std::memory_order_acquire))
                    (void)aof_prepare_commit(server.aof(), state->aof_group, aof_context);
        }
#endif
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

        uint64_t completed = 0;
        for (ScatterState* state = head; state;) {
            ScatterState* next = state->commit_next;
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
            if (__builtin_expect(server.blocking_waiters() != 0, false))
                blocking_atomic_published(server, self, ring, *state);
            if (op.spec->flags & CmdFlags::NotifySelected)
                notify_xshard_finished(server.shard(state->commit_shard), op, *state);
            server.atomic_apply_close(self.id(), state->apply_open);

            // Capture `next` above: a fused self-notification may immediately retire the Op and
            // destroy this arena state. The release store remains the one reply-visibility edge.
            if constexpr (Timed) slowlog_complete(op);
#if TOMO_STRICT_BUILD
            const auto completed_id = state->commit_op_id;
            const bool nb_completion = op.ord_flags & order::NB;
            const bool aof_wait = server.aof().configured() &&
                server.aof().defer_completion(self.id(), op, client);
            if (!aof_wait) op.state.store(OpState::Done, std::memory_order_release);
            if (nb_completion) order::wake_successor(server.strict_iop(), *client, completed_id, self.id());
            if (!aof_wait) notify(notify_context, client);
#else
            if (!server.aof().configured() ||
                !server.aof().defer_completion(self.id(), op, client)) {
                op.state.store(OpState::Done, std::memory_order_release);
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

void xshard_multi_child_bind(ScatterState& state, const void* parent) {
    // xshard_prepare does not yet know that this state will be driven by an outer EXEC. Undo its
    // standalone phantom pins before publication; child installs retain lazy first-node accounting.
    clear_unpublished_owner_record_refs(state);
    state.multi_child = true;
    state.multi_parent = parent;
}

void xshard_multi_child_capture_groups(ScatterState& state, std::array<uint64_t, 4>& mask) {
    mask.fill(0);
    for (uint32_t i = 0; i < state.nsub; i++) {
        const int32_t shard = state.groups[i].shard;
        if (shard < 0 || shard >= 256) std::abort();
        const uint32_t sid = static_cast<uint32_t>(shard);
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
    if (state.atomic_pop && state.phase == 2 && state.pop_missed) {
        state.final_reply = FinalReply::NullArray;
        return MultiChildFinish::Final;
    }
    if (state.kind == Kind::Sort && state.sort_options.deref && state.phase == 1) {
        if (state.sort_deref->wave == SortDerefWave::Source) {
            WorkError source_error;
            if (first_error(state, source_error)) {
                state.final_reply = FinalReply::Work;
                state.final_error = source_error;
                return MultiChildFinish::Final;
            }
            const WorkError prepared = prepare_sort_deref(state, op);
            if (prepared != WorkError::None) {
                state.final_reply = FinalReply::Work;
                state.final_error = prepared;
                return MultiChildFinish::Final;
            }
            if (sort_deref_gathering(state)) {
                state.pending.store(state.nsub, std::memory_order_release);
                return MultiChildFinish::PhaseAdvanced;
            }
            const WorkError finished = finish_sort_deref(state);
            if (finished != WorkError::None) {
                state.final_reply = FinalReply::Work;
                state.final_error = finished;
                return MultiChildFinish::Final;
            }
            restore_sort_source_groups(state);
        } else if (sort_deref_gathering(state)) {
            const WorkError finished = finish_sort_deref(state);
            if (finished != WorkError::None) {
                state.final_reply = FinalReply::Work;
                state.final_error = finished;
                return MultiChildFinish::Final;
            }
            restore_sort_source_groups(state);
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
        for (uint32_t i = 0; i < state->key_count; i++) {
            ValueSlot& slot = state->values[i];
            if (slot.kind == ValueKind::Borrow && release_fn) {
                release_fn(release_ctx, slot.shard, slot.ptr);
                slot.kind = ValueKind::Nil;
            }
        }
    }
    if (state->kind == Kind::Script) {
        script_record_hint(server, owner_io, *state);
        const auto epoch = state->epoch.load(std::memory_order_acquire);
        if (state->script_claim_first && epoch && epoch != kAtomicCancelledEpoch &&
            !state->aborted.load(std::memory_order_acquire))
            server.script_claim_first_lane(owner_io).commits.fetch_add(1, std::memory_order_relaxed);
    }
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
    xshard_destroy(state, pool, owner_io);
}

}  // namespace tomo
