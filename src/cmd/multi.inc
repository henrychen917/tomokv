#ifndef TOMO_EXECONEWAVE_TEST
#define TOMO_EXECONEWAVE_TEST(n) false
#endif
#include "txn_retry_queue.h"
#include "multi_args.h"
// multi.inc -- MULTI/EXEC/DISCARD/WATCH/UNWATCH on the epoch-MVCC seam.
//
// This file is textually included by xshard.cc.  It shares the command-image helpers in the same
// anonymous namespace and deliberately creates no extra translation unit.

#include "cmdmeta.h"
#include "client_pause.h"
#include "acl_categories_generated.h"

namespace tomo {

uint64_t TxnKeyName::hash_slice(Slice key) { return FlatStore::hash_key(key); }

void multi_database_stats(Shard&, DatabaseStatsTable&, uint64_t cut, uint64_t origin_conn_id);

enum class MultiVerb : uint8_t {
    Other,
    V_acl,
    V_blmpop,
    V_blpop,
    V_brpop,
    V_bzmpop,
    V_bzpopmax,
    V_bzpopmin,
    V_debug,
    V_del,
    V_discard,
    V_echo,
    V_exec,
    V_exists,
    V_flushall,
    V_flushdb,
    V_mget,
    V_move,
    V_mset,
    V_msetnx,
    V_multi,
    V_ping,
    V_psubscribe,
    V_publish,
    V_punsubscribe,
    V_scan,
    V_select,
    V_sort,
    V_sort_ro,
    V_spublish,
    V_ssubscribe,
    V_subscribe,
    V_sunsubscribe,
    V_swapdb,
    V_touch,
    V_unlink,
    V_unsubscribe,
    V_unwatch,
    V_watch,
    V_xreadgroup,
    V_pfcount,
    V_pfmerge
};
MultiVerb multi_verb(const CommandSpec* spec) {
    static const auto by_id = [] {
        std::array<MultiVerb, kAclCommandCategoryCount> result{};
        if (const auto* row = command_lookup(Slice("acl"))) result[row->id] = MultiVerb::V_acl;
        if (const auto* row = command_lookup(Slice("blmpop")))
            result[row->id] = MultiVerb::V_blmpop;
        if (const auto* row = command_lookup(Slice("blpop"))) result[row->id] = MultiVerb::V_blpop;
        if (const auto* row = command_lookup(Slice("brpop"))) result[row->id] = MultiVerb::V_brpop;
        if (const auto* row = command_lookup(Slice("bzmpop")))
            result[row->id] = MultiVerb::V_bzmpop;
        if (const auto* row = command_lookup(Slice("bzpopmax")))
            result[row->id] = MultiVerb::V_bzpopmax;
        if (const auto* row = command_lookup(Slice("bzpopmin")))
            result[row->id] = MultiVerb::V_bzpopmin;
        if (const auto* row = command_lookup(Slice("debug"))) result[row->id] = MultiVerb::V_debug;
        if (const auto* row = command_lookup(Slice("del"))) result[row->id] = MultiVerb::V_del;
        if (const auto* row = command_lookup(Slice("discard")))
            result[row->id] = MultiVerb::V_discard;
        if (const auto* row = command_lookup(Slice("echo"))) result[row->id] = MultiVerb::V_echo;
        if (const auto* row = command_lookup(Slice("exec"))) result[row->id] = MultiVerb::V_exec;
        if (const auto* row = command_lookup(Slice("exists")))
            result[row->id] = MultiVerb::V_exists;
        if (const auto* row = command_lookup(Slice("flushall")))
            result[row->id] = MultiVerb::V_flushall;
        if (const auto* row = command_lookup(Slice("flushdb")))
            result[row->id] = MultiVerb::V_flushdb;
        if (const auto* row = command_lookup(Slice("mget"))) result[row->id] = MultiVerb::V_mget;
        if (const auto* row = command_lookup(Slice("move"))) result[row->id] = MultiVerb::V_move;
        if (const auto* row = command_lookup(Slice("mset"))) result[row->id] = MultiVerb::V_mset;
        if (const auto* row = command_lookup(Slice("msetnx")))
            result[row->id] = MultiVerb::V_msetnx;
        if (const auto* row = command_lookup(Slice("multi"))) result[row->id] = MultiVerb::V_multi;
        if (const auto* row = command_lookup(Slice("ping"))) result[row->id] = MultiVerb::V_ping;
        if (const auto* row = command_lookup(Slice("psubscribe")))
            result[row->id] = MultiVerb::V_psubscribe;
        if (const auto* row = command_lookup(Slice("publish")))
            result[row->id] = MultiVerb::V_publish;
        if (const auto* row = command_lookup(Slice("punsubscribe")))
            result[row->id] = MultiVerb::V_punsubscribe;
        if (const auto* row = command_lookup(Slice("scan"))) result[row->id] = MultiVerb::V_scan;
        if (const auto* row = command_lookup(Slice("select")))
            result[row->id] = MultiVerb::V_select;
        if (const auto* row = command_lookup(Slice("sort"))) result[row->id] = MultiVerb::V_sort;
        if (const auto* row = command_lookup(Slice("sort_ro")))
            result[row->id] = MultiVerb::V_sort_ro;
        if (const auto* row = command_lookup(Slice("spublish")))
            result[row->id] = MultiVerb::V_spublish;
        if (const auto* row = command_lookup(Slice("ssubscribe")))
            result[row->id] = MultiVerb::V_ssubscribe;
        if (const auto* row = command_lookup(Slice("subscribe")))
            result[row->id] = MultiVerb::V_subscribe;
        if (const auto* row = command_lookup(Slice("sunsubscribe")))
            result[row->id] = MultiVerb::V_sunsubscribe;
        if (const auto* row = command_lookup(Slice("swapdb")))
            result[row->id] = MultiVerb::V_swapdb;
        if (const auto* row = command_lookup(Slice("touch"))) result[row->id] = MultiVerb::V_touch;
        if (const auto* row = command_lookup(Slice("unlink")))
            result[row->id] = MultiVerb::V_unlink;
        if (const auto* row = command_lookup(Slice("unsubscribe")))
            result[row->id] = MultiVerb::V_unsubscribe;
        if (const auto* row = command_lookup(Slice("unwatch")))
            result[row->id] = MultiVerb::V_unwatch;
        if (const auto* row = command_lookup(Slice("watch"))) result[row->id] = MultiVerb::V_watch;
        if (const auto* row = command_lookup(Slice("xreadgroup")))
            result[row->id] = MultiVerb::V_xreadgroup;
        if (const auto* row = command_lookup(Slice("pfcount")))
            result[row->id] = MultiVerb::V_pfcount;
        if (const auto* row = command_lookup(Slice("pfmerge")))
            result[row->id] = MultiVerb::V_pfmerge;
        return result;
    }();
    return spec && spec->id < by_id.size() ? by_id[spec->id] : MultiVerb::Other;
}

struct MultiQueuedCommand {
    const CommandSpec* spec = nullptr;
    MultiVerb verb = MultiVerb::Other;
    MultiArgs argv;
};

struct MultiWatchedKey {
    std::string key;
    uint64_t hash = 0;
    int32_t shard = -1;
    uint8_t ns = 0;
    uint8_t db = 0;
    bool claim_finalizes = false;
};

enum class MultiCommandKind : uint8_t {
    Local,
    Mget,
    Mset,
    Msetnx,
    Del,
    Exists,
    Ping,
    Echo,
    UnwatchReply,
    IoLocal,
    Scan,
    Xshard,
    Swapdb,
    Prebuilt,
    Unsupported,
    Admin,
    DebugSleep,
};

enum class MultiBlockingPop : uint8_t { None, Blpop, Brpop, Blmpop, Bzpopmin, Bzpopmax, Bzmpop };

struct MultiValue {
    bool present = false;
    std::string value;
};

struct MultiCommand {
    static constexpr uint32_t kXshardStages = 4;
    static constexpr uint32_t kShardMaskWords = 4;

    MultiQueuedCommand queued;
    std::unique_ptr<Op> op;
    MultiCommandKind kind = MultiCommandKind::Unsupported;
    std::vector<uint32_t> key_args;
    std::vector<int32_t> key_shards;
    std::vector<int32_t> participants;
    std::vector<uint8_t> shard_done;
    std::vector<MultiValue> values;
    // Blocking collection commands are executed inside EXEC through a nonblocking LMPOP/ZMPOP
    // child. The normalized argv owns the slices installed in `op`; it allocates only for these
    // transaction-only slow-path commands.
    std::vector<std::string> exec_argv;
    MultiBlockingPop blocking_pop = MultiBlockingPop::None;
    uint8_t pop_reply_shape = static_cast<uint8_t>(PopReplyShape::Mpop);
    std::atomic<uint32_t> pending{0};
    std::atomic<uint32_t> stage{0};
    std::atomic<long long> integer{0};
    std::atomic<bool> condition_failed{false};
    std::atomic<bool> finished{false};
    std::atomic<uint64_t> slow_ns{0};
    std::atomic<uint64_t> slow_sleep_started{0};
    int64_t slow_threshold = -1;  // published by command/attempt completion
    bool io_effect_done = false;  // pause effects publish inside the commit bracket
    ScatterState* scatter = nullptr;
    // ScatterState::groups is rebuilt between an xshard child's waves.  A barrier-only shard must
    // decide whether it belongs to the PUBLISHED wave without consulting that mutable table: the
    // last task from the prior wave is allowed to rewrite it before publishing command.stage.
    // Four 64-bit words cover the server's 256-shard maximum.  Four stages cover the longest child
    // today (SORT source -> dynamic gather -> STORE apply) with one spare stage for a future retry.
    using StageGroups = std::array<std::array<uint64_t, kShardMaskWords>, kXshardStages>;
    std::unique_ptr<StageGroups> xshard_stage_groups;
    uint32_t notify_order_base = 0;
    std::array<uint8_t, 2> swap_physical{};
    std::unique_ptr<DatabaseMap::Map> watch_map;
};

enum class MultiStateKind : uint8_t { Execute, WatchAdd, Unwatch, Close };
enum class MultiFinalReply : uint8_t { Exec, Ok, ExecAbort, ExecDiskError, ExecOom };

// Redis shared.oomerr, and execCommandAbort's text when EXEC itself is refused for it.
constexpr const char* kMultiOomError = "OOM command not allowed when used memory > 'maxmemory'.";
constexpr const char* kMultiExecAbortOom =
    "EXECABORT Transaction discarded because of: OOM command not allowed when used memory > "
    "'maxmemory'.";

struct MultiWriteKey {
    std::string_view key;
    uint64_t hash = 0;
    int32_t shard = -1;
    uint8_t ns = 0;
    mutable bool signals_watch = true;  // Not part of the hash/equality identity.
    bool claim_finalizes = false;
};

struct MultiWriteKeyHash {
    size_t operator()(const MultiWriteKey& key) const {
        return static_cast<size_t>(
            key.hash ^
            (static_cast<uint64_t>(static_cast<uint32_t>(key.shard)) * 0x9e3779b97f4a7c15ULL));
    }
};

struct MultiWriteKeyEqual {
    bool operator()(const MultiWriteKey& left, const MultiWriteKey& right) const {
        return left.shard == right.shard && left.ns == right.ns && left.key == right.key;
    }
};

struct MultiStatePool {
    MultiExecState* idle = nullptr;
    uint64_t reuses = 0;
    ~MultiStatePool();
};

inline constexpr size_t kExecArenaRetain = 128 * 1024;

#if TOMO_STRICT_BUILD
// The keys a frame (older or younger, same connection) may touch, classified and hashed once for
// every lean reader it is compared with: Opaque (may touch any key), None (touches no key: a keyless
// command that writes nothing), Exact (the hashed keys below), Wide (exact, more than kFrameKeys
// keys: hashed per comparison). (Defined here for MultiSession::StrictLeanFrameMemo.)
struct StrictLeanFrameKeys {
    // MKOPT3 item 3: frames of up to 64 keys are hashed once (prototype A: 16).
    static constexpr uint32_t kFrameKeys = 64;
    enum Kind : uint8_t { Opaque, None, Exact, Wide } kind = Opaque;
    uint32_t count = 0;
    uint64_t hashes[kFrameKeys];
};
#endif

struct MultiSession {
    bool active = false;
    bool queue_error = false;
    uint64_t next_queue_op_id = 0;
#ifdef TOMO_EXEC1S_WB
    uint64_t wb_block_start = 0, wb_exec_id = UINT64_MAX;
#endif
    uint32_t last_attempts = 0;
    std::vector<MultiQueuedCommand> queue;
    std::shared_ptr<MultiArgArena> arena;
    std::shared_ptr<MultiStatePool> pool;
    uint64_t arena_reuses = 0;  // IO-private debug witness
    uint64_t query_bytes = 0;  // Redis query accounting: argv payload plus one pointer per arg
    // Logical database of the next queued command for the maxmemory admission: -1 = the
    // connection's own, >= 0 = selected by a queued SELECT, -2 = unknown (a queued SWAPDB).
    int16_t queued_db = -1;
    void clear_queue() {
        queue.clear();
#ifndef TOMO_EXECRETAIN_REMOVED
        // Published commands keep their own shared generation until owner cleanup.
        if (arena && (arena->bytes.capacity() > kExecArenaRetain ||
                      arena->ranges.capacity() * sizeof(MultiArgArena::Range) > kExecArenaRetain)) {
            arena.reset();
            ++exec_retention_releases;
        }
        if (queue.capacity() > 64) decltype(queue){}.swap(queue);
#endif
        query_bytes = 0;
    }
    std::vector<MultiWatchedKey> watched;
    MultiExecState* pending = nullptr;  // prepared, but not yet published to owner queues
#if TOMO_STRICT_BUILD
    // Item 4: op id of the keyed multi-key reader whose keys hold younger frames
    // (UINT64_MAX: none). Cleared once that op has retired. IO-private.
    uint64_t strict_hold_op = UINT64_MAX;
    // MKOPT item 1: every unfinished lean reader (MGET, EXISTS, TOUCH) of this connection holds
    // the younger frames that may touch one of its keys, until it is Done. Several may be in
    // flight at once (disjoint lean readers pass each other). IO-private; up to kInlineKeys key
    // hashes are kept, a wider reader is compared by hashing its own arguments.
    struct StrictLeanHold {
        static constexpr uint32_t kInlineKeys = 16;
        // STRICT10EFF item 2: a 1024-bit key filter (was 64 bits): one bit per key hash, indexed
        // by its top 10 bits (the former 64-bit filter's 6 bits refined). A clear bit proves the
        // key is not named; with 32 keys about 3% of other hashes pass (64 bits: about 39%).
        static constexpr uint32_t kFilterWords = 16;
        uint64_t op = 0;
        uint64_t filter[kFilterWords] = {};
        uint32_t count = 0;
        bool wide = false;
        uint64_t hashes[kInlineKeys];
        // MKOPT3 item 3: a wide reader's key hashes, hashed once and sorted (binary search).
        // Empty for a narrow reader, or when the allocation failed (the reader's arguments are
        // then hashed per comparison, as before).
        std::vector<uint64_t> sorted;
    };
    std::vector<StrictLeanHold> strict_lean_holds;
    // STRICT10EFF item 1: the classified key hashes of this connection's recent DISPATCHED ops,
    // by op id (slot = id % kLeanMemo; an op id names one dispatched frame forever, so a slot
    // whose id matches holds that frame's keys). Filled by the older-op check of a lean reader
    // and by the reader's own dispatch; a miss just classifies the frame again. IO-private,
    // allocated on first use (no memory: every check classifies, as before).
    static constexpr uint32_t kLeanMemo = 16;
    struct StrictLeanFrameMemo {
        uint64_t op = UINT64_MAX;
        StrictLeanFrameKeys keys;
    };
    std::unique_ptr<StrictLeanFrameMemo[]> strict_lean_memo;
    // The op a lean decision (hold or precondition) parked the current frame behind; the frame
    // is re-parsed once that op is Done (strict_order_still_held). UINT64_MAX: no lean park.
    uint64_t strict_lean_park_op = UINT64_MAX;
#endif
};

#include "flip_session.inc"
#if TOMO_SPLIT_BUILD  // FLIP connection liveness and output holds (tomokv-split)
#include "flip_liveness.inc"
#endif

// One participant's owner-private progress and retry links never share a line
// with another participant or the IO-prepared command/claim vectors.
#ifdef TOMO_EXECWAVE_UNPADDED
struct alignas(8) MultiParticipantSlot {
#else
struct alignas(64) MultiParticipantSlot {
#endif
    uint32_t cursor = 0;
    uint8_t watch_done = 0, joined = 0, final_done = 0, aof_done = 0, noted = 0;
    uint16_t intents = 0;
    std::atomic<bool> aborted{false};
    TxnPlaceBlocker blocker;
    MultiOwnerRetryNode retry;
};
#ifndef TOMO_EXECWAVE_UNPADDED
static_assert(alignof(MultiParticipantSlot) == 64);
static_assert(sizeof(MultiParticipantSlot) % 64 == 0);
#endif
// Non-owning member projections retain the existing indexing vocabulary. Only
// IO binds them, before task publication; all storage belongs to participants.
template <auto Member> struct MultiParticipantView {
    MultiParticipantSlot* data = nullptr;
    decltype(auto) operator[](size_t i) const { return data[i].*Member; }
    explicit operator bool() const { return data != nullptr; }
    template <class T> void assign(size_t n, T value) {
        for (size_t i = 0; i < n; ++i) (*this)[i] = value;
    }
};

struct alignas(64) MultiOwnerRecordRefs {
    // `nodes` is also the pointer retained by every AtomicEntry installed on this executor. Writer
    // owners begin at one so cleanup cannot release the state's pre-count before the owner has run
    // all of its outer shard tasks through the transaction's final decision.
    uint32_t nodes = 0;
    uint32_t remaining = 0;
    bool completion_sentinel = false;
};

// EXEC MUST NEVER BE WEAKER THAN THE SAME COMMANDS RUN BARE.  A bare cross-shard read pins a read
// cut, so a transaction that carries one has to pin a cut too; SnapshotCut is the shared header
// that lets it do so through the connection-owning IO thread's ScatterArenaPool, which is the one
// object allowed to write that thread's published cleanup floor (see xshard.h).
struct alignas(64) MultiExecState : SnapshotCut {
    std::shared_ptr<MultiStatePool> recycling;
    std::vector<std::unique_ptr<MultiCommand>> spare_commands;
    std::vector<std::vector<TxnClaim>> spare_claims;
    std::vector<std::vector<uint32_t>> spare_shard_commands;
    ~MultiExecState() {
        notify_discard_batch(notify.exchange(nullptr));
        for (auto& targets : database_watch)
            for (auto [client, generation] : targets) client->watch_unref();
    }
    MultiStateKind kind = MultiStateKind::Execute;
    MultiFinalReply final_reply = MultiFinalReply::Exec;
    Server* server = nullptr;
    Client* client = nullptr;
    uint32_t owner_io = 0;
    uint64_t origin_conn_id = 0;
    uint64_t watch_generation = 0;
    uint64_t admission_generation = 0;
    bool admitted = false;
    bool reset_watch = false;
    bool published = false;
    bool retired = false;
    // Set at prepare time when the transaction carries at least one READ whose fragments land on
    // more than one owner -- the only shape that can straddle a foreign ticket, and therefore the
    // only shape that pays for a cut.  A write-only or single-owner transaction registers nothing.
    bool exec_read_fanout = false;
    bool read_only = true;
#if TOMO_STRICT_BUILD
    bool strict_single_reply = false;
    BlockingState* strict_blocking_origin = nullptr;
    bool strict_blocking_repark = false;
    uint64_t strict_claim_cut = 0; // snapshot remains the immutable registered GC floor
    std::unique_ptr<order::ReadCollect[]> strict_reads;
    std::atomic<uint32_t> strict_collect_pending{0}, strict_validate_pending{0};
    std::atomic<bool> strict_collect_failed{false};
    // STRICT4MK: whole-owner readers validate membership; certificate arrays
    // (and their per-key vectors' capacity) survive recycling and retries.
    bool strict_broad = false;
    // STRICT11INFO: this claimed whole-scope reader holds one count of the census barrier
    // (Server::census_barrier_raise) until its last claim is placed or it is destroyed.
    std::atomic<bool> census_barrier{false};
    uint32_t strict_reads_capacity = 0;
    std::unique_ptr<order::ReadCollect[]> strict_reads_spare;
    uint32_t strict_reads_spare_capacity = 0;
    // F6: an unpublished synthetic state belongs to exactly one frame.
    uint8_t strict_pending_kind = 0;  // 1 = parsed reader, 2 = blocking XREAD wake
    uint64_t strict_pending_op = UINT64_MAX;
    // SWAPDB: epoch of the database map the unit was routed with.
    uint32_t strict_map_epoch = 0;
    // MKOPTFIX: a lean reader's claim fallback (multi_task_strict_lean_fallback, multi.h). Set by
    // strict_lean_fallback, kept by multi_rebuild_attempt; recycling constructs it false.
    bool strict_lean_fallback = false;
    // STRICT14 LEANWIN: this claim fallback inherited its reader's window slot: its read cut is
    // registered without the window test (the slot it holds becomes the cut). Set by
    // strict_lean_fallback, kept by multi_rebuild_attempt (every attempt of the fallback).
    bool strict14_window_inherited = false;
#endif
    // Empty map retains the cold WATCH/cleanup fixture identity indexing.
    // Execute states discover slots before publication; owners only read it.
    std::vector<uint8_t> shard_slots;
    uint32_t slot(uint32_t sid) const { return shard_slots.empty() ? sid : shard_slots[sid]; }
    std::vector<std::vector<TxnClaim>> claims;
    // THE TRANSACTION'S EXPIRY CUT, the time-axis twin of the read cut above.  Absolute
    // CLOCK_REALTIME milliseconds, stamped once before any fragment is posted and installed on
    // every owner that runs part of this transaction.  Redis reaches the same place from the other
    // direction: EXEC is the top-level call, the queued commands run nested inside it, and
    // server.mstime is only refreshed at nesting depth zero -- so a key cannot expire part-way
    // through a transaction.  Unconditional: a single-owner transaction spans several tasks too,
    // and its clock moved between them just as readily.
    int64_t now_cut_ms = 0;
    uint64_t now_cut_mono_ms = 0;
    // TEST HOOK (DEBUG ATOMIC-FANOUT-DEFER), the MULTI half.  Deadline and lead shard are written
    // once on the owning IO thread before the tasks are posted and read by the owners through the
    // task handoff's release/acquire pair.  Zero in production.
    uint64_t debug_fanout_deadline = 0;
    uint64_t debug_place_deadline = 0;
    int32_t debug_fanout_lead = -1;
    std::vector<std::unique_ptr<MultiCommand>> commands;
    std::vector<MultiWatchedKey> watched;
    std::vector<MultiWriteKey> write_keys;
    std::unique_ptr<DatabaseMap::Map> database_map;
    std::unique_ptr<DatabaseMap::Map> database_publish;
    struct Swap {
        uint8_t first, second, physical_first, physical_second;
    };
    std::vector<Swap> database_swaps;
    std::vector<std::vector<std::pair<Client*, uint64_t>>> database_watch;
    std::unordered_set<MultiWriteKey, MultiWriteKeyHash, MultiWriteKeyEqual> write_key_set;
    std::vector<int32_t> shards;
    // IO builds these in transaction order. Each cursor has exactly one shard-owner writer.
    std::vector<std::vector<uint32_t>> shard_commands;
    MultiParticipantView<&MultiParticipantSlot::cursor> shard_cursors;
    MultiParticipantView<&MultiParticipantSlot::watch_done> watch_shard_done;
    MultiParticipantView<&MultiParticipantSlot::joined> execution_joined;
    MultiParticipantView<&MultiParticipantSlot::final_done> final_shard_done;
    MultiParticipantView<&MultiParticipantSlot::aof_done> aof_shard_done;
    MultiParticipantView<&MultiParticipantSlot::noted> execution_noted;
    MultiParticipantView<&MultiParticipantSlot::intents> per_shard_intents;
    // A remote cancellation must not change a running collection handler's
    // selected object from its private clone to a mutable predecessor. The
    // parent word decides visibility immediately (cancelled remains epoch 0);
    // only this shard's owner releases its private overlay at finalization.
    MultiParticipantView<&MultiParticipantSlot::aborted> shard_aborted;
    std::vector<MultiOwnerRecordRefs> owner_record_refs;
    // Local-only EXECs never prepare a scatter child. Its 64 cached pointers
    // belong to the lowered-child path, not every two-INCR transaction.
    std::unique_ptr<ScatterArenaPool> scatter_pool;
    alignas(64) MultiDecision decision;
    alignas(64) MultiRetryNode retry;
    uint64_t exec_op_id = UINT64_MAX;
    uint32_t attempt = 0;
    bool has_publication = false;
    bool publication_started = false;  // IO-owned after all participant tasks finish
    bool has_subscription = false;
    size_t io_cursor = 0;
    alignas(64) std::atomic<bool> backoff{false};
    bool doomed = false;  // published by finalized
    bool read_cut_sampled = false;
    uint64_t retry_after_ns = 0;
    std::atomic<uint32_t> record_refs{0};
    bool record_refs_precounted = false;
    std::atomic<uint32_t> watch_refs{0};
    std::atomic<bool> watch_failed{false};
    std::atomic<bool> watch_phase_done{false};
    std::atomic<uint32_t> watch_pending{0};
    std::atomic<uint32_t> watch_arrived{0};
    std::atomic<uint32_t> lists_pending{0};
    std::atomic<bool> finalizer_claimed{false};
    std::atomic<bool> finalized{false};
    // Open between admission and the finalizer that decides this transaction on every owner. EXEC
    // force-admits a group at BOTH atomic settings, so this is the arm that keeps a plain-default
    // server's transactions out of a half-applied snapshot.
    std::atomic<bool> apply_open{false};
    std::atomic<uint32_t> tasks_pending{0};
    alignas(64) std::atomic<NotifyBatch*> notify{nullptr};
    alignas(64) std::shared_ptr<AofGroupDecision> aof_group;
    MultiParticipantView<&MultiParticipantSlot::blocker> place_blockers;
    MultiParticipantView<&MultiParticipantSlot::retry> owner_retries;
    std::unique_ptr<MultiParticipantSlot[]> participants;
    uint32_t participant_capacity = 0;
    void bind_participants() {
        shard_cursors.data = participants.get();
        watch_shard_done.data = participants.get();
        execution_joined.data = participants.get();
        final_shard_done.data = participants.get();
        aof_shard_done.data = participants.get();
        execution_noted.data = participants.get();
        per_shard_intents.data = participants.get();
        shard_aborted.data = participants.get();
        place_blockers.data = participants.get();
        owner_retries.data = participants.get();
    }

};

MultiStatePool::~MultiStatePool() { delete idle; }
// Cold owner-only sample of requested heap capacities, excluding allocator overhead.
static size_t multi_recycled_state_bytes(const MultiExecState& state) {
    auto bytes = [](const auto& v) {
        return v.capacity() * sizeof(typename std::decay_t<decltype(v)>::value_type);
    };
    size_t total = sizeof(state) + state.participant_capacity * sizeof(MultiParticipantSlot) +
        bytes(state.commands) + bytes(state.spare_commands) + bytes(state.claims) +
        bytes(state.spare_claims) + bytes(state.shard_commands) + bytes(state.spare_shard_commands) +
        bytes(state.shard_slots) + bytes(state.watched) + bytes(state.write_keys) +
        bytes(state.database_swaps) + bytes(state.shards) + bytes(state.owner_record_refs) +
        state.write_key_set.bucket_count() * sizeof(void*);
    for (const auto& v : state.spare_claims) total += bytes(v);
    for (const auto& v : state.spare_shard_commands) total += bytes(v);
    for (const auto& c : state.spare_commands) {
        total += sizeof(*c) + bytes(c->key_args) + bytes(c->key_shards) +
            bytes(c->participants) + bytes(c->shard_done) + bytes(c->values) + bytes(c->exec_argv);
        if (c->op) total += sizeof(Op) + c->op->retained_heap_bytes();
    }
    return total;
}
size_t multi_recycled_bytes(const MultiSession* session) {
    return session && session->pool && session->pool->idle
        ? multi_recycled_state_bytes(*session->pool->idle) : 0;
}

namespace {
void recycle_multi_command(MultiCommand& command) {
    auto keep_key_args = std::move(command.key_args);
    keep_key_args.clear();
    auto keep_key_shards = std::move(command.key_shards);
    keep_key_shards.clear();
    auto keep_participants = std::move(command.participants);
    keep_participants.clear();
    auto keep_shard_done = std::move(command.shard_done);
    keep_shard_done.clear();
    auto keep_values = std::move(command.values);
    keep_values.clear();
    auto keep_exec_argv = std::move(command.exec_argv);
    keep_exec_argv.clear();
    auto keep_op = std::move(command.op);
    if (keep_op) {
        keep_op->reset();
#ifndef TOMO_EXECRETAIN_REMOVED
        if (keep_op->release_recycled_burst()) ++exec_retention_releases;
#endif
    }
    command.~MultiCommand();
    new (&command) MultiCommand;
    command.op = std::move(keep_op);
    command.key_args = std::move(keep_key_args);
    command.key_shards = std::move(keep_key_shards);
    command.participants = std::move(keep_participants);
    command.shard_done = std::move(keep_shard_done);
    command.values = std::move(keep_values);
    command.exec_argv = std::move(keep_exec_argv);
}
void recycle_multi_state(MultiExecState* state) {
    auto pool = std::move(state->recycling);
    if (!pool || pool->idle) { delete state; return; }
#ifndef TOMO_EXECRETAIN_REMOVED
    if (state->commands.size() > 64 || state->participant_capacity > 64) {
        ++exec_retention_releases;
        delete state;
        return;
    }
#endif
    for (auto& command : state->commands) recycle_multi_command(*command);
    state->spare_commands.swap(state->commands);
    for (auto& claims : state->claims) claims.clear();
    for (auto& commands : state->shard_commands) commands.clear();
    state->spare_claims.swap(state->claims);
    state->spare_shard_commands.swap(state->shard_commands);
    // The old destructor released foreign blockers and checked retry unlinking.
    // Do the same before retaining these arrays, with no outstanding owner task.
    for (uint32_t i = 0; i < state->participant_capacity; ++i) {
        state->owner_retries[i].~MultiOwnerRetryNode();
        new (&state->owner_retries[i]) MultiOwnerRetryNode;
        if (state->place_blockers) state->place_blockers[i].clear();
        state->shard_aborted[i].store(false, std::memory_order_relaxed);
    }
    auto keep_participants = std::move(state->participants);
    const auto keep_participant_capacity = state->participant_capacity;
    auto keep_write_key_set = std::move(state->write_key_set);
    keep_write_key_set.clear();
    auto keep_commands = std::move(state->commands);
    keep_commands.clear();
    auto keep_claims = std::move(state->claims);
    keep_claims.clear();
    auto keep_shard_commands = std::move(state->shard_commands);
    keep_shard_commands.clear();
    auto keep_shard_slots = std::move(state->shard_slots);
    keep_shard_slots.clear();
    auto keep_watched = std::move(state->watched);
    keep_watched.clear();
    auto keep_write_keys = std::move(state->write_keys);
    keep_write_keys.clear();
    auto keep_database_swaps = std::move(state->database_swaps);
    keep_database_swaps.clear();
    auto keep_shards = std::move(state->shards);
    keep_shards.clear();
    auto keep_owner_record_refs = std::move(state->owner_record_refs);
    keep_owner_record_refs.clear();
    auto keep_spare_commands = std::move(state->spare_commands);
    auto keep_spare_claims = std::move(state->spare_claims);
    auto keep_spare_shard_commands = std::move(state->spare_shard_commands);
#if TOMO_STRICT_BUILD
    const bool keep_active = state->strict_reads != nullptr;
    const uint32_t keep_strict_capacity =
        keep_active ? state->strict_reads_capacity : state->strict_reads_spare_capacity;
    auto keep_strict_reads = keep_active ? std::move(state->strict_reads)
                                         : std::move(state->strict_reads_spare);
#endif
    state->~MultiExecState();
    new (state) MultiExecState;
#if TOMO_STRICT_BUILD
    state->strict_reads_spare = std::move(keep_strict_reads);
    state->strict_reads_spare_capacity = keep_strict_capacity;
#endif
    state->participants = std::move(keep_participants);
    state->bind_participants();
    state->participant_capacity = keep_participant_capacity;
    state->write_key_set = std::move(keep_write_key_set);
    state->commands = std::move(keep_commands);
    state->claims = std::move(keep_claims);
    state->shard_commands = std::move(keep_shard_commands);
    state->shard_slots = std::move(keep_shard_slots);
    state->watched = std::move(keep_watched);
    state->write_keys = std::move(keep_write_keys);
    state->database_swaps = std::move(keep_database_swaps);
    state->shards = std::move(keep_shards);
    state->owner_record_refs = std::move(keep_owner_record_refs);
    state->spare_commands = std::move(keep_spare_commands);
    state->spare_claims = std::move(keep_spare_claims);
    state->spare_shard_commands = std::move(keep_spare_shard_commands);
#ifndef TOMO_EXECRETAIN_REMOVED
    // Bound the whole retained state rather than individual claim vectors: 32
    // small commands targeting one owner must retain their warmed claim storage.
    if (multi_recycled_state_bytes(*state) > 2 * 1024 * 1024) {
        ++exec_retention_releases;
        delete state;
        return;
    }
#endif
    pool->idle = state;
}
}

namespace {

void multi_notify_source(Shard& shard, Op& source, uint32_t order) {
    tracking_observe_read(shard, source);
    notify_execute_source(shard, source, order);
}

enum class MultiWaveBell { General, Placement };
void multi_ring_participants(MultiExecState& state, uint32_t caller, bool changed = true,
                             [[maybe_unused]] MultiWaveBell event = MultiWaveBell::General,
                             const std::vector<int32_t>* recipients = nullptr) {
    if (state.server->thread_mode() != ThreadMode::Fused) return;
#ifdef TOMO_EXECWAVE_DROP_BARRIER
    // Negative-control build only: lose the placement release notification.
    if (event == MultiWaveBell::Placement) return;
#endif
    bool seen[kMaxThreads] = {};
    for (int32_t sid : recipients ? *recipients : state.shards) {
        const auto owner = state.server->worker_of_shard(sid);
        if (!changed || owner == caller || seen[owner] ||
            fused_owner_bells[owner].runnable.load(std::memory_order_acquire)) {
            state.server->note_txn(caller, TxnCounter::ExecWaveBellSkips);
            continue;
        }
        seen[owner] = true;
        fused_owner_bells[owner].runnable.store(true, std::memory_order_release);
        state.server->note_txn(caller, TxnCounter::ExecWaveBells);
    }
}

#if TOMO_STRICT_BUILD
#include "strict_reads.inc"
#if TOMO_STRICT_BUILD
// F4: the claims list is immutable after publication, so pin and unpin walk
// the same entries. A store without marks falls back to a whole-shard pin.
void strict_expiry_pin_claims(MultiExecState& state, Shard& shard, bool pin) {
    auto& store = shard.store();
    const auto& claims = state.claims[state.slot(shard.id())];
    bool whole = !store.strict_marks_usable();
    for (const auto& claim : claims) whole |= claim.key.empty();
    if (whole) {
        if (pin) store.strict_expiry_pin(); else store.strict_expiry_unpin();
        return;
    }
    for (const auto& claim : claims) {
        if (pin) (void)store.strict_expiry_pin_key(claim.hash);
        else store.strict_expiry_unpin_key(claim.hash);
    }
}
#endif
#endif

void multi_enqueue_node(Server& server, uint32_t io, MultiRetryNode& node) {
    auto& lane = server.multi_retry_lane(io);
    auto* prior = lane.head.load(std::memory_order_relaxed);
    do {
        node.next = prior;
    } while (!lane.head.compare_exchange_weak(prior, &node, std::memory_order_seq_cst,
                                              std::memory_order_relaxed));
    // Pair with the one-time binder's SC store/load. If a startup fence reaches
    // a worker before it binds, the binder observes the queued head instead.
    if (auto* signal = lane.signal.load(std::memory_order_seq_cst))
        signal->store(true, std::memory_order_release);
}
void multi_enqueue_retry(MultiExecState& state) {
    state.retry.unit = &state;
    multi_enqueue_node(*state.server, state.owner_io, state.retry);
}

MultiDecision* multi_record_decision(const AtomicEntry& entry) {
    if (entry.plain())
        return entry.group_epoch ? reinterpret_cast<MultiDecision*>(entry.group_epoch) : nullptr;
    if (!entry.group->multi_child || !entry.group->multi_parent) return nullptr;
    return &const_cast<MultiExecState*>(
                static_cast<const MultiExecState*>(entry.group->multi_parent))
                ->decision;
}

// An owner that sees the parent's won CAS may run before the finalizer reaches
// this child's epoch store. Help before find() can skip that committed image.
void multi_help_child(AtomicEntry& entry, uint64_t ticket) {
    if (!entry.group || !entry.group->multi_child || !ticket || ticket == kAtomicCancelledEpoch)
        return;
    uint64_t zero = 0;
    entry.group->epoch.compare_exchange_strong(zero, ticket, std::memory_order_acq_rel);
}

uint64_t /* TOMO_TOOL_BIND multi_cancel_decision */ multi_cancel_decision(
    MultiDecision& decision, uint32_t shard, TxnCounter cause = TxnCounter::Dooms) {
    uint64_t epoch = decision.epoch.load(std::memory_order_acquire);
    if (decision.phase.load(std::memory_order_acquire) == TxnPhase::Executing) {
        if (!epoch)
            decision.owner->server->note_txn(decision.owner->server->worker_of_shard(shard),
                                             TxnCounter::OrderViolations);
        return epoch;
    }
    if (!epoch)
        decision.epoch.compare_exchange_strong(epoch, kAtomicCancelledEpoch,
                                               std::memory_order_acq_rel);
    if (!epoch || epoch == kAtomicCancelledEpoch) {
        // The caller owns the successful blind-restart phase CAS. Count it
        // even when the last placer completed cancellation in the phase gap.
        auto& state = *decision.owner;
        state.server->note_txn(state.server->worker_of_shard(shard), cause);
        decision.aborted.store(true, std::memory_order_release);
        return kAtomicCancelledEpoch;
    }
    return epoch;
}
}

namespace {
void flush_cancel_group_record(AtomicEntry& entry);
}

void multi_cancel_record(AtomicEntry& entry, const ScatterState* self) {
    if (MultiDecision* decision = multi_record_decision(entry)) {
        if (self && self->multi_parent == decision->owner) return;
        const uint32_t shard = entry.plain()
                                   ? decision->owner->server->router().shard_of(entry.plain_hash)
                                   : entry.group->keys[entry.group->key_order[entry.begin]].shard;
        const auto epoch = decision->epoch.load(std::memory_order_acquire);
        multi_help_child(entry, epoch);
        // Scatter's visitor precedes its claim gate. Merely inspecting a
        // blocked candidate there is expected; a plain install reaching one is not.
        if (!self && !epoch && !decision->aborted.load(std::memory_order_acquire))
            decision->owner->server->note_txn(decision->owner->server->worker_of_shard(shard),
                                              TxnCounter::OrderViolations);
        return;
    }
    if (!entry.group || entry.group == self) return;
    ScatterState& script = *entry.group;
    if (script.group_attempt()) {
        if (!self) flush_cancel_group_record(entry);
        return;
    }
    if (script.kind != Kind::Script) return;
    uint64_t undecided = 0;
    if (script.aborted.load(std::memory_order_acquire)) {
        // An aborted activation never commits, but its coordinator may not have cancelled its
        // epoch yet. Publish the cancellation here, keeping the recorded reason (an OOM stays an
        // OOM), so callers that re-read the epoch (txn_group_touch, multi_touch_key) see a dead
        // candidate instead of counting a spurious OrderViolation. AT4.12 escalated scripts
        // touch such candidates routinely; the coordinator's own later CAS becomes a no-op.
        script.epoch.compare_exchange_strong(undecided, kAtomicCancelledEpoch,
                                             std::memory_order_acq_rel);
        return;
    }
    if (script.epoch.compare_exchange_strong(undecided, kAtomicCancelledEpoch,
                                             std::memory_order_acq_rel)) {
        script.script_conflict.store(true, std::memory_order_release);
        script.aborted.store(true, std::memory_order_release);
    }
}

void multi_cancel_intent(AtomicScriptIntent& intent, const ScatterState* self) {
    UnitRef& unit = atomic_intent_unit(intent);
    // Group wildcard intents are lifetime anchors, not dependencies. Claims
    // gate writes on the actual keys; unrelated keys must ignore this anchor.
    if (unit.unit_kind == UnitRef::Kind::Group) return;
    if (unit.unit_kind != UnitRef::Kind::Txn || (self && self->multi_parent == unit.unit)) return;
    auto& decision = *reinterpret_cast<MultiDecision*>(unit.epoch);
    const uint32_t shard =
        intent.kind == 2 ? intent.hash : decision.owner->server->router().shard_of(intent.hash);
    if (!self && !decision.epoch.load(std::memory_order_acquire) &&
        !decision.aborted.load(std::memory_order_acquire))
        decision.owner->server->note_txn(decision.owner->server->worker_of_shard(shard),
                                         TxnCounter::OrderViolations);
}

void atomic_cancel_unit_record(AtomicEntry& entry) { multi_cancel_record(entry); }
void atomic_cancel_unit_intent(AtomicScriptIntent& intent) { multi_cancel_intent(intent); }
void atomic_shutdown_unit_intent(AtomicScriptIntent& intent) {
    UnitRef& unit = atomic_intent_unit(intent);
    if (unit.unit_kind == UnitRef::Kind::Group) {
        auto& state = *static_cast<ScatterState*>(const_cast<void*>(unit.unit));
        uint64_t zero = 0;
        if (state.epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch)) {
            state.aborted.store(true, std::memory_order_relaxed);
            aof_abort_scatter_group(state);
        }
        const uint32_t shard =
            intent.kind == 2 ? intent.hash : state.server->router().shard_of(intent.hash);
        state.server->note_txn(state.server->worker_of_shard(shard), TxnCounter::IntentsLive,
                               uint64_t{0} - 1);
        return;
    }
    if (unit.unit_kind != UnitRef::Kind::Txn) std::abort();
    auto& decision = *reinterpret_cast<MultiDecision*>(unit.epoch);
    auto& state = *decision.owner;
    uint64_t undecided = 0;
    if (decision.epoch.compare_exchange_strong(undecided, kAtomicCancelledEpoch,
                                               std::memory_order_relaxed)) {
        // All producers have stopped; shutdown cancels any undecided attempt.
        decision.aborted.store(true, std::memory_order_relaxed);
        aof_abort_group(state.aof_group);
    }
    const uint32_t shard =
        intent.kind == 2 ? intent.hash : state.server->router().shard_of(intent.hash);
    state.server->note_txn(state.server->worker_of_shard(shard), TxnCounter::IntentsLive,
                           uint64_t{0} - 1);
}

namespace {

thread_local const DatabaseMap::Map* multi_watch_map = nullptr;
struct MultiWatchMapScope {
    const DatabaseMap::Map* selected;
    const DatabaseMap::Map* previous = nullptr;
    explicit MultiWatchMapScope(const DatabaseMap::Map* map) : selected(map) {
        if (selected) {
            previous = multi_watch_map;
            multi_watch_map = selected;
        }
    }
    ~MultiWatchMapScope() {
        if (selected) multi_watch_map = previous;
    }
};
uint8_t watch_write_database(Server* server, uint8_t physical) {
    if (multi_watch_map) {
        for (unsigned logical = 0; logical < 256; ++logical)
            if ((*multi_watch_map)[logical] == physical) return logical;
        std::abort();
    }
    return server ? server->databases().logical(physical) : physical;
}
void watch_note_database(Shard::WatchReservation& reservation, Server* server, uint8_t physical) {
    const auto db = watch_write_database(server, physical);
    reservation.dirty_databases[db / 64] |= uint64_t{1} << (db % 64);
}

constexpr uintptr_t kMultiTaskTag = 1;

MultiSession* ensure_multi_session(Client& client) {
    if (client.multi_session()) return client.multi_session();
    auto* session = new (std::nothrow) MultiSession;
    if (session) client.set_multi_session(session);
    return session;
}

void release_admission(MultiExecState& state) {
    if (state.server) state.server->atomic_apply_close(state.owner_io, state.apply_open);
    if (!state.admitted) return;
    state.server->atomic_retire_group(state.owner_io, state.admission_generation);
    state.admitted = false;
    state.server->atomic_credit_doorbell(state.owner_io);
}

// Does `group_epoch` name a word THIS transaction publishes through? A transaction is one logical
// unit spread over several epoch words: the plain per-key installs publish through `state.decision.epoch`,
// and every cross-shard command lowered inside the same EXEC keeps its own ScatterState and
// publishes through that one. Anything asking "is there an undecided record here that is not mine"
// has to accept all of them, or the transaction answers yes against its own RENAME/LMPOP child.
// `commands` and their scatter pointers are written by IO in prepare_commands() before the first
// fragment is posted, and cleared only by destroy_multi_children() at retirement, which cannot run
// while a fragment is still executing -- so this walk is stable on an owner thread.
bool multi_state_owns_epoch(const MultiExecState& state, const void* group_epoch) {
    if (!group_epoch) return false;
    if (group_epoch == static_cast<const void*>(&state.decision.epoch)) return true;
    for (const auto& command : state.commands)
        if (command && command->scatter &&
            group_epoch == static_cast<const void*>(&command->scatter->epoch))
            return true;
    return false;
}

bool multi_records_done(const MultiExecState& state) {
    if (state.record_refs.load(std::memory_order_acquire) != 0 ||
        state.watch_refs.load(std::memory_order_acquire) != 0)
        return false;
    for (const auto& command : state.commands)
        if (command->scatter && !xshard_multi_child_records_done(*command->scatter)) return false;
    return true;
}

void destroy_multi_children(MultiExecState& state) {
    if (__builtin_expect(state.server->latency_tracking(), false))
        for (const auto& command : state.commands)
            if (command->op) latency_tracking_forget(*command->op);
    for (const auto& command : state.commands) {
        if (!command->scatter) continue;
        xshard_destroy(command->scatter, *state.scatter_pool, state.owner_io);
        command->scatter = nullptr;
    }
    // Unrelated deferred arenas are reaped once at the IO pass boundary.
    // Child destruction above already releases every child whose references are zero.
}

#if TOMO_STRICT_BUILD
// STRICT11INFO: a unit that places a whole-shard claim (a claimed whole-scope reader: INFO keyspace,
// DBSIZE, KEYS, RANDOMKEY, SCAN in its claimed attempt; or a write EXEC holding one of them) raises
// the census barrier (Server::census_barrier_raise) only once its attempt is PUBLISHED to its owners
// (IO thread, right after multi_dispatch_attempt succeeded): a refused publication leaves the frame
// waiting for admission (atomic backpressure), which its own barrier would refuse forever. The count
// is dropped exactly once, by whichever comes first of its last claim's placement (an owner) and its
// destruction (exchange on census_barrier).
bool strict_whole_shard_claims(const MultiExecState& state) {
    if (!multi_uses_claims(state)) return false;
    for (const auto& shard_claims : state.claims)
        for (const auto& claim : shard_claims)
            if (claim.key.empty()) return true;
    return false;
}
void strict_census_barrier_raise(Server& server, MultiExecState& state) {
    if (state.census_barrier.load(std::memory_order_acquire) || !strict_whole_shard_claims(state))
        return;
    if (!server.census_barrier_raise()) return;  // saturated: this reader waits without a count
    // An owner that already placed the last claim found no count: the count then lives until the
    // reader is destroyed (its census is under way).
    if (state.census_barrier.exchange(true, std::memory_order_acq_rel))
        server.census_barrier_lower(0, false);  // unreachable (one IO thread raises): keep one count
}
#endif

void destroy_multi_state(MultiExecState* state) {
    if (!state) return;
    if (__builtin_expect(atomic_tripwire_enabled(), false)) atomic_tripwire_forget_scope(state);
    if (!multi_records_done(*state)) std::abort();
    // The cut bracket is register-at-dispatch / unregister-at-retire, both on the connection's own
    // IO thread. Reaching destruction still holding it would mean this thread's published cleanup
    // floor is pinned to a dead transaction, so cleanup would stop advancing server-wide. That is
    // an engine invariant, not an input condition; make it loud rather than silently degrading.
    if (state->snapshot_registered) std::abort();
#if TOMO_STRICT_BUILD
    // STRICT11INFO: a reader destroyed before its last claim was placed drops its barrier count.
    // No ring here (the destroying thread's identity is not known): a refused IO re-checks on the
    // next credit retirement's doorbell or its park timeout.
    if (state->census_barrier.exchange(false, std::memory_order_acq_rel))
        state->server->census_barrier_lower(0, false);
#endif
    notify_discard_batch(state->notify.exchange(nullptr, std::memory_order_acq_rel));
    destroy_multi_children(*state);
    release_admission(*state);
    recycle_multi_state(state);
}

bool multi_engine_policy_refusal(const Op& op) {
    const Slice control = op.cmd_name();
    if ((control.eq_icase("acl") || control.eq_icase("subscribe") ||
         control.eq_icase("psubscribe") || control.eq_icase("ssubscribe") ||
         control.eq_icase("unsubscribe") || control.eq_icase("punsubscribe") ||
         control.eq_icase("sunsubscribe")) &&
        !clientcompat_post())
        return true;
    // Owner decision group 5: these are engine limitations, NOT Redis no_multi flags.
    // FLUSH's range unit still owns a separate placement/decision/collapse
    // lifecycle; composing it under EXEC needs child-aware lowering. DEBUG
    // loaders need the separately approved database-boundary design.
    return (multi_verb(op.spec) == MultiVerb::V_flushall) ||
           (multi_verb(op.spec) == MultiVerb::V_flushdb) ||
           ((multi_verb(op.spec) == MultiVerb::V_debug) && op.argc() == 2 &&
            (op.arg(1).eq_icase("reload") || op.arg(1).eq_icase("loadaof")));
}

bool multi_subscription(MultiVerb verb) {
    return verb == MultiVerb::V_subscribe || verb == MultiVerb::V_unsubscribe ||
           verb == MultiVerb::V_psubscribe || verb == MultiVerb::V_punsubscribe ||
           verb == MultiVerb::V_ssubscribe || verb == MultiVerb::V_sunsubscribe;
}

bool queued_copy(const Op& op, MultiQueuedCommand& out,
                 std::shared_ptr<MultiArgArena> arena = {}) {
    out.spec = op.spec;
    out.verb = multi_verb(op.spec);
    try {
        if (!arena) arena = std::make_shared<MultiArgArena>();
        const size_t first = arena->ranges.size();
        size_t bytes = 0;
        for (uint32_t i = 0; i < op.argc(); ++i) bytes += op.arg(i).n;
        const size_t required_bytes = arena->bytes.size() + bytes;
        const size_t required_ranges = first + op.argc();
#ifdef TOMO_EXECSETUP_NO_REUSE
        arena->bytes.reserve(required_bytes);
        arena->ranges.reserve(required_ranges);
#else
        // Amortize the first large transaction too, not just later reuse.
        if (required_bytes > arena->bytes.capacity())
            arena->bytes.reserve(std::max(required_bytes, arena->bytes.capacity() * 2));
        if (required_ranges > arena->ranges.capacity())
            arena->ranges.reserve(std::max(required_ranges, arena->ranges.capacity() * 2));
#endif
        for (uint32_t i = 0; i < op.argc(); ++i) {
            const auto arg = op.arg(i);
            arena->ranges.push_back({arena->bytes.size(), arg.n});
            arena->bytes.insert(arena->bytes.end(), arg.p, arg.p + arg.n);
        }
        out.argv = {std::move(arena), first, op.argc()};
    } catch (const std::bad_alloc&) {
        return false;
    }
    return true;
}

MultiBlockingPop multi_blocking_pop(const MultiQueuedCommand& queued) {
    if ((queued.verb == MultiVerb::V_blpop)) return MultiBlockingPop::Blpop;
    if ((queued.verb == MultiVerb::V_brpop)) return MultiBlockingPop::Brpop;
    if ((queued.verb == MultiVerb::V_blmpop)) return MultiBlockingPop::Blmpop;
    if ((queued.verb == MultiVerb::V_bzpopmin)) return MultiBlockingPop::Bzpopmin;
    if ((queued.verb == MultiVerb::V_bzpopmax)) return MultiBlockingPop::Bzpopmax;
    if ((queued.verb == MultiVerb::V_bzmpop)) return MultiBlockingPop::Bzmpop;
    return MultiBlockingPop::None;
}

void command_key_args(const MultiQueuedCommand& queued, std::vector<uint32_t>& args) {
    const CommandSpec& spec = *queued.spec;
    // Script metadata extends through ARGV; only the declared KEYS can own an AOF fragment.
    if (spec.flags & CmdFlags::ScriptRoute) {
        int64_t count = 0;
        if (queued.argv.size() < 3 ||
            !parse_i64(Slice(queued.argv[2].data(), queued.argv[2].size()), count) || count < 0 ||
            static_cast<uint64_t>(count) > queued.argv.size() - 3)
            return;
        for (uint32_t i = 0; i < static_cast<uint32_t>(count); i++) args.push_back(3 + i);
        return;
    }
    if (spec.flags & CmdFlags::StreamRoute) {
        uint32_t streams = 1;
        while (streams < queued.argv.size() &&
               !Slice(queued.argv[streams].data(), queued.argv[streams].size()).eq_icase("streams"))
            streams++;
        if (streams == queued.argv.size() || ((queued.argv.size() - streams - 1) & 1u)) return;
        const uint32_t count = static_cast<uint32_t>((queued.argv.size() - streams - 1) / 2);
        for (uint32_t arg = streams + 1; arg < streams + 1 + count; arg++) args.push_back(arg);
        return;
    }
    const MultiBlockingPop blocking = multi_blocking_pop(queued);
    if (blocking == MultiBlockingPop::Blpop || blocking == MultiBlockingPop::Brpop ||
        blocking == MultiBlockingPop::Bzpopmin || blocking == MultiBlockingPop::Bzpopmax) {
        for (uint32_t arg = 1; arg + 1 < queued.argv.size(); arg++) args.push_back(arg);
        return;
    }
    if (blocking == MultiBlockingPop::Blmpop || blocking == MultiBlockingPop::Bzmpop) {
        int64_t parsed = 0;
        const Slice count(queued.argv[2].data(), static_cast<uint32_t>(queued.argv[2].size()));
        if (!parse_i64(count, parsed) || parsed < 1 || static_cast<uint64_t>(parsed) > UINT32_MAX ||
            3 + static_cast<uint64_t>(parsed) >= queued.argv.size())
            return;
        for (uint32_t arg = 3; arg < 3 + static_cast<uint32_t>(parsed); arg++) args.push_back(arg);
        return;
    }
    if (spec.first_key <= 0 || spec.key_step <= 0) return;
    const uint32_t last = spec.last_key < 0
                              ? static_cast<uint32_t>(queued.argv.size() - 1)
                              : std::min<uint32_t>(static_cast<uint32_t>(spec.last_key),
                                                   static_cast<uint32_t>(queued.argv.size() - 1));
    for (uint32_t arg = static_cast<uint32_t>(spec.first_key); arg <= last;
         arg += static_cast<uint32_t>(spec.key_step))
        args.push_back(arg);
    // SORT'S STORE DESTINATION IS AN OPTION WORD, NOT PART OF ITS REGISTRY KEY RANGE (1..1), so the
    // loop above misses it. A queued `SORT src STORE dst` therefore looked like a ONE-key command:
    // classify_multi_command() saw a single shard, called it Local, and EXEC ran the same-owner arm
    // on the SOURCE's shard -- which installed `dst` in the source's table. The key was then
    // invisible to every routed lookup (EXISTS/TYPE/LRANGE answer on dst's real owner) while KEYS
    // and DBSIZE still counted it, and a snapshot would have persisted it under the wrong shard.
    // Naming the destination here restores the ordinary lowering: same shard stays Local and is
    // correct; different shards fall through to xshard_prepare's two-hop apply. It also puts the
    // destination into add_write_key(), so WATCH on it now sees the write.
    // SORT_RO is excluded by name: STORE is a syntax error there, so it names no destination.
    if ((queued.verb == MultiVerb::V_sort)) {
        uint32_t store_arg = 0;
        for (uint32_t i = 2; i < queued.argv.size(); i++) {
            const Slice word(queued.argv[i].data(), static_cast<uint32_t>(queued.argv[i].size()));
            // Mirror parse_sort_options' grammar exactly, because a BY or GET pattern may itself
            // be the word STORE and must not be mistaken for the option.
            if (word.eq_icase("limit") && i + 2 < queued.argv.size())
                i += 2;
            else if ((word.eq_icase("by") || word.eq_icase("get")) && i + 1 < queued.argv.size())
                i++;
            else if (word.eq_icase("store") && i + 1 < queued.argv.size())
                store_arg = ++i;
        }
        if (store_arg) args.push_back(store_arg);  // last STORE wins, as the parser records it
    }
}

// True when a queued SORT will READ keys derived from its elements. Such a command touches shards
// that no key of the transaction names, so it cannot be executed as an ordinary one-key Local child:
// see the participation note in prepare_commands().
bool multi_sort_dereferences(const MultiQueuedCommand& queued) {
    if (!(queued.verb == MultiVerb::V_sort) && !(queued.verb == MultiVerb::V_sort_ro)) return false;
    const uint32_t argc = static_cast<uint32_t>(queued.argv.size());
    for (uint32_t i = 2; i < argc; i++) {
        const Slice word(queued.argv[i].data(), static_cast<uint32_t>(queued.argv[i].size()));
        // Mirror parse_sort_options' grammar so an option word appearing INSIDE a pattern is not
        // mistaken for the option itself.
        if (word.eq_icase("limit") && i + 2 < argc) {
            i += 2;
            continue;
        }
        if (!(word.eq_icase("by") || word.eq_icase("get")) || i + 1 >= argc) continue;
        const auto pattern = queued.argv[++i];
        // `#` is the element and a pattern with no '*' is a constant nil: neither reads a key.
        const bool self = word.eq_icase("get") && pattern.size() == 1 && pattern[0] == '#';
        if (!self && pattern.find('*') != std::string::npos) return true;
    }
    return false;
}

bool contains_shard(const std::vector<int32_t>& shards, int32_t shard) {
    return std::find(shards.begin(), shards.end(), shard) != shards.end();
}

void add_shard(std::vector<int32_t>& shards, int32_t shard) {
    if (!contains_shard(shards, shard)) shards.push_back(shard);
}

bool multi_xshard_stage_has_group(const MultiCommand& command, uint32_t stage, int32_t shard) {
    if (stage >= MultiCommand::kXshardStages || shard < 0 || shard >= 256) std::abort();
    const uint32_t sid = static_cast<uint32_t>(shard);
    return (*command.xshard_stage_groups)[stage][sid >> 6] & (1ull << (sid & 63));
}

bool make_child_op(MultiCommand& command) {
    if (!command.op) command.op = std::make_unique<Op>();
    command.op->reset();
    command.op->spec = command.queued.spec;
    for (const auto arg : command.queued.argv)
        if (!command.op->push_arg(Slice(arg.data(), static_cast<uint32_t>(arg.size()))))
            return false;
    return true;
}

bool validate_multi_blocking_timeout(Op& op, MultiBlockingPop kind) {
    const uint32_t timeout_arg =
        (kind == MultiBlockingPop::Blmpop || kind == MultiBlockingPop::Bzmpop) ? 1 : op.argc() - 1;
    int64_t timeout_ms = 0;
    if (blocking_reply_timeout_error(op, parse_timeout_ms(op.arg(timeout_arg), timeout_ms)))
        return false;
    if (timeout_ms != 0) {
        timespec now{};
        ::clock_gettime(CLOCK_REALTIME, &now);
        const int64_t now_ms = static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
        if (timeout_ms > INT64_MAX - now_ms) {
            reply_err(op.sink(), "ERR timeout is out of range");
            return false;
        }
    }
    return true;
}

bool normalize_multi_blocking_pop(MultiCommand& command) {
    const MultiBlockingPop kind = command.blocking_pop;
    const bool list = kind == MultiBlockingPop::Blpop || kind == MultiBlockingPop::Brpop ||
                      kind == MultiBlockingPop::Blmpop;
    const bool single = kind == MultiBlockingPop::Blpop || kind == MultiBlockingPop::Brpop ||
                        kind == MultiBlockingPop::Bzpopmin || kind == MultiBlockingPop::Bzpopmax;
    const char* alias = list ? "LMPOP" : "ZMPOP";
    const CommandSpec* spec = command_lookup(Slice(alias, 5));
    if (!spec) return false;
    if (command.queued.spec->flags & CmdFlags::NotifySelected) spec = command_notify_variant(spec);

    command.exec_argv.clear();
    if (single) {
        command.exec_argv.reserve(command.queued.argv.size() + 3);
        command.exec_argv.emplace_back(alias);
        command.exec_argv.push_back(std::to_string(command.queued.argv.size() - 2));
        for (uint32_t i = 1; i + 1 < command.queued.argv.size(); i++)
            command.exec_argv.emplace_back(command.queued.argv[i]);
        const bool right_or_max =
            kind == MultiBlockingPop::Brpop || kind == MultiBlockingPop::Bzpopmax;
        command.exec_argv.emplace_back(list ? (right_or_max ? "RIGHT" : "LEFT")
                                            : (right_or_max ? "MAX" : "MIN"));
        command.exec_argv.emplace_back("COUNT");
        command.exec_argv.emplace_back("1");
        command.pop_reply_shape =
            static_cast<uint8_t>(list ? PopReplyShape::ListPair : PopReplyShape::ZsetTriple);
    } else {
        command.exec_argv.reserve(command.queued.argv.size() - 1);
        command.exec_argv.emplace_back(alias);
        for (uint32_t i = 2; i < command.queued.argv.size(); i++)
            command.exec_argv.emplace_back(command.queued.argv[i]);
        command.pop_reply_shape = static_cast<uint8_t>(PopReplyShape::Mpop);
    }

    command.op->reset();
    command.op->spec = spec;
    for (const std::string& arg : command.exec_argv)
        if (!command.op->push_arg(Slice(arg.data(), static_cast<uint32_t>(arg.size()))))
            return false;
    // Shards still describe the same keys, but their argv positions changed.
    // Claims, tracking and AOF postimages must read the normalized key slices,
    // not the old timeout/count/direction positions.
    for (uint32_t i = 0; i < command.key_args.size(); ++i) command.key_args[i] = 2 + i;
    return true;
}

MultiCommandKind classify_multi_command(MultiCommand& command) {
#if TOMO_STRICT_BUILD
    if (command.op->cmd_name().eq_icase("dbsize")) return MultiCommandKind::Unsupported;
#endif
    if (multi_subscription(command.queued.verb)) return MultiCommandKind::IoLocal;
    if ((command.queued.verb == MultiVerb::V_swapdb)) return MultiCommandKind::Swapdb;
    if ((command.queued.verb == MultiVerb::V_ping)) return MultiCommandKind::Ping;
    if ((command.queued.verb == MultiVerb::V_echo)) return MultiCommandKind::Echo;
    if ((command.queued.verb == MultiVerb::V_unwatch)) return MultiCommandKind::UnwatchReply;
    if (command.queued.spec->flags & CmdFlags::ConnLocal) return MultiCommandKind::IoLocal;
    if (command.queued.spec->flags & CmdFlags::ConfigRoute)
        return command_config_routes_all_shards(*command.op, true) ? MultiCommandKind::Unsupported
                                                                   : MultiCommandKind::Admin;
    // SubcmdRoute containers ride CursorShard only to reach the IO special-route hook; they are
    // not cursor commands. Their keyed forms have a truthful key range and fall through to Local;
    // their keyless subcommands answer on the IO thread.
    if (command.queued.spec->flags & CmdFlags::SubcmdRoute)
        return command.key_args.empty() ? MultiCommandKind::IoLocal : MultiCommandKind::Local;
    if ((command.queued.spec->flags & CmdFlags::CursorShard) &&
        !(command.queued.spec->flags & CmdFlags::StreamRoute))
        return MultiCommandKind::Scan;
    // These six execute through a normalized nonblocking xshard child even when all keys happen
    // to share one owner. Calling their ordinary Blocking handler from EXEC would park the whole
    // transaction, which Redis never does.
    if (command.blocking_pop != MultiBlockingPop::None ||
        (command.queued.verb == MultiVerb::V_move))
        return MultiCommandKind::Unsupported;
    if (command.key_args.empty()) return MultiCommandKind::Unsupported;
    // A DEREFERENCING SORT IS NEVER LOCAL, however few keys it names. Its BY/GET patterns read keys
    // derived from the source's ELEMENTS, on shards this transaction never declared, and a Local
    // child is ordered only against the commands that share its one shard -- so an earlier MSET
    // still pending on a weight key's shard would be invisible to it. As an Xshard child it can
    // declare every shard as a participant and take the transaction's ordinary stage barrier.
    if (multi_sort_dereferences(command.queued)) return MultiCommandKind::Unsupported;
    bool same = true;
    for (size_t i = 1; i < command.key_shards.size(); i++)
        same &= command.key_shards[i] == command.key_shards[0];
    if (same) {
        // The ordinary scatter dispatcher deliberately retains HLL gather/merge
        // even on one shard. Its local handlers cannot perform these operations.
        // Reuse that same lowering inside EXEC (including its transaction cut).
        if (command.queued.verb == MultiVerb::V_pfmerge ||
            (command.queued.verb == MultiVerb::V_pfcount && command.key_args.size() > 1))
            return MultiCommandKind::Unsupported;
        return MultiCommandKind::Local;
    }
    if ((command.queued.verb == MultiVerb::V_mget)) return MultiCommandKind::Mget;
    if ((command.queued.verb == MultiVerb::V_mset)) return MultiCommandKind::Mset;
    if ((command.queued.verb == MultiVerb::V_msetnx)) return MultiCommandKind::Msetnx;
    if ((command.queued.verb == MultiVerb::V_del) || (command.queued.verb == MultiVerb::V_unlink))
        return MultiCommandKind::Del;
    if ((command.queued.verb == MultiVerb::V_exists) || (command.queued.verb == MultiVerb::V_touch))
        return MultiCommandKind::Exists;
    return MultiCommandKind::Unsupported;
}

bool state_writes_key(const MultiExecState& state, const MultiWatchedKey& watched) {
    for (const MultiWriteKey& key : state.write_keys)
        if (key.signals_watch && key.shard == watched.shard && key.ns == watched.ns &&
            key.key == watched.key)
            return true;
    return false;
}

#if TOMO_STRICT_BUILD
bool strict_command_writes(const MultiCommand& command) {
    if (command.queued.verb == MultiVerb::V_pfcount) return false;
    // command_key_args includes SORT's STORE destination, respecting BY/GET grammar.
    if (command.queued.verb == MultiVerb::V_sort && command.key_args.size() == 1) return false;
    return command.queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite);
}
#endif
#if TOMO_STRICT_BUILD
// F3: strict_command_writes only exempts PFCOUNT and SORT without STORE; a
// loader child (DEBUG RELOAD/LOADAOF) and every atomic group stay writers.
bool strict_multi_command_writes(const MultiCommand& command) {
    const auto* child = command.scatter;
    const bool loader =
        child && (child->kind == Kind::DebugReload || child->kind == Kind::DebugLoadAof);
#ifdef TOMO_STRICT4MK_NC_LOADER_READONLY
    return strict_command_writes(command) &&
           ((command.queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) ||
            (child && child->atomic_group) || loader); // negative-control: the audited F3 defect
#else
    return (strict_command_writes(command) &&
            (command.queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))) ||
           (child && child->atomic_group) || loader;
#endif
}
#endif
void add_write_key(MultiExecState& state, const MultiCommand& command, uint32_t index) {
#if TOMO_STRICT_BUILD
    if (!strict_command_writes(command)) return;
#endif
    if (!(command.queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))) return;
    if (command.kind == MultiCommandKind::Unsupported) return;
    const uint32_t arg = command.key_args[index];
    const Slice key = command.op->arg(arg);
    const int32_t shard = command.key_shards[index];
    MultiWriteKey candidate{key.sv(), FlatStore::hash_key(key), shard,
                            static_cast<uint8_t>(key.ns),
                            !(command.queued.verb == MultiVerb::V_xreadgroup)};
    const auto [position, inserted] = state.write_key_set.emplace(candidate);
    if (!inserted) {
        if (candidate.signals_watch && !position->signals_watch) {
            position->signals_watch = true;
            for (auto& prior : state.write_keys)
                if (MultiWriteKeyEqual{}(prior, candidate)) {
                    prior.signals_watch = true;
                    break;
                }
        }
        return;
    }
    state.write_keys.push_back(std::move(candidate));
}

bool command_has_owner_work(const MultiCommand& command);

Slice txn_claim_slice(const TxnClaim& claim) { return claim.key.slice(); }

void txn_add_claim(std::vector<TxnClaim>& claims, Slice key, TxnClaimMode mode,
                   bool whole = false, bool borrow = false) {
    const auto hash = whole ? 0 : FlatStore::hash_key(key);
    TxnKeyName name = whole ? TxnKeyName{} : TxnKeyName::borrowed(key, hash);
    for (auto& claim : claims) {
        if (claim.hash == hash && claim.key == name) {
            if (mode == TxnClaimMode::Write) claim.mode = mode;
            return;
        }
    }
    if (!whole && !borrow) name = TxnKeyName(database_owned_key(key));
    claims.push_back({std::move(name), hash, mode});
}
void txn_add_arena_claim(std::vector<TxnClaim>& claims, Slice key, TxnClaimMode mode,
                         bool whole = false) {
    txn_add_claim(claims, key, mode, whole, true);
}

void txn_cap_claims(std::vector<TxnClaim>& claims) {
    if (claims.size() <= kTxnClaimsPerShard) return;
    TxnClaimMode mode = TxnClaimMode::Read;
    for (const auto& claim : claims)
        if (claim.mode == TxnClaimMode::Write) mode = claim.mode;
    claims.clear();
    claims.push_back({{}, 0, mode});
}

// IO-only discovery. A slot is stable once assigned, including at 256 shards:
// 255 is the unused marker until all 256 participants have been discovered.
uint32_t ensure_state_slot(MultiExecState& state, int32_t sid) {
    if (state.shard_slots.empty()) return static_cast<uint32_t>(sid);
    if (state.shard_slots[sid] != 255 || state.claims.size() == 256) return state.shard_slots[sid];
    const auto slot = state.claims.size();
    if (slot < state.spare_claims.size())
        state.claims.push_back(std::move(state.spare_claims[slot]));
    else state.claims.emplace_back();
    if (slot < state.spare_shard_commands.size())
        state.shard_commands.push_back(std::move(state.spare_shard_commands[slot]));
    else state.shard_commands.emplace_back();
    state.shard_slots[sid] = static_cast<uint8_t>(slot);
    return static_cast<uint32_t>(slot);
}
void add_state_shard(MultiExecState& state, int32_t sid) {
    // Claims can name a shard outside the actual owner task set (registry
    // metadata includes option tokens for some lowered commands). Keep those
    // exact historical claims without adding owner tasks or changing barriers.
    ensure_state_slot(state, sid);
    add_shard(state.shards, sid);
}
void allocate_participant_state(MultiExecState& state, uint32_t count) {
    if (count > state.participant_capacity) {
        state.participants = std::make_unique<MultiParticipantSlot[]>(count);
        state.bind_participants();
        state.participant_capacity = count;
        if (state.server) state.server->note_txn(state.owner_io, TxnCounter::ExecWaveSlots, count);
    }
    for (uint32_t slot = 0; slot < count; ++slot) {
        state.owner_retries[slot].~MultiOwnerRetryNode();
        new (&state.owner_retries[slot]) MultiOwnerRetryNode;
        state.owner_retries[slot].markless = state.kind != MultiStateKind::Execute;
        if (state.place_blockers) state.place_blockers[slot].clear();
        state.shard_aborted[slot].store(false, std::memory_order_relaxed);
    }
    state.shard_cursors.assign(count, 0);
    state.watch_shard_done.assign(count, 0);
    state.execution_joined.assign(count, 0);
    state.final_shard_done.assign(count, 0);
    state.aof_shard_done.assign(count, 0);
    state.execution_noted.assign(count, 0);
    state.per_shard_intents.assign(count, 0);
}

void prepare_claims(MultiExecState& state) {
    for (const auto& command : state.commands) {
        if (!command_has_owner_work(*command)) continue;
        const auto* child = command->scatter;
        const bool loader =
            child && (child->kind == Kind::DebugReload || child->kind == Kind::DebugLoadAof);
        const bool writes =
#if TOMO_STRICT_BUILD
            strict_multi_command_writes(*command) || loader
#else
            (command->queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) ||
            (child && child->atomic_group) || loader
#endif
            ;
        state.read_only &= !writes;
        const auto mode = writes ? TxnClaimMode::Write : TxnClaimMode::Read;
        for (size_t i = 0; i < command->key_args.size(); ++i)
            txn_add_arena_claim(state.claims[ensure_state_slot(state, command->key_shards[i])],
                                command->op->arg(command->key_args[i]), mode);
        if (child)
            for (uint32_t i = 0; i < child->key_count; ++i)
                txn_add_arena_claim(state.claims[ensure_state_slot(state, child->keys[i].shard)],
                                    command->op->arg(child->keys[i].arg), mode);
        const bool whole =
            loader || (command->queued.verb == MultiVerb::V_scan) ||
            (child && ((child->kind == Kind::Sort && child->sort_options.deref) ||
                       child->kind == Kind::AllShards || child->kind == Kind::DatabaseInfo ||
                       child->kind == Kind::DbsizeExact || child->kind == Kind::RandomKey ||
                       child->kind == Kind::Keys));
        if (whole)
            for (int32_t sid : command->participants)
                txn_add_arena_claim(state.claims[state.slot(sid)], {},
                              loader || (writes && child && child->kind == Kind::AllShards)
                                  ? TxnClaimMode::Write
                                  : TxnClaimMode::Read,
                              true);
    }
    // WATCH keys are part of placement's conflict set even when no queued
    // command accesses them. Inactive namespace aliases are validation-only.
    for (const auto& watched : state.watched) {
        if ((*state.database_map)[watched.db] != watched.ns) continue;
        txn_add_arena_claim(state.claims[state.slot(watched.shard)],
                      Slice(watched.key.data(), watched.key.size(), watched.ns),
                      state_writes_key(state, watched) ? TxnClaimMode::Write : TxnClaimMode::Read);
    }
    for (auto& claims : state.claims) txn_cap_claims(claims);
    // Exact claims already retire all decided reservations for that physical
    // key. Keep the cold sweep only for capped whole-shard claims, inactive
    // WATCH aliases and synthetic/unprepared cleanup states.
    if (!state.read_only) {
        const auto covered = [&](const auto& key) {
            for (const auto& claim : state.claims[state.slot(key.shard)])
                if (claim.key.size() == key.key.size() + 1 &&
                    static_cast<uint8_t>(claim.key[0]) == key.ns &&
                    claim.key.slice().sv() == key.key)
                    return true;
            return false;
        };
        for (auto& key : state.write_keys) key.claim_finalizes = covered(key);
        for (auto& key : state.watched) key.claim_finalizes = covered(key);
    }
}

bool prepare_commands(Server& server, MultiExecState& state,
                      std::vector<MultiQueuedCommand>& queue) {
    try {
        state.commands.reserve(queue.size());
        state.write_key_set.reserve(queue.size());
        auto routing_map = server.databases().capture();
#if TOMO_STRICT_BUILD
        // The logical-to-physical database map this unit is routed with.
        state.strict_map_epoch = routing_map.epoch;
#endif
        const bool swaps =
            !kSingleDatabase && std::any_of(queue.begin(), queue.end(), [](const auto& queued) {
                return (queued.verb == MultiVerb::V_swapdb);
            });
        if (swaps || !state.watched.empty())
            state.database_map = std::make_unique<DatabaseMap::Map>(routing_map);
        uint8_t logical_db = state.client->session().db_index;
        std::unique_ptr<AclPerm> acl_permissions;
        for (MultiQueuedCommand& queued : queue) {
            std::unique_ptr<MultiCommand> command;
            if (!state.spare_commands.empty()) {
                command = std::move(state.spare_commands.back());
                state.spare_commands.pop_back();
            } else command = std::make_unique<MultiCommand>();
            if (swaps) command->watch_map = std::make_unique<DatabaseMap::Map>(routing_map);
            command->notify_order_base = static_cast<uint32_t>(state.commands.size()) * 0x10000u;
            command->queued = std::move(queued);
            command->blocking_pop = multi_blocking_pop(command->queued);
            command_key_args(command->queued, command->key_args);
            if (!make_child_op(*command)) return false;
            if (command->op->cmd_name().eq_icase("georadius") ||
                command->op->cmd_name().eq_icase("georadiusbymember")) {
                GeoRoute route;
                geo_prepare_route(*command->op, route);
                // The scatter completion for this family is a STORE reducer.
                // A read-only form has exactly one key and must use its owner
                // handler, including owner-side type/member validation.
                if (!route.store) command->key_args.assign(1, route.source_arg);
            }
            if constexpr (!kSingleDatabase)
                multidb_stamp(server, *command->op, logical_db, routing_map);
            command->key_shards.reserve(command->key_args.size());
            for (uint32_t arg : command->key_args) {
                const uint64_t hash = FlatStore::hash_key(command->op->arg(arg));
                command->key_shards.push_back(server.router().shard_of(hash));
            }
            command->kind = classify_multi_command(*command);
            uint32_t acl_denied_arg = UINT32_MAX;
            const AclDeniedReason acl_denied =
                acl_check_multi(state.client->acl_user_idx(), *command->queued.spec,
                                *command->op, acl_permissions, &acl_denied_arg);
            if (acl_denied != AclDeniedReason::None) {
                command->kind = MultiCommandKind::Prebuilt;
                command->key_args.clear();
                command->key_shards.clear();
                if (!acl_reply_sort_option_denied(*command->op, acl_denied, acl_denied_arg)) {
                    const char* reason =
                        acl_denied == AclDeniedReason::Command
                            ? "no permission to execute the command or subcommand"
                        : acl_denied == AclDeniedReason::Key
                            ? "no permission to touch the specified keys"
                        : acl_denied == AclDeniedReason::Channel
                            ? "no permission to access one of the channels used as arguments"
                            : "no permission";
                    std::string message =
                        "NOPERM ACLs rules changed between the moment the transaction was accumulated and the EXEC call. This command is no longer allowed for the following reason: ";
                    message += reason;
                    reply_err(command->op->sink(), message.c_str());
                    LoopSignals& signals = server.thread(state.owner_io).sig();
                    if (acl_denied == AclDeniedReason::Command)
                        signals.acl_access_denied_cmd++;
                    else if (acl_denied == AclDeniedReason::Key)
                        signals.acl_access_denied_key++;
                    else if (acl_denied == AclDeniedReason::Channel)
                        signals.acl_access_denied_channel++;
                    const uint32_t object_arg =
                        acl_denied_arg < command->queued.argv.size() ? acl_denied_arg : 0;
                    const auto object = command->queued.argv[object_arg];
                    const char* username = acl_username(state.client->acl_user_idx());
                    acl_log_denial(server.thread(state.owner_io), *state.client, acl_denied,
                                   AclLogContext::Multi,
                                   Slice(object.data(), static_cast<uint32_t>(object.size())),
                                   Slice(username, static_cast<uint32_t>(std::strlen(username))));
                }
            }
            if (command->kind != MultiCommandKind::Prebuilt &&
                command->blocking_pop != MultiBlockingPop::None) {
                if (!validate_multi_blocking_timeout(*command->op, command->blocking_pop)) {
                    command->kind = MultiCommandKind::Prebuilt;
                    command->key_args.clear();
                    command->key_shards.clear();
                } else if (!normalize_multi_blocking_pop(*command)) {
                    return false;
                }
            }
            if (command->kind == MultiCommandKind::IoLocal &&
                (command->queued.verb == MultiVerb::V_select)) {
                uint8_t selected = logical_db;
                if (multidb_parse_index(command->op->arg(1), server.cfg().databases, selected))
                    logical_db = selected;
            }
            if (command->kind != MultiCommandKind::Prebuilt &&
                ((command->queued.verb == MultiVerb::V_mset) ||
                 (command->queued.verb == MultiVerb::V_msetnx)) &&
                (command->queued.argv.size() & 1u) == 0) {
                reply_err(command->op->sink(),
                          (command->queued.verb == MultiVerb::V_mset)
                              ? "ERR wrong number of arguments for 'mset' command"
                              : "ERR wrong number of arguments for 'msetnx' command");
                command->kind = MultiCommandKind::Prebuilt;
                command->key_args.clear();
                command->key_shards.clear();
            }
            if constexpr (!kSingleDatabase)
                multidb_stamp(server, *command->op, command->op->db, routing_map);
            if (command->kind == MultiCommandKind::Swapdb) {
                if (!multidb_validate_swap(server, *command->op)) {
                    command->kind = MultiCommandKind::Prebuilt;
                } else {
                    uint8_t first = 0, second = 0;
                    multidb_parse_index(command->op->arg(1), server.cfg().databases, first);
                    multidb_parse_index(command->op->arg(2), server.cfg().databases, second);
                    if (first != second) {
                        command->swap_physical = {routing_map[first], routing_map[second]};
                        state.database_swaps.push_back(
                            {first, second, routing_map[first], routing_map[second]});
                        std::swap(routing_map[first], routing_map[second]);
                        ++routing_map.epoch;
                    }
                    reply_ok(command->op->sink());
                    if constexpr (kSingleDatabase) command->kind = MultiCommandKind::Prebuilt;
                }
            }
            if (state.client->resp3()) command->op->mark_resp3();
            if (command->kind == MultiCommandKind::Admin &&
                (command->queued.verb == MultiVerb::V_debug)) {
                uint64_t sleep_us = 0;
                const auto sleep =
                    debug_sleep_prepare(server, *state.client, *command->op, sleep_us);
                if (sleep == DebugSleepResult::Handled)
                    command->kind = MultiCommandKind::Prebuilt;
                else if (sleep == DebugSleepResult::Deferred) {
                    command->kind = MultiCommandKind::DebugSleep;
                    command->integer.store(sleep_us, std::memory_order_relaxed);
                }
            }
            if (command->kind == MultiCommandKind::Scan &&
                !command_prepare_scan_route(server, *command->op, state.client->ifid_thread(), state.client->id()))
                command->kind = MultiCommandKind::Prebuilt;
            if (command->kind == MultiCommandKind::Unsupported &&
                (command->queued.spec->flags &
                 (CmdFlags::MultiShard | CmdFlags::AllShards | CmdFlags::ConfigRoute))) {
                ScatterDispatch child_dispatch;
                if (!state.scatter_pool) state.scatter_pool = std::make_unique<ScatterArenaPool>();
                command->xshard_stage_groups = std::make_unique<MultiCommand::StageGroups>();
                const ScatterPrepare prepared =
                    xshard_prepare(server, *command->op, *state.scatter_pool, state.owner_io,
                                   state.origin_conn_id, child_dispatch, true, state.client);
                if (prepared == ScatterPrepare::Ready) {
                    command->kind = MultiCommandKind::Xshard;
                    command->scatter = child_dispatch.state;
                    if ((command->queued.verb == MultiVerb::V_move)) {
                        command->key_args.push_back(2);
                        command->key_shards.push_back(
                            server.router().shard_of(FlatStore::hash_key(command->op->arg(2))));
                    }
                    xshard_multi_child_bind(*command->scatter, &state);
                    xshard_multi_child_capture_groups(*command->scatter,
                                                      (*command->xshard_stage_groups)[0]);
                    for (uint32_t i = 0; i < child_dispatch.nshards; i++)
                        add_shard(command->participants, xshard_dispatch_shard(child_dispatch, i));
                    // Phase two can route to a STORE/destination owner not present in the initial
                    // dispatch.  Use the lowering's exact key set: registry metadata for LMPOP,
                    // ZMPOP and option-bearing commands intentionally spans non-key arguments.
                    for (uint32_t i = 0; i < command->scatter->key_count; i++)
                        add_shard(command->participants, command->scatter->keys[i].shard);
                    // A dereferencing SORT reads shards no key of this transaction names, and which
                    // are not knowable until the source has been read. It therefore participates in
                    // EVERY shard: shards outside its scatter group hold the barrier only (the
                    // Xshard arm below waits on `finished` for a shard with no group of its own),
                    // which is what orders the dereference after every earlier command everywhere
                    // and before every later one.
                    if (multi_sort_dereferences(command->queued))
                        for (uint32_t sid = 0; sid < server.nshards(); sid++)
                            add_shard(command->participants, static_cast<int32_t>(sid));
                } else if (prepared == ScatterPrepare::Error) {
                    // Validation errors are execution-time array elements, just as they are when
                    // the same syntactically valid command is run outside MULTI.
                    command->kind = MultiCommandKind::Prebuilt;
                    command->key_args.clear();
                    command->key_shards.clear();
                }
            }
            if (command->kind == MultiCommandKind::Swapdb ||
                command->kind == MultiCommandKind::Admin ||
                command->kind == MultiCommandKind::DebugSleep) {
                for (uint32_t sid = 0; sid < server.nshards(); ++sid)
                    add_shard(command->participants, static_cast<int32_t>(sid));
            } else if (command->kind == MultiCommandKind::Local) {
                command->op->shard = command->key_shards[0];
                const uint32_t first = command->key_args[0];
                command->op->hash = FlatStore::hash_key(command->op->arg(first));
                if (command->queued.spec->flags & CmdFlags::MultiShard)
                    command->op->mark_local_xshard();
                add_shard(command->participants, command->key_shards[0]);
            } else if (command->kind == MultiCommandKind::Scan) {
                add_shard(command->participants, command->op->shard);
            } else if (command->kind == MultiCommandKind::Xshard) {
                // xshard_prepare supplied the exact phase-one participant set above.
                command->scatter->pop_reply_shape =
                    static_cast<PopReplyShape>(command->pop_reply_shape);
            } else if (command->kind == MultiCommandKind::Ping ||
                       command->kind == MultiCommandKind::Echo ||
                       command->kind == MultiCommandKind::UnwatchReply ||
                       command->kind == MultiCommandKind::IoLocal ||
                       command->kind == MultiCommandKind::Prebuilt) {
                add_shard(command->participants, 0);
            } else {
                for (int32_t shard : command->key_shards) add_shard(command->participants, shard);
                if (command->participants.empty()) add_shard(command->participants, 0);
            }
            // Local/SCAN children never grow a second stage or participant.
            // Scatter children retain physical indexing for dynamic waves.
            command->shard_done.assign(
                command->kind == MultiCommandKind::Local || command->kind == MultiCommandKind::Scan
                    ? 1
                    : server.nshards(),
                0);
            state.has_publication |= command->kind == MultiCommandKind::IoLocal &&
                                     ((command->queued.verb == MultiVerb::V_publish) ||
                                      (command->queued.verb == MultiVerb::V_spublish));
            state.has_subscription |= command->kind == MultiCommandKind::IoLocal &&
                                      multi_subscription(command->queued.verb);
            state.has_publication |= state.has_subscription;
            // SCOPE: multi-owner READ fragments, nothing else.  Mget/Exists are reached only when
            // classify_multi_command already found the key set spanning more than one shard, and an
            // Xshard child carries its own participant count.  A single-owner read resolves inside
            // one owner task and cannot straddle anything (the same-owner control reads zero torn),
            // and a write must keep cloning from the newest committed value, so widening this test
            // would buy no isolation and cost the transaction a floor registration.
            const bool sort_deref_read = command->kind == MultiCommandKind::Xshard &&
                                         command->scatter && command->scatter->kind == Kind::Sort &&
                                         command->scatter->sort_options.deref;
            if (sort_deref_read) {
                // STORE makes SORT a write command, but its dynamic BY/GET wave is still a
                // multi-owner read and must borrow the transaction's one registered cut.
                state.exec_read_fanout = true;
            } else if (!(command->queued.spec->flags &
                         (CmdFlags::Write | CmdFlags::SnapshotWrite))) {
                if (command->kind == MultiCommandKind::Mget ||
                    command->kind == MultiCommandKind::Exists)
                    state.exec_read_fanout = true;
                else if (command->kind == MultiCommandKind::Xshard && command->scatter &&
                         command->scatter->nsub > 1)
                    state.exec_read_fanout = true;
            }
            if (command->kind == MultiCommandKind::Mget)
                command->values.resize(command->key_args.size());
            command->pending.store(static_cast<uint32_t>(command->participants.size()),
                                   std::memory_order_relaxed);
            for (size_t i = 0; i < command->key_args.size(); i++) add_write_key(state, *command, i);
            for (int32_t shard : command->participants) add_state_shard(state, shard);
            const uint32_t command_index = static_cast<uint32_t>(state.commands.size());
            if (command_has_owner_work(*command)) {
                for (int32_t shard : command->participants)
                    state.shard_commands[state.slot(static_cast<uint32_t>(shard))].push_back(
                        command_index);
            }
            state.commands.push_back(std::move(command));
        }
        // Preserve the pre-compaction task order: command participants first,
        // then WATCH-only participants. All slots exist before publication.
        for (const auto& watched : state.watched) add_state_shard(state, watched.shard);
        if (!state.database_swaps.empty()) {
            state.database_watch.resize(state.claims.size());
            if (!server.databases().prepare_publish(routing_map, state.database_publish))
                return false;
        }
        prepare_claims(state);
        allocate_participant_state(state, state.claims.size());
        if (state.read_only && state.shards.size() > 1) state.exec_read_fanout = true;
#if TOMO_STRICT_BUILD
        if (state.read_only && state.kind == MultiStateKind::Execute) {
            const auto needed = static_cast<uint32_t>(state.claims.size());
            if (state.strict_reads_spare && state.strict_reads_spare_capacity >= needed) {
                state.strict_reads = std::move(state.strict_reads_spare);
                state.strict_reads_capacity = state.strict_reads_spare_capacity;
                state.strict_reads_spare_capacity = 0;
                for (uint32_t i = 0; i < needed; ++i) state.strict_reads[i].reset_attempt();
            } else {
                state.strict_reads_spare.reset();
                state.strict_reads_spare_capacity = 0;
                state.strict_reads = std::make_unique<order::ReadCollect[]>(needed);
                state.strict_reads_capacity = needed;
            }
            state.strict_broad = false;
            for (const auto& command : state.commands) {
                const auto* child = command->scatter;
                if (command->kind == MultiCommandKind::Scan ||
                    (child && (child->kind == Kind::AllShards || child->kind == Kind::RandomKey ||
                               child->kind == Kind::DatabaseInfo || child->kind == Kind::DbsizeExact ||
                               child->kind == Kind::Keys)))
                    state.strict_broad = true;
            }
            state.strict_collect_pending.store(state.shards.size(), std::memory_order_relaxed);
            state.strict_validate_pending.store(state.shards.size(), std::memory_order_relaxed);
        }
#endif
    } catch (const std::bad_alloc&) {
        return false;
    }
    return true;
}

MultiExecState* allocate_state(Server& server, Client& client, uint32_t owner_io,
                               MultiStateKind kind, uint64_t age_ns = 0) {
    std::shared_ptr<MultiStatePool> pool;
#ifndef TOMO_EXECSETUP_NO_REUSE
    if (kind == MultiStateKind::Execute) {
        auto* session = ensure_multi_session(client);
        if (!session) return nullptr;
        try {
            if (!session->pool) session->pool = std::make_shared<MultiStatePool>();
        } catch (const std::bad_alloc&) { return nullptr; }
        pool = session->pool;
    }
#endif
    auto* state = pool ? std::exchange(pool->idle, nullptr) : nullptr;
    if (state) {
        ++pool->reuses;
        server.note_txn(owner_io, TxnCounter::SetupStateReuses);
    }
    else state = new (std::nothrow) MultiExecState;
    if (!state) return nullptr;
    state->recycling = std::move(pool);
    state->decision.owner = state;
    if (kind == MultiStateKind::Execute) {
        state->decision.age_ns = age_ns ? age_ns : now_ns();
        state->decision.age_io = owner_io;
        state->decision.age_seq = ++server.multi_retry_lane(owner_io).age_seq;
    }
    state->server = &server;
    state->client = &client;
    state->owner_io = owner_io;
    state->retry.owner_io = owner_io;
    state->retry.unit = state;
    state->origin_conn_id = client.id();
    state->watch_generation = client.watch_generation();
    state->kind = kind;
    try {
        state->owner_record_refs.assign(server.nthreads(), MultiOwnerRecordRefs{});
        if (kind == MultiStateKind::Execute) {
            state->shard_slots.assign(server.nshards(), 255);
        } else {
            state->shard_commands.resize(server.nshards());
            state->claims.resize(server.nshards());
            allocate_participant_state(*state, server.nshards());
        }
    } catch (const std::bad_alloc&) {
        delete state;
        return nullptr;
    }
    return state;
}

// WRITE_KEYS IS NOT THE SET OF EXECUTORS THAT INSTALL. It is the prepare-time registry key list,
// and a lowered LMPOP/ZMPOP has none: command_key_args() returns nothing for their numkeys form, so
// classify_multi_command() sends them down the Xshard arm and multi_execute_task() calls
// prepare_write_key() at phase two for a key SELECTED THEN, on whichever shard held a non-empty
// list. Deriving sentinels from write_keys therefore left that executor -- and, for a transaction
// whose only write is such a command, EVERY executor -- with no pin, which the install then
// aborted on. The outer task set is the exact and cheaper predicate: every executor that installs
// anything for this transaction must first have been given one of its shard tasks.
bool multi_state_may_install(const MultiExecState& state) {
    for (const auto& command : state.commands) {
        if (!command_has_owner_work(*command)) continue;
#if TOMO_STRICT_BUILD
        if (!strict_command_writes(*command)) continue;
#endif
        if (command->queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) return true;
    }
    return false;
}

void initialize_multi_owner_record_refs(MultiExecState& state) {
    if (state.kind != MultiStateKind::Execute || !multi_state_may_install(state)) return;
    if (state.record_refs.load(std::memory_order_relaxed) != 0 || state.record_refs_precounted)
        std::abort();

    // Every outer shard task reaches the post-decision completion boundary even when WATCH or
    // EXECABORT skips its commands. Count all such tasks per executor so only its last one releases
    // the sentinel protecting whatever records earlier tasks may have installed.
    uint32_t owners = 0;
    for (int32_t shard : state.shards) {
        const uint32_t tid = state.server->worker_of_shard(shard);
        const uint32_t slot = state.server->executor_slot(tid);
        if (slot >= state.owner_record_refs.size()) std::abort();
        MultiOwnerRecordRefs& progress = state.owner_record_refs[slot];
        if (progress.remaining++) continue;
        if (progress.nodes || progress.completion_sentinel) std::abort();
        progress.nodes = 1;
        progress.completion_sentinel = true;
        owners++;
    }
    if (!owners) std::abort();
    state.record_refs_precounted = true;
    state.record_refs.store(owners, std::memory_order_release);
}

// These helpers were single-caller in execindex. The tracked twin must not
// make GCC outline them in the ordinary body solely because it adds a caller.
__attribute__((always_inline)) inline void complete_multi_owner_record_refs(
    MultiExecState& state, uint32_t owner_thread_id) {
    if (!state.record_refs_precounted) return;
    const uint32_t slot = state.server->executor_slot(owner_thread_id);
    if (slot >= state.owner_record_refs.size()) std::abort();
    MultiOwnerRecordRefs& progress = state.owner_record_refs[slot];
    if (!progress.remaining) std::abort();
    if (--progress.remaining != 0 || !progress.completion_sentinel) return;

    progress.completion_sentinel = false;
    if (!progress.nodes) std::abort();
    if (--progress.nodes == 0 && state.record_refs.fetch_sub(1, std::memory_order_release) == 0)
        std::abort();
}

void clear_unpublished_multi_record_refs(MultiExecState& state) {
    if (!state.record_refs_precounted) return;
    uint32_t owners = 0;
    for (MultiOwnerRecordRefs& progress : state.owner_record_refs) {
        if (!progress.completion_sentinel) continue;
        // The caller proved no task was published, so only the prepare-time sentinel can be present.
        if (progress.nodes != 1) std::abort();
        progress.nodes = 0;
        progress.completion_sentinel = false;
        owners++;
    }
    if (state.record_refs.load(std::memory_order_relaxed) != owners) std::abort();
    state.record_refs.store(0, std::memory_order_relaxed);
    state.record_refs_precounted = false;
}

MultiExecState* prepare_unwatch_state(Server& server, Client& client, uint32_t owner_io,
                                      MultiSession& session, MultiStateKind kind,
                                      MultiFinalReply reply) {
    MultiExecState* state = allocate_state(server, client, owner_io, kind);
    if (!state) return nullptr;
    state->final_reply = reply;
    state->reset_watch = true;
    state->watched = std::move(session.watched);
    for (const MultiWatchedKey& key : state->watched) add_state_shard(*state, key.shard);
    state->watch_pending.store(static_cast<uint32_t>(state->shards.size()),
                               std::memory_order_relaxed);
    state->lists_pending.store(static_cast<uint32_t>(state->shards.size()),
                               std::memory_order_relaxed);
    state->tasks_pending.store(static_cast<uint32_t>(state->shards.size()),
                               std::memory_order_relaxed);
    return state;
}

void set_state_reply(MultiExecState& state, Op& public_op) {
    if (state.final_reply == MultiFinalReply::ExecDiskError) {
        state.server->aof().reply_write_error(public_op, true);
        return;
    }
    if (state.final_reply == MultiFinalReply::ExecOom) {
        reply_err(public_op.sink(), kMultiExecAbortOom);
        return;
    }
    if (state.final_reply == MultiFinalReply::Ok) {
        reply_ok(public_op.sink());
        return;
    }
    if (state.final_reply == MultiFinalReply::ExecAbort) {
        reply_err(public_op.sink(), "EXECABORT Transaction discarded because of previous errors.");
        return;
    }
    if (state.watch_failed.load(std::memory_order_acquire)) {
        reply_null_array(public_op.sink(), public_op.resp3());
        return;
    }
    if (state.decision.aborted.load(std::memory_order_acquire)) {
        reply_err(public_op.sink(),
                  "EXECABORT Transaction discarded because of an execution error.");
        return;
    }
#if TOMO_STRICT_BUILD
    if (!state.strict_single_reply)
#endif
    reply_array_header(public_op.sink(), state.commands.size());
    for (const auto& command : state.commands)
        public_op.reply.append(command->op->reply.data(), command->op->reply.size());
}

void complete_child_zc(Shard& shard, Op& op) {
    if (!op.zc_ptr || op.zc_shard < 0) return;
    op.reply.append(op.zc_ptr, op.zc_len);
    op.reply.append("\r\n", 2);
    shard.store().unborrow(op.zc_ptr);
    op.zc_ptr = nullptr;
    op.zc_len = 0;
    op.zc_shard = -1;
}

bool load_clone(Shard& shard, Slice key, KvObj* visible, KvObj*& clone) {
    clone = nullptr;
    if (!visible) return true;
    ObjectImage image;
    if (!serialize_object(visible, image)) return false;
    return load_object_image(key, image, shard.type_limits(), clone, shard.store()) == SnapshotHookStatus::Ok &&
           clone;
}

// Violations of the install-time ordering invariant asserted in prepare_write_key() below. It is a
// bug counter, not a workload counter: every battery that exercises a transaction behind an
// undecided same-connection unit asserts it is EXACTLY zero, in both atomic modes. Namespace scope
// rather than Shard::Stats because Shard's layout is locked (sizeof(Shard) == 1440) and because a
// counter that is never incremented needs no per-shard line of its own.
// Internal linkage is right for the counter itself -- prepare_write_key() below is its only
// writer, and it lives in this file's anonymous namespace with the rest of the transaction
// helpers. The READER that INFO calls cannot: it is declared in multi.h and defined out beyond
// this anonymous namespace, next to multi_task_owns_epoch().
std::atomic<uint64_t> g_exec_order_late{0};

bool multi_touch_key(MultiExecState& state, Shard& shard, uint64_t hash, Slice key, bool,
                     bool wildcard = false) {
#if TOMO_STRICT_BUILD
    if (!multi_uses_claims(state)) return true;
#else
    if (state.read_only) return true;
#endif
    if (state.decision.aborted.load(std::memory_order_acquire)) return false;
    Server& server = *state.server;
    bool ready = true;
    shard.store().atomic_visit_unit_records(hash, key, wildcard, [&](AtomicEntry& entry) {
        if (multi_state_owns_epoch(state, entry.group_epoch)) return;
        uint64_t epoch =
            entry.group_epoch ? entry.group_epoch->load(std::memory_order_acquire) : entry.epoch;
        if (auto* decision = multi_record_decision(entry)) {
            epoch = decision->epoch.load(std::memory_order_acquire);
            multi_help_child(entry, epoch);
            if (decision->aborted.load(std::memory_order_acquire)) return;
        }
        if (epoch == kAtomicCancelledEpoch ||
            (entry.group_aborted && entry.group_aborted->load(std::memory_order_acquire)))
            return;
        if (!epoch && entry.group && entry.group->kind == Kind::Script) {
            multi_cancel_record(entry);
            epoch = entry.group_epoch->load(std::memory_order_acquire);
            if (epoch == kAtomicCancelledEpoch) return;
        }
        if (!epoch) {
            // Placement forbids every live foreign candidate at execution.
            server.note_txn(server.worker_of_shard(shard.id()), TxnCounter::OrderViolations);
            if (entry.origin_conn_id == state.origin_conn_id)
                g_exec_order_late.fetch_add(1, std::memory_order_relaxed);
            ready = false;
        } else if (
#if TOMO_STRICT_BUILD
                   // A claimed reader chooses the visible prefix after every
                   // claim is held. Decided records above M retain its old
                   // versions; waiting for them would obstruct an unrelated read.
                   !state.strict_reads &&
#endif
                   entry.origin_conn_id != state.origin_conn_id &&
                   epoch > server.atomic_snapshot()) {
            server.note_txn(server.worker_of_shard(shard.id()), TxnCounter::Waits);
            ready = false;
        }
    });
    return ready;
}

enum class TxnBlind : uint8_t { Clear, Completing, Crossing };
TxnBlind txn_blind_scan(Shard& shard, const std::vector<TxnClaim>& claims,
                        const void* own = nullptr) {
    if (!shard.store().atomic_may_have_blind_records()) {
        if (auto* server = shard.server())
            ++exec1s_counters[server->worker_of_shard(shard.id())].blind_clear;
        return TxnBlind::Clear;
    }
    TxnBlind result = TxnBlind::Clear;
    for (const auto& claim : claims)
        shard.store().atomic_visit_unit_records(
            claim.hash, txn_claim_slice(claim), claim.key.empty(), [&](AtomicEntry& entry) {
                if (!entry.group || entry.group == own || entry.group->multi_parent == own ||
                    entry.group->multi_child || entry.group->kind == Kind::Script)
                    return;
                const auto* attempt = entry.group->group_attempt();
                if (attempt && attempt->age_ns) return;  // TO-B unit: arbitrated by claims
                if (entry.group->epoch.load(std::memory_order_acquire) ||
                    entry.group->aborted.load(std::memory_order_acquire))
                    return;
                if (entry.group->pending.load(std::memory_order_acquire))
                    result = TxnBlind::Crossing;
                else if (result == TxnBlind::Clear)
                    result = TxnBlind::Completing;
            });
    return result;
}

enum class MultiPrepareWrite : uint8_t { Ready, Retry, Error };

MultiPrepareWrite prepare_write_key(Server& server, MultiExecState& state, Shard& shard, Slice key,
                                    uint64_t hash, uint32_t owner_thread_id,
                                    const void* watch_token = nullptr,
                                    std::atomic<uint32_t>* watch_refs = nullptr,
                                    bool signal_watch = true,
                                    const Slice* replacing = nullptr,
                                    bool* replacement_installed = nullptr,
                                    bool* replacement_new = nullptr) {
    if (!watch_token) watch_token = &state;
    if (!multi_touch_key(state, shard, hash, key, true)) return MultiPrepareWrite::Retry;
    if (!watch_refs) watch_refs = &state.watch_refs;
    // THE FALSIFIER, and it must read ZERO. It asks EXACTLY the question the dispatch-time park in
    // ExLoop::execute() asks -- does this owner still hold an undecided record belonging to a
    // DIFFERENT logical unit of this connection? -- but asks it one step later, at install time.
    // The park is supposed to foreclose it completely, because only this owner thread may publish
    // into this owner's pending list, so nothing can appear between the dispatch check and these
    // installs. A non-zero reading is therefore not a statistic: it is proof that the park's
    // safety argument is false on this build, and that a transaction could
    // again clone a withdrawable candidate into an acknowledged write.
    //
    // It counts into its OWN counter, deliberately. Sharing atomic_exec_order_holds with the park
    // would make this arm unreadable: the park is non-zero BY DESIGN in exactly the runs that open
    // the window, so a sum can never be checked against zero and the falsifier would be inert --
    // the safety argument would break with no test going red. Split, each counter answers one
    // question: holds > 0 proves the hold fired, late == 0 proves it fired EARLY ENOUGH.
    // Not a Shard::Stats field because Shard's layout is locked at 1440 bytes; a namespace-scope
    // atomic costs nothing here, since the increment is on a path that is never taken.
    //
    // Holding the transaction HERE deadlocked with one connection and no WATCH (0 rounds versus
    // 300 on base): the older group could wait on the transaction's partial installs while the
    // transaction waited on that group. The dispatch-time park is safe because the fragment has
    // installed nothing on this owner, so it cannot give the older group a reason to wait here.
    // The exclusion is BY EPOCH WORD and must cover the transaction's lowered children as well as
    // its own: a cross-shard child installs through the scatter path with its own ScatterState,
    // and counting that would report a violation every time a transaction merely met its own
    // RENAME/LMPOP child.
    if (__builtin_expect(shard.store().atomic_has_records(), false) &&
        shard.store().atomic_has_foreign_unit_undecided(
            state.origin_conn_id, [&state](const void* group_epoch) {
                return multi_state_owns_epoch(state, group_epoch);
            }))
        g_exec_order_late.fetch_add(1, std::memory_order_relaxed);
    if (!shard.watch_txn_write_ready(key, state, hash)) return MultiPrepareWrite::Retry;
    // Placement reserves ordering; actual command effects signal the mutation.
    (void)signal_watch;
    const auto snapshot = shard.store().snapshot_prepare_write(hash, key);
    if (snapshot == FlatStore::SnapshotWriteResult::Pending) return MultiPrepareWrite::Retry;
    if (snapshot == FlatStore::SnapshotWriteResult::Error) return MultiPrepareWrite::Error;
    // The newest parent-owned version is already private to this transaction.
    // Preserve its one committed predecessor instead of cloning the growing
    // value on every command. A child-scatter/foreign version above it requires
    // a fresh parent layer: that child has its own runtime-error decision.
    const bool private_head = shard.store().atomic_reuses_transaction(
        hash, key, &state.decision.epoch, &state.shard_aborted[state.slot(shard.id())]);
    if (private_head) {
        shard.store().atomic_set_read_context(UINT64_MAX, state.origin_conn_id);
        return MultiPrepareWrite::Ready;
    }
    if (!shard.store().atomic_prepare_capacity(1)) return MultiPrepareWrite::Error;

    shard.store().atomic_set_read_context(UINT64_MAX, state.origin_conn_id);
    KvObj* visible = shard.store().find(hash, key);
    KvObj* clone = nullptr;
    bool loaded = true;
    if (replacing) {
        int64_t integer = 0;
        clone = parse_i64(*replacing, integer)
                    ? shard.store().make_set_int(key, integer)
                    : shard.store().make_set_string(key, *replacing);
        loaded = clone != nullptr;
    } else {
        loaded = load_clone(shard, key, visible, clone);
    }
    if (!loaded) {
        shard.store().atomic_clear_read_epoch();
        return MultiPrepareWrite::Error;
    }
    if (!shard.store().atomic_admit(key, clone)) {
        if (clone) kvobj_free(clone);
        shard.store().atomic_clear_read_epoch();
        return MultiPrepareWrite::Error;
    }
    const uint32_t slot = server.executor_slot(owner_thread_id);
    if (slot >= state.owner_record_refs.size()) std::abort();
    MultiOwnerRecordRefs& owner_progress = state.owner_record_refs[slot];
    uint32_t* owner_refs = &owner_progress.nodes;
    void* entry = nullptr;
    if (!shard.store().atomic_prepare_transaction(
            key, hash, state.origin_conn_id, &state.decision.epoch, &state.record_refs,
            &state.shard_aborted[state.slot(shard.id())], owner_refs, entry)) {
        shard.store().atomic_unadmit(clone);
        if (clone) kvobj_free(clone);
        shard.store().atomic_clear_read_epoch();
        return MultiPrepareWrite::Error;
    }
    KvObj* installed = clone;
    shard.store().atomic_install_transaction(hash, key, entry, installed);
    // INVARIANT, not a hope: initialize_multi_owner_record_refs() gave every executor holding an
    // outer task of an installing transaction its sentinel before the first task became visible,
    // and this executor is running one of those tasks. A missing pin here would mean cleanup could
    // release the state's last reference between two of this owner's own installs.
    if (!owner_progress.completion_sentinel || !*owner_refs) std::abort();
    (*owner_refs)++;
    if (replacing) {
        *replacement_installed = true;
        *replacement_new = visible == nullptr;
        server.note_txn(owner_thread_id, TxnCounter::ExecWaveBlindSets);
    }
    // Keep the transaction overlay selected for the handler and later keys in this command.
    shard.store().atomic_set_read_context(UINT64_MAX, state.origin_conn_id);
    return MultiPrepareWrite::Ready;
}

bool command_has_owner_work(const MultiCommand& command) {
    return command.kind != MultiCommandKind::Ping && command.kind != MultiCommandKind::Echo &&
           command.kind != MultiCommandKind::UnwatchReply &&
           command.kind != MultiCommandKind::IoLocal &&
           command.kind != MultiCommandKind::Prebuilt &&
           command.kind != MultiCommandKind::Unsupported;
}

bool prepare_local_write_keys(Server& server, MultiExecState& state, MultiCommand& command,
                              Shard& shard, uint32_t owner_thread_id) {
#if TOMO_STRICT_BUILD
    if (!strict_command_writes(command)) return true;
#else
    if (!(command.queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))) return true;
#endif
    auto prepare = [&](uint32_t arg) {
        const Slice key = command.op->arg(arg);
        const MultiPrepareWrite result = prepare_write_key(
            server, state, shard, key,
            command.key_args.size() == 1 ? command.op->hash : FlatStore::hash_key(key),
            owner_thread_id, nullptr, nullptr, !(command.queued.verb == MultiVerb::V_xreadgroup));
        if (result == MultiPrepareWrite::Error)
            state.decision.aborted.store(true, std::memory_order_release);
        return result == MultiPrepareWrite::Ready;
    };
    // One key needs neither the duplicate-index vector nor its exception
    // cleanup. prepare_write_key performs its full preflight before installing.
    if (command.key_args.size() == 1)
        return command.key_shards.front() != shard.id() || prepare(command.key_args.front());
    std::vector<uint32_t> storage;
    try {
        storage.reserve(command.key_args.size());
    } catch (const std::bad_alloc&) {
        state.decision.aborted.store(true, std::memory_order_release);
        return false;
    }
    for (size_t i = 0; i < command.key_args.size(); i++) {
        if (command.key_shards[i] != shard.id()) continue;
        const uint32_t arg = command.key_args[i];
        bool duplicate = false;
        for (uint32_t prior : storage)
            duplicate |= command.op->arg(prior).key_mem_eq(command.op->arg(arg));
        if (!duplicate) storage.push_back(arg);
    }
    const uint32_t* unique = storage.data();
    const size_t count = storage.size();
    // Multi-key handlers must preflight every key before the first install.
    // For one key, prepare_write_key already performs these checks before its
    // only install, including the ordering falsifiers and snapshot retry.
    for (size_t i = 0; count > 1 && i < count; ++i) {
        const uint32_t arg = unique[i];
        const Slice key = command.op->arg(arg);
        const uint64_t hash = FlatStore::hash_key(key);
        if (!multi_touch_key(state, shard, hash, key, true) ||
            !shard.watch_txn_write_ready(key, state, hash))
            return false;
        const auto snapshot = shard.store().snapshot_prepare_write(hash, key);
        if (snapshot == FlatStore::SnapshotWriteResult::Pending) return false;
        if (snapshot == FlatStore::SnapshotWriteResult::Error) {
            state.decision.aborted.store(true, std::memory_order_release);
            return false;
        }
    }
    for (size_t i = 0; i < count; ++i)
        if (!prepare(unique[i])) return false;
    return true;
}

// Read-only units borrow MGET's registered cut. Write units read newest committed
// under their claims and enforce the publication watermark through rule P.
uint64_t multi_read_cut(const MultiExecState& state) {
#if TOMO_STRICT_BUILD && !defined(TOMO_STRICT3_READ_PUBLICATION_CUT)
    if (state.read_only)
        return order::read_collect ? order::read_collect->cut : state.server->atomic_snapshot();
#endif
    return state.read_only ? state.snapshot : UINT64_MAX;
}

uint64_t multi_tripwire_slot(const Shard& shard, size_t key_index) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(shard.id())) << 32) |
           static_cast<uint32_t>(key_index);
}

void multi_tripwire_fragment_begin(MultiExecState& state, Shard& shard) {
    if (!atomic_tripwire_enabled()) return;
    const uint32_t shard_id = static_cast<uint32_t>(shard.id());
    const uint64_t cut = multi_read_cut(state);
    for (uint32_t command_index : state.shard_commands[state.slot(shard_id)]) {
        MultiCommand& command = *state.commands[command_index];
        if (command.kind != MultiCommandKind::Mget && command.kind != MultiCommandKind::Exists)
            continue;
        for (size_t i = 0; i < command.key_args.size(); i++) {
            if (command.key_shards[i] != shard.id()) continue;
            const Slice key = command.op->arg(command.key_args[i]);
            const uint64_t hash = FlatStore::hash_key(key);
            atomic_tripwire_plain_begin(&state, &command, multi_tripwire_slot(shard, i), hash, cut,
                                        shard.store().atomic_tripwire_ticket(hash, key),
                                        shard.store().atomic_needs_version(hash, key));
        }
    }
}

void multi_tripwire_read_execution(MultiExecState& state, MultiCommand& command, Shard& shard,
                                   size_t key_index, Slice key) {
    if (!atomic_tripwire_enabled()) return;
    const uint64_t hash = FlatStore::hash_key(key);
    atomic_tripwire_plain_execution(
        &state, &command, multi_tripwire_slot(shard, key_index), hash, multi_read_cut(state),
        shard.store().atomic_tripwire_ticket(hash, key),
        shard.store().atomic_needs_version(hash, key), shard.store().atomic_tripwire_plain_path());
}

// Only EXEC's cold path enters these hooks. Accumulate execution slices;
// retries spend their parked interval outside the timer. DEBUG SLEEP is the
// explicit exception: its requested sleep is part of the command's duration.
uint64_t multi_slowlog_start(MultiExecState& state, uint32_t owner) {
    return state.server->live_config_snapshot(owner).slowlog_log_slower_than >= 0 ? now_ns() : 0;
}
void multi_slowlog_part(MultiCommand& command, uint64_t started) {
    if (started && command.kind != MultiCommandKind::DebugSleep)
        command.slow_ns.fetch_add(now_ns() - started, std::memory_order_relaxed);
}
void multi_slowlog_finish(MultiExecState& state, MultiCommand& command, uint32_t owner) {
    command.slow_threshold = state.server->live_config_snapshot(owner).slowlog_log_slower_than;
    if (const uint64_t sleep = command.slow_sleep_started.exchange(0, std::memory_order_acq_rel))
        command.slow_ns.fetch_add(now_ns() - sleep, std::memory_order_relaxed);
}
void multi_slowlog_record(MultiExecState& state, MultiCommand& command, uint32_t owner) {
    if (command.slow_threshold < 0) return;
    const SlowlogArm arm{command.slow_threshold, 0, false};
    // EXEC's histogram is retired separately with its accumulated active slices.
    // This direct recorder only emits the slowlog; its start argument is unused.
    slowlog_record(owner, state.origin_conn_id, *command.op,
                   command.slow_ns.load(std::memory_order_relaxed), state.now_cut_ms, arm, true, 0);
}

__attribute__((always_inline)) inline bool execute_local_command(Server& server,
                                                                 MultiExecState& state,
                                                                 MultiCommand& command,
                                                                 Shard& shard,
                                                                 uint32_t owner_thread_id) {
    if (
#if TOMO_STRICT_BUILD
        !strict_command_writes(command)
#else
        !(command.queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))
#endif
    ) {
        if ((command.queued.verb == MultiVerb::V_scan)) {
            if (!multi_touch_key(state, shard, 0, {}, false, true)) return false;
        } else
            for (size_t i = 0; i < command.key_args.size(); ++i) {
                if (command.key_shards[i] != shard.id()) continue;
                const Slice key = command.op->arg(command.key_args[i]);
                if (!multi_touch_key(state, shard, FlatStore::hash_key(key), key, false))
                    return false;
            }
    }
    if (command.op->spec->flags & CmdFlags::ScriptRoute) {
        WatchMutationScope watch_scope(shard, &state, &state.decision.epoch,
                                       &state.decision.aborted, &state.watch_refs, state.client);
        struct Context {
            Server& server;
            MultiExecState& state;
            MultiCommand& command;
            Shard& shard;
            uint32_t owner;
        } context{server, state, command, shard, owner_thread_id};
        struct BusyCarrier {
            Op* previous;
            explicit BusyCarrier(Op* carrier) : previous(script_busy_carrier(carrier)) {}
            ~BusyCarrier() { script_busy_carrier(previous); }
        } busy_carrier(&state.client->rob().at(state.exec_op_id));
        const bool completed = script_execute_exec(shard, *command.op, &context, [](void* raw) {
            auto& c = *static_cast<Context*>(raw);
            if (!prepare_local_write_keys(c.server, c.state, c.command, c.shard, c.owner))
                return false;
            if (c.command.op->spec->flags & CmdFlags::NotifySelected)
                multi_notify_source(c.shard, *c.command.op, c.command.notify_order_base);
            c.shard.store().atomic_set_read_context(multi_read_cut(c.state),
                                                    c.state.origin_conn_id);
            return true;
        });
        if (completed) complete_child_zc(shard, *command.op);
        shard.store().atomic_clear_read_epoch();
        return completed;
    }
    // Build the final SET candidate before installing any layer. A failed
    // allocation leaves the predecessor intact; never install a tombstone and
    // hope the ordinary handler can allocate its replacement afterwards.
    { // Plain SET prepares its final candidate without cloning the predecessor.
        bool replacing_set = command.op->argc() == 3 && command.op->cmd_name().eq_icase("set");
#ifdef TOMO_EXECWAVE_BLIND_GET
        // Negative-control build only: incorrectly discard SET GET's old-value reply.
        replacing_set |= command.op->argc() == 4 && command.op->cmd_name().eq_icase("set") &&
                         command.op->arg(3).eq_icase("get");
#endif
        if (replacing_set && !shard.store().maxmemory_enabled()) {
            const Slice value = command.op->arg(2);
            bool installed = false, new_key = false;
            const auto prepared = prepare_write_key(server, state, shard, command.op->key(),
                command.op->hash, owner_thread_id, nullptr, nullptr, true,
                &value, &installed, &new_key);
            if (prepared == MultiPrepareWrite::Retry) return false;
            if (prepared == MultiPrepareWrite::Error) {
                state.decision.aborted.store(true, std::memory_order_release);
                return true;
            }
            if (installed) {
                if (command.op->spec->flags & CmdFlags::NotifySelected)
                    multi_notify_source(shard, *command.op, command.notify_order_base);
                WatchMutationScope watch_scope(shard, &state, &state.decision.epoch,
                    &state.decision.aborted, &state.watch_refs, state.client);
                if (new_key) notify_record(shard, *command.op, NOTIFY_NEW, NotifyEventId::New,
                                           command.op->key());
                notify_record(shard, *command.op, NOTIFY_STRING, NotifyEventId::Set,
                              command.op->key());
                reply_ok(command.op->sink());
                shard.store().atomic_clear_read_epoch();
                return true;
            }
            // A parent-private head already avoids cloning. Preserve the existing
            // handler and its in-place/replacement behavior for that case.
        }
    }
    if (!prepare_local_write_keys(server, state, command, shard, owner_thread_id)) return false;
    if (command.op->spec->flags & CmdFlags::NotifySelected)
        multi_notify_source(shard, *command.op, command.notify_order_base);
    shard.store().atomic_set_read_context(multi_read_cut(state), state.origin_conn_id);
    {
        WatchMutationScope watch_scope(shard, &state, &state.decision.epoch,
                                       &state.decision.aborted, &state.watch_refs, state.client);
        if (shard.has_watches())
            watch_execute_handler(shard, *command.op);
        else
            command.op->spec->handler(shard, *command.op);
    }
    complete_child_zc(shard, *command.op);
    shard.store().atomic_clear_read_epoch();
    return true;
}

bool execute_cross_command(Server& server, MultiExecState& state, MultiCommand& command,
                           Shard& shard, uint32_t owner_thread_id, uint32_t stage) {
    // ConfigRoute's keyless handlers run once, on shard 0's owner, between two all-owner
    // joins. In particular CONFIG GET before CONFIG SET must not run at reply retirement.
    // DEBUG SLEEP requests the global pause after the first all-owner join.
    if (command.kind == MultiCommandKind::Admin || command.kind == MultiCommandKind::DebugSleep) {
        if (stage == 0) return true;
        if (command.kind == MultiCommandKind::DebugSleep) {
            const bool starting =
                shard.id() == 0 && command.integer.load(std::memory_order_acquire) >= 0;
            const uint64_t started = starting ? multi_slowlog_start(state, owner_thread_id) : 0;
            const bool done = debug_sleep_exec(server, shard, command.integer, owner_thread_id);
            if (started && command.integer.load(std::memory_order_acquire) < 0)
                command.slow_sleep_started.store(started, std::memory_order_release);
            return done;
        }
        if (shard.id() == 0) {
            Client* previous_client = command_local_client();
            ThreadCtx* previous_thread = command_local_thread();
            command_set_local_context(state.client, &server.thread(owner_thread_id));
            {
                WatchMutationScope watch_scope(shard, &state, &state.decision.epoch,
                                               &state.decision.aborted, &state.watch_refs,
                                               state.client);
                if (shard.has_watches())
                    watch_execute_handler(shard, *command.op);
                else
                    command.op->spec->handler(shard, *command.op);
            }
            command_set_local_context(previous_client, previous_thread);
        }
        return true;
    }
    // All children already name the physical keys implied by preceding swaps.
    // Join all shards here; the map itself changes only at the commit decision.
    if (command.kind == MultiCommandKind::Swapdb) {
        uint8_t first = 0, second = 0;
        multidb_parse_index(command.op->arg(1), server.cfg().databases, first);
        multidb_parse_index(command.op->arg(2), server.cfg().databases, second);
        if (first == second) return true;
        // Capture the key's presence AT this command, including prior private
        // writes. Later commands may delete it or swap it away again. Publish
        // these invalidations only when the whole transaction commits.
        shard.store().atomic_set_read_context(multi_read_cut(state), state.origin_conn_id);
        const bool ok = shard.watch_database_swap(first, second, command.swap_physical[0],
                                                  command.swap_physical[1],
                                                  &state.database_watch[state.slot(shard.id())]);
        shard.store().atomic_clear_read_epoch();
        if (!ok) state.decision.aborted.store(true, std::memory_order_release);
        return true;
    }
    Op& op = *command.op;
    const bool notify = (op.spec->flags & CmdFlags::NotifySelected) != 0 || shard.has_watches();
    WatchMutationScope watch_scope(shard, &state, &state.decision.epoch, &state.decision.aborted,
                                   &state.watch_refs, state.client);
    if (notify) multi_notify_source(shard, op, command.notify_order_base);
    const bool read_kind = command.kind == MultiCommandKind::Mget ||
                           command.kind == MultiCommandKind::Exists ||
                           (command.kind == MultiCommandKind::Msetnx && stage == 0);
    // All touches precede this command's first install on this shard.
    for (size_t i = 0; i < command.key_args.size(); ++i) {
        if (command.key_shards[i] != shard.id()) continue;
        const Slice key = op.arg(command.key_args[i]);
        const uint64_t hash = FlatStore::hash_key(key);
        if (!multi_touch_key(state, shard, hash, key, !read_kind) ||
            (!read_kind && !shard.watch_txn_write_ready(key, state, hash)))
            return false;
    }
    shard.store().atomic_set_read_context(multi_read_cut(state), state.origin_conn_id);
    if (command.kind == MultiCommandKind::Mget) {
        for (size_t i = 0; i < command.key_args.size(); i++) {
            if (command.key_shards[i] != shard.id()) continue;
            const uint32_t arg = command.key_args[i];
            const Slice key = op.arg(arg);
            if (__builtin_expect(atomic_tripwire_enabled(), false))
                multi_tripwire_read_execution(state, command, shard, i, key);
            KvObj* object = notify ? shard.store_find_read<true>(FlatStore::hash_key(key), key)
                                   : shard.store_find_read<false>(FlatStore::hash_key(key), key);
            if (!object || static_cast<Type>(object->type) != Type::String) continue;
            MultiValue& value = command.values[i];
            if (object->is_int()) {
                char text[24];
                const uint32_t n = i64_to_dec(text, object->int_value());
                value.value.assign(text, n);
            } else {
                KvObjRawReadBuffer raw;
                const Slice bytes = kvobj_string_value(object, raw);
                value.value.assign(bytes.p, bytes.n);
            }
            value.present = true;
        }
    } else if (command.kind == MultiCommandKind::Mset ||
               (command.kind == MultiCommandKind::Msetnx && stage == 1)) {
        for (size_t i = 0; i < command.key_args.size(); i++) {
            if (command.key_shards[i] != shard.id()) continue;
            const uint32_t arg = command.key_args[i];
            const Slice key = op.arg(arg);
            const MultiPrepareWrite prepared = prepare_write_key(
                server, state, shard, key, FlatStore::hash_key(key), owner_thread_id);
            if (prepared == MultiPrepareWrite::Retry) {
                shard.store().atomic_clear_read_epoch();
                return false;
            }
            if (prepared == MultiPrepareWrite::Error) {
                state.decision.aborted.store(true, std::memory_order_release);
                break;
            }
            const WorkError stored = store_xstring_selected(
                notify, shard, key, FlatStore::hash_key(key), op.arg(arg + 1));
            if (stored != WorkError::None) {
                state.decision.aborted.store(true, std::memory_order_release);
                break;
            }
            if (notify) notify_record(shard, op, NOTIFY_STRING, NotifyEventId::Set, key);
        }
    } else if (command.kind == MultiCommandKind::Msetnx) {
        for (size_t i = 0; i < command.key_args.size(); i++) {
            if (command.key_shards[i] != shard.id()) continue;
            const uint32_t arg = command.key_args[i];
            const Slice key = op.arg(arg);
            if (notify ? shard.store_find<true>(FlatStore::hash_key(key), key)
                       : shard.store().find(FlatStore::hash_key(key), key))
                command.condition_failed.store(true, std::memory_order_release);
        }
    } else if (command.kind == MultiCommandKind::Del) {
        long long removed = 0;
        for (size_t i = 0; i < command.key_args.size(); i++) {
            if (command.key_shards[i] != shard.id()) continue;
            const uint32_t arg = command.key_args[i];
            const Slice key = op.arg(arg);
            const MultiPrepareWrite prepared = prepare_write_key(
                server, state, shard, key, FlatStore::hash_key(key), owner_thread_id);
            if (prepared == MultiPrepareWrite::Retry) {
                shard.store().atomic_clear_read_epoch();
                return false;
            }
            if (prepared == MultiPrepareWrite::Error) {
                state.decision.aborted.store(true, std::memory_order_release);
                break;
            }
            removed += notify ? shard.store_erase<true>(FlatStore::hash_key(key), key)
                              : shard.store().erase(FlatStore::hash_key(key), key);
        }
        command.integer.fetch_add(removed, std::memory_order_relaxed);
    } else if (command.kind == MultiCommandKind::Exists) {
        LookupNoTouch no_touch(shard.store(), op.cmd_name().eq_icase("exists"));
        long long found = 0;
        for (size_t i = 0; i < command.key_args.size(); i++) {
            if (command.key_shards[i] != shard.id()) continue;
            const uint32_t arg = command.key_args[i];
            const Slice key = op.arg(arg);
            if (__builtin_expect(atomic_tripwire_enabled(), false))
                multi_tripwire_read_execution(state, command, shard, i, key);
            found +=
                (notify ? shard.store_find_read<true>(FlatStore::hash_key(key), key)
                        : shard.store_find_read<false>(FlatStore::hash_key(key), key)) != nullptr;
        }
        command.integer.fetch_add(found, std::memory_order_relaxed);
    }
    shard.store().atomic_clear_read_epoch();
    return true;
}

void assemble_cross_reply(MultiCommand& command) {
    Op& op = *command.op;
    if (command.kind == MultiCommandKind::Mget) {
        reply_array_header(op.sink(), command.values.size());
        for (const MultiValue& value : command.values) {
            if (!value.present)
                reply_null(op.sink(), op.resp3());
            else
                reply_bulk(op.sink(),
                           Slice(value.value.data(), static_cast<uint32_t>(value.value.size())));
        }
    } else if (command.kind == MultiCommandKind::Mset) {
        reply_ok(op.sink());
    } else if (command.kind == MultiCommandKind::Msetnx) {
        reply_int(op.sink(), command.condition_failed.load(std::memory_order_acquire) ? 0 : 1);
    } else if (command.kind == MultiCommandKind::Del || command.kind == MultiCommandKind::Exists) {
        reply_int(op.sink(), command.integer.load(std::memory_order_relaxed));
    } else if (command.kind == MultiCommandKind::Ping) {
        if (op.argc() == 1)
            reply_pong(op.sink());
        else
            reply_bulk(op.sink(), op.arg(1));
    } else if (command.kind == MultiCommandKind::Echo) {
        reply_bulk(op.sink(), op.arg(1));
    } else if (command.kind == MultiCommandKind::UnwatchReply ||
               command.kind == MultiCommandKind::DebugSleep) {
        reply_ok(op.sink());
    } else {
        reply_err(op.sink(), "ERR command is not supported by MULTI execution");
    }
}

// C1 only schedules owner-local continuations. X1–X5 participant hints remain intact.
void multi_local_runnable(MultiExecState& state, int32_t current,
                          const MultiRetryPromoter* promoter) {
    if (!promoter) return;
    for (int32_t sid : state.shards)
        if (sid != current)
            promoter->promote(promoter->context, state.owner_retries[state.slot(sid)]);
}

template <int Arrival = -1>
__attribute__((always_inline)) inline bool /* TOMO_TOOL_BIND execute_watch_phase */
execute_watch_phase(MultiExecState& state, Shard& shard,
                    const MultiRetryPromoter* promoter = nullptr,
                    ExecPollWait* diagnostic_wait = nullptr) {
    // Production uses explicit template arguments; only internal fixture callers
    // need to resolve the immutable boot mode here.
    if constexpr (Arrival == -1) {
#ifdef TOMO_EXECONEWAVE_RESTORE_ARRIVAL
        return execute_watch_phase<true>(state, shard, promoter, diagnostic_wait);
#else
        if (state.server->thread_mode() == ThreadMode::Fused)
            return execute_watch_phase<false>(state, shard, promoter, diagnostic_wait);
        return execute_watch_phase<true>(state, shard, promoter, diagnostic_wait);
#endif
    }
    const auto waiting = [&](ExecPollWait reason) {
        if (diagnostic_wait) *diagnostic_wait = reason;
        return false;
    };
    if (state.watch_shard_done[state.slot(static_cast<uint32_t>(shard.id()))]) return true;
    if (state.kind == MultiStateKind::Execute &&
#if TOMO_STRICT_BUILD
        multi_uses_claims(state) &&
#else
        !state.read_only &&
#endif
        state.final_reply != MultiFinalReply::ExecAbort &&
        !state.decision.aborted.load(std::memory_order_acquire)) {
        uint8_t& noted = state.execution_noted[state.slot(shard.id())];
        if constexpr (Arrival) {
            if (!TOMO_EXECONEWAVE_TEST(5)) {
                if (state.shards.size() != 1 && !(noted & 4u)) {
                    // No shard holds anything until every participant has passed
                    // program order and its blind-candidate arrival scan.
                    if (txn_blind_scan(shard, state.claims[state.slot(shard.id())], &state) !=
                        TxnBlind::Clear)
                        return waiting(ExecPollWait::OlderUnit);
                    noted |= 4u;
                    const bool arrived = state.watch_arrived.fetch_add(1, std::memory_order_acq_rel) + 1 ==
                        state.shards.size();
                    if (arrived)
                        multi_local_runnable(state, shard.id(), promoter);
                    multi_ring_participants(state, state.server->worker_of_shard(shard.id()), arrived);
                }
                if (state.shards.size() != 1 &&
                    state.watch_arrived.load(std::memory_order_acquire) != state.shards.size()) {
                    return waiting(ExecPollWait::Arrival);
                }
            }
        }
        if (state.debug_place_deadline && shard.id() != state.shards.front() &&
            now_ns() < state.debug_place_deadline)
            return waiting(ExecPollWait::Delay);
        auto blind = TOMO_EXECONEWAVE_TEST(3) ? TxnBlind::Clear :
            txn_blind_scan(shard, state.claims[state.slot(shard.id())], &state);
        if (TOMO_EXECONEWAVE_TEST(2) && blind == TxnBlind::Crossing) blind = TxnBlind::Completing;
        if (blind == TxnBlind::Completing) return waiting(ExecPollWait::OlderUnit);
        if (blind == TxnBlind::Crossing) {
            TxnPhase placing = TxnPhase::Placing;
            if (state.decision.phase.compare_exchange_strong(placing, TxnPhase::Wounded,
                                                             std::memory_order_acq_rel)) {
                if (!Arrival && state.shards.size() > 1)
                    state.server->note_exec_onewave(state.server->worker_of_shard(shard.id()),
                                                    Server::ExecOnewaveCounter::BlindRestarts);
                state.backoff.store(true, std::memory_order_relaxed);
                multi_cancel_decision(state.decision, shard.id(), TxnCounter::BlindRestarts);
            }
        } else {
            Shard::WatchReservation claim{&state,
                                          &state.decision.epoch,
                                          &state.decision.aborted,
                                          &state.watch_refs,
                                          state.client,
                                          state.watch_generation,
                                          false,
                                          true};
            claim.unit_kind = 1;
            if (!shard.watch_place_unit(state.claims[state.slot(shard.id())], claim, promoter))
                return waiting(ExecPollWait::OlderUnit);
#if TOMO_STRICT_BUILD
            if (state.strict_reads && !state.strict_reads[state.slot(shard.id())].expiry_hold) {
                // F4: pin expiry/eviction for the claimed keys only; a whole-owner
                // claim (broad reader) pins the shard.
                strict_expiry_pin_claims(state, shard, true);
                state.strict_reads[state.slot(shard.id())].expiry_hold = true;
                // Freeze this owner's dependencies before the last placer
                // chooses the common cut. Ordinary D1 writers may otherwise
                // pass a placed-but-not-started read participant.
                noted |= 8u;
            }
#endif
            noted |= 16u;  // placed, including a subsequent WATCH validation wait
        }
    }
    if (state.kind == MultiStateKind::WatchAdd) {
        for (const MultiWatchedKey& watched : state.watched) {
            if (watched.shard != shard.id()) continue;
            const Slice key(watched.key.data(), static_cast<uint32_t>(watched.key.size()),
                            watched.ns);
            if (!shard.watch_add(key, state.client, state.watch_generation, watched.db)) {
                shard.note_txn_boundary(Shard::TxnWatchNote);
                return waiting(ExecPollWait::Watch);
            }
        }
    } else if (state.kind == MultiStateKind::Execute &&
               !state.decision.aborted.load(std::memory_order_acquire)) {
        for (const MultiWatchedKey& watched : state.watched) {
            if (watched.shard != shard.id()) continue;
            // Inactive namespace aliases detect a later SWAPDB, but do not reserve
            // another logical database or observe its deadline during EXEC.
            if ((*state.database_map)[watched.db] != watched.ns) continue;
            const Slice key(watched.key.data(), static_cast<uint32_t>(watched.key.size()),
                            watched.ns);
            if (!shard.watch_validate_and_reserve(
                    key, state.client, state.watch_generation, &state, &state.decision.epoch,
                    &state.decision.aborted, &state.watch_refs, state_writes_key(state, watched),
                    &state, !state.read_only))
                return waiting(ExecPollWait::Watch);
        }
        if (state.client->watch_dirty()
#if TOMO_STRICT_BUILD
            && !state.strict_single_reply
#endif
        ) {
#if TOMO_STRICT_BUILD && !defined(TOMO_STRICT3_WATCH_NO_X)
            state.client->rob().at(state.exec_op_id).ord_record_x(state.server->atomic_commit_drawn());
#endif
            state.watch_failed.store(true, std::memory_order_release);
            state.decision.aborted.store(true, std::memory_order_release);
        }
    } else if (state.kind != MultiStateKind::Execute) {
        for (const MultiWatchedKey& watched : state.watched) {
            if (watched.shard != shard.id()) continue;
            // A prior atomic writer may have completed its owner pass while its global decision is
            // still unpublished.  Keep UNWATCH/DISCARD/close behind that decision so removing the
            // last watcher also releases the reservation's state-lifetime pin.
            if (!shard.watch_write_ready(Slice(
                    watched.key.data(), static_cast<uint32_t>(watched.key.size()), watched.ns))) {
                shard.note_txn_boundary(Shard::TxnWatchNote);
                return waiting(ExecPollWait::Watch);
            }
            shard.watch_remove(
                Slice(watched.key.data(), static_cast<uint32_t>(watched.key.size()), watched.ns),
                state.client, state.watch_generation);
        }
    }
    if (state.kind != MultiStateKind::Execute) shard.clear_txn_boundary_notes(Shard::TxnWatchNote);
#if TOMO_STRICT_BUILD
    if (strict_read_fallback(state) && !state.decision.aborted.load(std::memory_order_acquire))
        for (const auto& claim : state.claims[state.slot(shard.id())])
            if (!multi_touch_key(state, shard, claim.hash, txn_claim_slice(claim), false,
                                 claim.key.empty())) return waiting(ExecPollWait::Dependency);
#endif
    state.watch_shard_done[state.slot(static_cast<uint32_t>(shard.id()))] = 1;
    if (state.watch_pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
#if TOMO_STRICT_BUILD
        if (strict_read_fallback(state)) {
            // All claims now exist: this is the fallback read's single instant.
            const auto instant = strict_claim_instant(*state.server, [&] {
                auto now = order::read_wall_ms();
                for (int32_t sid : state.shards)
                    now = std::max(now, state.server->shard(sid).store().strict_expired_through());
                return now;
            });
            state.strict_claim_cut = instant.first;
            state.now_cut_ms = instant.second;
            for (const auto& command : state.commands)
                if (command->scatter) {
                    command->scatter->snapshot = state.strict_claim_cut;
                    command->scatter->now_cut_ms = state.now_cut_ms;
                }
        }
        // STRICT11INFO: every claim is placed; new atomic groups may be admitted again (they meet
        // the claims). This owner thread rings the IOs parked behind the census barrier.
        if (state.census_barrier.exchange(false, std::memory_order_acq_rel))
            state.server->census_barrier_lower(state.server->worker_of_shard(shard.id()), true);
#endif
        if (state.kind == MultiStateKind::Execute &&
            state.final_reply != MultiFinalReply::ExecAbort) {
            // Even a placement error must close the phase: a concurrent wound
            // takes precedence over its terminal abort and requires a retry.
            TxnPhase placing = TxnPhase::Placing;
            if (state.decision.phase.compare_exchange_strong(placing, TxnPhase::Executing,
                                                             std::memory_order_acq_rel)) {
                if (!state.decision.aborted.load(std::memory_order_acquire))
                    state.server->note_txn(
                        state.server->worker_of_shard(shard.id()),
                        state.read_only ? TxnCounter::Readonly : TxnCounter::Executed);
            } else if (!TOMO_EXECONEWAVE_TEST(6)) {
                // Finish an observed wound before the finalizer can mistake
                // it for a terminal execution error at undecided epoch zero.
                uint64_t zero = 0;
                state.decision.epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch,
                                                             std::memory_order_acq_rel);
                state.decision.aborted.store(true, std::memory_order_release);
            }
        }
        state.watch_phase_done.store(true, std::memory_order_release);
        multi_ring_participants(state, state.server->worker_of_shard(shard.id()), true,
                                MultiWaveBell::Placement);
        multi_local_runnable(state, shard.id(), promoter);
    }
    return true;
}

__attribute__((always_inline)) inline void finalize_reservations(
    MultiExecState& state, Shard& shard, const MultiRetryPromoter* promoter = nullptr) {
    if (state.final_shard_done[state.slot(static_cast<uint32_t>(shard.id()))]) return;
#if TOMO_STRICT_BUILD
    if (state.strict_reads && state.strict_reads[state.slot(shard.id())].expiry_hold) {
        state.strict_reads[state.slot(shard.id())].expiry_hold = false;
        strict_expiry_pin_claims(state, shard, false);
    }
#endif
    if (state.place_blockers) state.place_blockers[state.slot(shard.id())].clear();
    // A claim-skipped serve needs another owner sweep after either decision.
    // The periodic blocking beat alone does not revisit clean registries.
    if (shard.has_blocking_waiters()) shard.set_blocking_dirty();
    state.shard_aborted[state.slot(shard.id())].store(
        state.decision.aborted.load(std::memory_order_acquire), std::memory_order_release);
    const uint32_t intents = shard.store().atomic_unit_unpin(&state);
    state.server->note_txn(state.server->worker_of_shard(shard.id()), TxnCounter::IntentsLive,
                           uint64_t{0} - intents);
    shard.watch_finish_unit(state.claims[state.slot(shard.id())], &state, promoter);
    if (!state.database_watch.empty()) {
        auto& targets = state.database_watch[state.slot(shard.id())];
        const bool committed = !state.decision.aborted.load(std::memory_order_acquire);
        for (auto [client, generation] : targets) {
            if (committed && client->watch_generation() == generation) client->set_watch_dirty();
            client->watch_unref();
        }
        targets.clear();
    }
    for (const MultiWatchedKey& watched : state.watched) {
        if (watched.shard != shard.id()) continue;
        const Slice key(watched.key.data(), static_cast<uint32_t>(watched.key.size()), watched.ns);
        if (!watched.claim_finalizes) shard.watch_write_ready(key, nullptr);
        // Cancellation discards only an attempt. Keep the original watch entry
        // and deadline so a write between attempts still gives EXEC's legal null.
        if (!state.doomed && state.kind == MultiStateKind::Execute)
            shard.watch_remove(key, state.client, state.watch_generation);
    }
    for (const MultiWriteKey& write : state.write_keys) {
        if (write.shard != shard.id() || write.claim_finalizes) continue;
        shard.watch_write_ready(
            Slice(write.key.data(), static_cast<uint32_t>(write.key.size()), write.ns), nullptr);
    }
    state.final_shard_done[state.slot(static_cast<uint32_t>(shard.id()))] = 1;
}

__attribute__((always_inline)) inline bool finish_command(MultiExecState& state,
                                                          MultiCommand& command, uint32_t stage,
                                                          uint32_t owner_thread_id) {
    if (command.pending.fetch_sub(1, std::memory_order_acq_rel) != 1) return false;
    if (stage == 0 &&
        (command.kind == MultiCommandKind::Admin || command.kind == MultiCommandKind::DebugSleep)) {
        command.pending.store(static_cast<uint32_t>(command.participants.size()),
                              std::memory_order_relaxed);
        command.stage.store(1, std::memory_order_release);
        return true;
    }
    if (command.kind == MultiCommandKind::Msetnx && stage == 0 &&
        !command.condition_failed.load(std::memory_order_acquire)) {
        command.pending.store(static_cast<uint32_t>(command.participants.size()),
                              std::memory_order_relaxed);
        command.stage.store(1, std::memory_order_release);
        return true;
    }
    if (command.kind != MultiCommandKind::Local && command.kind != MultiCommandKind::Scan &&
        command.kind != MultiCommandKind::IoLocal && command.kind != MultiCommandKind::Admin &&
        command.kind != MultiCommandKind::Swapdb && command.kind != MultiCommandKind::Prebuilt)
        assemble_cross_reply(command);
    if (command.kind != MultiCommandKind::IoLocal)
        multi_slowlog_finish(state, command, owner_thread_id);
    command.finished.store(true, std::memory_order_release);
    return true;
}

// The tracked instantiation retains active-slice nesting. The ordinary EXEC
// body has no timing object, TLS stack update, clock call or per-child test.
struct MultiLatencyOff {
    MultiLatencyOff(uint32_t, const Op*) {}
    void finish() {}
};
template <bool Tracked>
using MultiLatencyPart = std::conditional_t<Tracked, LatencyTrackingPart, MultiLatencyOff>;

template <bool Tracked>
void assemble_ownerless_replies(MultiExecState& state, uint32_t owner_thread_id) {
    for (const auto& command : state.commands) {
        if (command_has_owner_work(*command) || command->kind == MultiCommandKind::IoLocal ||
            command->kind == MultiCommandKind::Prebuilt)
            continue;
        MultiLatencyPart<Tracked> latency(owner_thread_id, command->op.get());
        const uint64_t started = multi_slowlog_start(state, owner_thread_id);
        assemble_cross_reply(*command);
        multi_slowlog_part(*command, started);
        multi_slowlog_finish(state, *command, owner_thread_id);
    }
}

// INFO's bare physical census cannot see transaction-private inserts/deletes or TTL changes.
// Use the same physical/side-key split as DBSIZE, resolving pending images at EXEC's read cut.
// Stable expired physical keys remain counted, as Redis INFO does; this walk never reaps them.
__attribute__((noinline)) void multi_collect_database_stats(MultiExecState& state,
                                                            MultiCommand& command, Shard& shard) {
    auto& group = *group_for(*command.scatter, shard.id());
    try {
        if (!group.aux) group.aux = new GroupAux;
        if (!group.aux->database_stats)
            group.aux->database_stats = std::make_unique<DatabaseStatsTable>();
    } catch (const std::bad_alloc&) {
        group.error = WorkError::Oom;
        return;
    }
    multi_database_stats(shard, *group.aux->database_stats,
#if TOMO_STRICT_BUILD
                         multi_read_cut(state),
#else
                         command.scatter->snapshot,
#endif
                         state.origin_conn_id);
}

// A transaction is one commit ticket but not one runtime-error bit. Each xshard child keeps its
// own abort word so a normal command failure can hide that child's partially installed candidates
// while the other queued commands still commit, as Redis EXEC semantics require. The Server helper
// calls the commit arm before its safe watermark publication, so no reader can observe only a
// subset of these epoch stores.
void publish_multi_child_epochs(MultiExecState& state, uint64_t ticket) {
    for (const auto& command : state.commands)
        if (command->scatter) command->scatter->epoch.store(ticket, std::memory_order_release);
}

void abort_multi_children(MultiExecState& state) {
    // EXECABORT also decides the parent's WATCH reservations. Without this
    // publication a queue-time error leaves epoch=0/aborted=false forever.
    state.decision.aborted.store(true, std::memory_order_release);
    for (const auto& command : state.commands)
        if (command->scatter) command->scatter->aborted.store(true, std::memory_order_release);
}

}  // namespace

bool multi_pause_writes(const Client& client) {
    const auto* session = client.multi_session();
    if (!session || !session->active) return false;
    for (const auto& command : session->queue) {
        Op op;
        op.spec = command.spec;
        for (const auto& arg : command.argv)
            if (!op.push_arg(Slice(arg.data(), arg.size()))) return true;
        if (command_pause_write(op)) return true;
    }
    return false;
}

bool multi_queueing(const Client& client) {
    return client.multi_session() && client.multi_session()->active;
}

#ifdef TOMO_EXEC1S_WB
// The current Op has no free flag bit. An IO-private ROB generation interval
// proves block membership without changing any footprint or resetting plain Ops.
// The unchanged EXEC barrier prevents a second block sharing this interval.
bool multi_wb_prefix_hold(Client& client) {
    auto* session = client.multi_session();
    if (!session || session->active || session->wb_exec_id == UINT64_MAX) return false;
    auto& rob = client.rob();
    const auto head = rob.flush_id(), exec = session->wb_exec_id;
    if (head < session->wb_block_start || exec < head || exec >= rob.dispatch_id()) return false;
    for (auto id = head; id < exec; ++id)
        if (rob.at(id).state.load(std::memory_order_acquire) != OpState::Done) return false;
    // Do not read executor-written fields before Done. has_multi_state is
    // captured by IO before dispatch and stays stable through retirement.
    auto& op = rob.at(exec);
    if (!op.has_multi_state() || op.state.load(std::memory_order_acquire) == OpState::Done)
        return false;
    ++exec1s_counters[client.ifid_thread()].wb_exec_holds;
    return true;
}
#endif

// Only local transaction work whose cleanup needs no owner is done here. WATCH outside MULTI and
// watched DISCARD/UNWATCH/RESET/EXEC must stay outside a running activation (answered BUSY).
// Redis processCommand order during a busy script: no-multi refusal, then BUSY for commands
// without ALLOW_BUSY (rejectCommand aborts an EXEC with that reason, execCommandAbort), then
// queueing. So inside MULTI the ALLOW_BUSY commands are QUEUED (SHUTDOWN: "not allowed inside
// a transaction"), WATCH answers its own error, and each such reply keeps the queue contiguous.
MultiBusy multi_busy_local(Server& server, Client& client, Op& op, uint32_t io, bool allow_busy,
                           const char* busy_reason) {
    auto* session = client.multi_session();
    if (session && session->pending) return MultiBusy::Busy;
    const bool queueing = session && session->active;
    const bool watched = session && !session->watched.empty();
    const MultiVerb verb = multi_verb(op.spec);
    const auto id = client.rob().dispatch_id();
    auto local = [&] {
        if (queueing && id != session->next_queue_op_id) session->queue_error = true;
        MultiExecState* dispatch = nullptr;
        const auto action = multi_handle_io(server, client, op, io, dispatch);
        if ((action != MultiIoAction::LocalDone && action != MultiIoAction::LocalRejected) ||
            dispatch)
            std::abort();
        if (queueing) session->next_queue_op_id = id + 1;
        return MultiBusy::Done;
    };
    if (verb == MultiVerb::V_multi || verb == MultiVerb::V_discard || verb == MultiVerb::V_unwatch) {
        // MULTI only opens local queue state. An active UNWATCH is queued locally;
        // an inactive UNWATCH or DISCARD with watches requires owner cleanup.
        if (watched && verb != MultiVerb::V_multi && !(verb == MultiVerb::V_unwatch && queueing))
            return MultiBusy::Busy;
        return local();
    }
    if (verb == MultiVerb::V_exec) {
        // discardTransaction also unwatches; with watched keys that needs the owners.
        if (watched) return MultiBusy::Busy;
        if (session) {
            session->active = false;
            session->queue_error = false;
            session->clear_queue();
        }
        client.next_watch_generation();
        client.clear_watch_dirty();
        char text[256];
        std::snprintf(text, sizeof(text), "EXECABORT Transaction discarded because of: %s",
                      busy_reason);
        reply_err(op.sink(), text);
        return MultiBusy::Done;
    }
    if (!queueing) return MultiBusy::Pass;
    if (verb == MultiVerb::V_watch || allow_busy) return local();
    return MultiBusy::Pass;
}

void multi_mark_queue_error(Client& client) {
    MultiSession* session = client.multi_session();
    if (session && session->active) session->queue_error = true;
}

namespace {
// MAXMEMORY ADMISSION OF A TRANSACTION, AS REDIS processCommand DOES IT.
// Redis refuses a deny-oom command with shared.oomerr when performEvictions() cannot bring used
// memory under maxmemory: inside MULTI at queue time (rejectCommand flags the transaction, so EXEC
// answers EXECABORT ... previous errors), and EXEC itself when a queued command is deny-oom
// (execCommandAbort). TomoKV admits writes per shard (maxmemory / shards): an owner refuses a new
// key once its shard cannot take one more key's slot (budget_admit, make_room_for). The IO asks
// the same question of each shard's published statistics. An evicting policy is assumed to make
// room, as the owner will when the command runs, unless even an empty shard is too small.
bool multi_shard_full(Server& server, const LiveConfigSnapshot& config, uint32_t sid) {
    constexpr uint64_t slot = FlatStore::kSlotOverheadPerKey;
    const uint64_t limit = config.maxmemory / server.nshards();
    if (config.policy != MaxmemoryPolicy::NoEviction) return slot > limit;
    const Shard& shard = server.shard(static_cast<int32_t>(sid));
    const uint64_t keys = shard.published_size();
    return shard.published_obj_bytes() + (keys + 1) * slot > limit;
}

bool multi_any_shard_full(Server& server, const LiveConfigSnapshot& config) {
    for (uint32_t sid = 0; sid < server.nshards(); ++sid)
        if (multi_shard_full(server, config, sid)) return true;
    return false;
}

// `stamped` carries the queued command's argv with its database namespaces. A keyless deny-oom
// command (FUNCTION LOAD, SUBSCRIBE, a zero-key script) and a command whose database is not known
// before EXEC (after a queued SWAPDB) are refused when any shard is full.
[[gnu::cold, gnu::noinline]] bool multi_command_oom(Server& server,
                                                    const LiveConfigSnapshot& config,
                                                    const MultiQueuedCommand& queued, Op& stamped,
                                                    bool db_known) {
    if (!db_known) return multi_any_shard_full(server, config);
    std::vector<uint32_t> args;
    command_key_args(queued, args);
    if (args.empty()) return multi_any_shard_full(server, config);
    for (uint32_t arg : args)
        if (multi_shard_full(server, config,
                             server.router().shard_of(FlatStore::hash_key(stamped.arg(arg)))))
            return true;
    return false;
}

// Queue time. `op` is the live frame, already stamped with the connection's database.
bool multi_queue_oom(Server& server, Client& client, MultiSession& session, Op& op,
                     const MultiQueuedCommand& queued, uint32_t io) {
    if (__builtin_expect(!server.maxmemory_configured(), true)) return false;
    const LiveConfigSnapshot config = server.live_config_snapshot(io);
    if (!config.maxmemory || !command_metadata_deny_oom(op)) return false;
    if (session.queued_db < 0 || static_cast<uint8_t>(session.queued_db) == client.session().db_index)
        return multi_command_oom(server, config, queued, op, session.queued_db != -2);
    // A queued SELECT moved this command to another database: stamp a copy for it.
    Op probe;
    probe.spec = queued.spec;
    for (uint32_t i = 0; i < op.argc(); ++i)
        if (!probe.push_arg(op.arg(i))) return multi_any_shard_full(server, config);
    if constexpr (!kSingleDatabase)
        multidb_stamp(server, probe, static_cast<uint8_t>(session.queued_db));
    return multi_command_oom(server, config, queued, probe, true);
}

// EXEC: Redis refuses EXEC when any queued command is deny-oom and memory is still over the
// limit. Replays the queue's SELECTs as prepare_commands does.
[[gnu::cold, gnu::noinline]] bool multi_exec_oom_slow(Server& server, Client& client,
                                                      const MultiSession& session,
                                                      const LiveConfigSnapshot& config) {
    uint8_t db = client.session().db_index;
    bool db_known = true;
    for (const MultiQueuedCommand& queued : session.queue) {
        if (queued.verb == MultiVerb::V_select && queued.argv.size() > 1) {
            uint8_t selected = db;
            if (multidb_parse_index(Slice(queued.argv[1].data(), queued.argv[1].size()),
                                    server.cfg().databases, selected))
                db = selected;
            continue;
        }
        if (queued.verb == MultiVerb::V_swapdb) {
            db_known = false;
            continue;
        }
        Op probe;
        probe.spec = queued.spec;
        bool copied = true;
        for (const auto& arg : queued.argv)
            copied &= probe.push_arg(Slice(arg.data(), static_cast<uint32_t>(arg.size())));
        if (!copied) return multi_any_shard_full(server, config);
        if (!command_metadata_deny_oom(probe)) continue;
        if constexpr (!kSingleDatabase) multidb_stamp(server, probe, db);
        if (multi_command_oom(server, config, queued, probe, db_known)) return true;
    }
    return false;
}

bool multi_exec_oom(Server& server, Client& client, const MultiSession& session, uint32_t io) {
    if (session.queue.empty() || __builtin_expect(!server.maxmemory_configured(), true))
        return false;
    const LiveConfigSnapshot config = server.live_config_snapshot(io);
    return config.maxmemory && multi_exec_oom_slow(server, client, session, config);
}
}  // namespace

MultiIoAction multi_handle_io(Server& server, Client& client, Op& op, uint32_t owner_io,
                              MultiExecState*& dispatch) {
    dispatch = nullptr;
    MultiSession* session = client.multi_session();
    if (session && session->pending) {
        dispatch = session->pending;
        return MultiIoAction::Dispatch;
    }

    if ((multi_verb(op.spec) == MultiVerb::V_multi)) {
        session = ensure_multi_session(client);
        if (!session) {
            reply_err(op.sink(), "ERR out of memory");
        } else if (session->active) {
            reply_err(op.sink(), "ERR MULTI calls can not be nested");
        } else {
            session->active = true;
            session->queue_error = false;
            session->queued_db = -1;
            session->next_queue_op_id = client.rob().dispatch_id() + 1;
#ifdef TOMO_EXEC1S_WB
            session->wb_block_start = client.rob().dispatch_id();
            session->wb_exec_id = UINT64_MAX;
#endif
            session->clear_queue();
            reply_ok(op.sink());
        }
        return MultiIoAction::LocalDone;
    }

    if ((multi_verb(op.spec) == MultiVerb::V_watch)) {
        session = ensure_multi_session(client);
        if (!session) {
            reply_err(op.sink(), "ERR out of memory");
            return MultiIoAction::LocalDone;
        }
        if (session->active) {
            reply_err(op.sink(), "ERR WATCH inside MULTI is not allowed");
            return MultiIoAction::LocalDone;
        }
        if (session->watched.empty()) {
            client.next_watch_generation();
            client.clear_watch_dirty();
        }
        MultiExecState* state = allocate_state(server, client, owner_io, MultiStateKind::WatchAdd);
        if (!state) {
            reply_err(op.sink(), "ERR out of memory");
            return MultiIoAction::LocalDone;
        }
        state->final_reply = MultiFinalReply::Ok;
        const size_t watched_before = session->watched.size();
        try {
            for (uint32_t i = 1; i < op.argc(); i++) {
                const std::string key(op.arg(i).p, op.arg(i).n);
                bool duplicate = false;
                for (const MultiWatchedKey& prior : session->watched)
                    duplicate |= prior.db == op.db && prior.key == key;
                if (duplicate) continue;
                // WATCH is cold. Register one owner-local alias in each namespace so
                // SWAPDB can inspect only local keys, without foreign store reads or
                // invalidating an absent key merely because its DB was swapped.
                for (uint32_t ns = 0; ns < server.cfg().databases; ++ns) {
                    const uint64_t hash = FlatStore::hash_key(Slice(key.data(), key.size(), ns));
                    MultiWatchedKey watched{key, hash, server.router().shard_of(hash),
                                            static_cast<uint8_t>(ns), op.db};
                    session->watched.push_back(watched);
                    state->watched.push_back(std::move(watched));
                }
            }
            for (const MultiWatchedKey& key : state->watched) add_state_shard(*state, key.shard);
        } catch (const std::bad_alloc&) {
            session->watched.resize(watched_before);
            destroy_multi_state(state);
            reply_err(op.sink(), "ERR out of memory");
            return MultiIoAction::LocalDone;
        }
        if (state->shards.empty()) {
            delete state;
            reply_ok(op.sink());
            return MultiIoAction::LocalDone;
        }
        state->watch_pending.store(static_cast<uint32_t>(state->shards.size()),
                                   std::memory_order_relaxed);
        state->lists_pending.store(static_cast<uint32_t>(state->shards.size()),
                                   std::memory_order_relaxed);
        state->tasks_pending.store(static_cast<uint32_t>(state->shards.size()),
                                   std::memory_order_relaxed);
        session->pending = state;
        dispatch = state;
        return MultiIoAction::Dispatch;
    }

    if ((multi_verb(op.spec) == MultiVerb::V_unwatch) && (!session || !session->active)) {
        if (!session || session->watched.empty()) {
            client.next_watch_generation();
            client.clear_watch_dirty();
            reply_ok(op.sink());
            return MultiIoAction::LocalDone;
        }
        MultiExecState* state = prepare_unwatch_state(server, client, owner_io, *session,
                                                      MultiStateKind::Unwatch, MultiFinalReply::Ok);
        if (!state) {
            reply_err(op.sink(), "ERR out of memory");
            return MultiIoAction::LocalDone;
        }
        session->pending = state;
        dispatch = state;
        return MultiIoAction::Dispatch;
    }

    if ((multi_verb(op.spec) == MultiVerb::V_discard)) {
        if (!session || !session->active) {
            reply_err(op.sink(), "ERR DISCARD without MULTI");
            return MultiIoAction::LocalDone;
        }
        session->active = false;
        session->queue_error = false;
        session->clear_queue();
        if (session->watched.empty()) {
            client.next_watch_generation();
            client.clear_watch_dirty();
            reply_ok(op.sink());
            return MultiIoAction::LocalDone;
        }
        MultiExecState* state = prepare_unwatch_state(server, client, owner_io, *session,
                                                      MultiStateKind::Unwatch, MultiFinalReply::Ok);
        if (!state) {
            reply_err(op.sink(), "ERR out of memory");
            return MultiIoAction::LocalDone;
        }
        session->pending = state;
        dispatch = state;
        return MultiIoAction::Dispatch;
    }

    if ((multi_verb(op.spec) == MultiVerb::V_exec)) {
#ifdef TOMO_EXEC1S_WB
        if (session && session->active) session->wb_exec_id = client.rob().dispatch_id();
#endif
        if (!session || !session->active) {
            reply_err(op.sink(), "ERR EXEC without MULTI");
            return MultiIoAction::LocalDone;
        }
        // Redis checks maxmemory before the disk error: rejectCommand(EXEC) -> execCommandAbort,
        // whose discardTransaction also unwatches.
        if (__builtin_expect(multi_exec_oom(server, client, *session, owner_io), false)) {
            MultiExecState* cleanup = nullptr;
            if (!session->watched.empty()) {
                cleanup = prepare_unwatch_state(server, client, owner_io, *session,
                                                MultiStateKind::Unwatch, MultiFinalReply::ExecOom);
                if (!cleanup) {
                    reply_err(op.sink(), "ERR out of memory");
                    return MultiIoAction::LocalDone;
                }
            }
            session->active = session->queue_error = false;
            session->clear_queue();
            if (cleanup) {
                session->pending = dispatch = cleanup;
                return MultiIoAction::Dispatch;
            }
            client.next_watch_generation();
            client.clear_watch_dirty();
            reply_err(op.sink(), kMultiExecAbortOom);
            return MultiIoAction::LocalRejected;
        }
        if (server.aof().failed()) {
            bool writes = false;
            for (const auto& queued : session->queue) {
                Op probe;
                probe.spec = queued.spec;
                // Metadata resolution needs only the command and child name.
                for (size_t i = 0; i < std::min<size_t>(2, queued.argv.size()); ++i)
                    probe.push_arg(Slice(queued.argv[i].data(), queued.argv[i].size()));
                writes |= command_metadata_write(probe);
            }
            if (writes) {
                MultiExecState* cleanup = nullptr;
                if (!session->watched.empty()) {
                    cleanup = prepare_unwatch_state(server, client, owner_io, *session,
                                                    MultiStateKind::Unwatch,
                                                    MultiFinalReply::ExecDiskError);
                    if (!cleanup) {
                        reply_err(op.sink(), "ERR out of memory");
                        return MultiIoAction::LocalDone;
                    }
                }
                session->active = session->queue_error = false;
                session->clear_queue();
                if (cleanup) {
                    session->pending = dispatch = cleanup;
                    return MultiIoAction::Dispatch;
                }
                client.next_watch_generation();
                client.clear_watch_dirty();
                server.aof().reply_write_error(op, true);
                return MultiIoAction::LocalDone;
            }
        }
        bool swaps = false;
        if constexpr (!kSingleDatabase)
            for (const auto& queued : session->queue) swaps |= (queued.verb == MultiVerb::V_swapdb);
        if (swaps && !server.database_boundary_begin(client, owner_io, client.rob().dispatch_id()))
            return MultiIoAction::Backpressure;
#if TOMO_STRICT_BUILD
        // STRICT7STARVE: as the scatter groups, an EXEC waits while its connection holds
        // kLeanGroupsPerConnection admitted groups.
        if (strict_lean_group_cap(&client)) return MultiIoAction::Backpressure;
#endif
        // BUGS9: as the scatter groups (atomic_window_waiver, scatter_engine.inc), an EXEC of a
        // connection with no admitted group is not refused by a full window (bounded overshoot).
        // INT10A: the same predicate and bound in every engine (the lean engine's own unbounded
        // form, strict_lean_admit_over, is gone; Server::atomic_admit_over keeps its telemetry).
        const bool over_ok = !client.has_atomic_group_io();
        if (!server.atomic_can_admit(owner_io, true) &&
            !(over_ok && server.atomic_window_full_only(true) && server.atomic_over_room()))
            return MultiIoAction::Backpressure;
        uint64_t generation = 0;
        if (!server.atomic_try_admit(owner_io, generation, true) &&
            !(over_ok && server.atomic_admit_over(owner_io, generation, true)))
            return MultiIoAction::Backpressure;
        MultiExecState* state = allocate_state(server, client, owner_io, MultiStateKind::Execute);
        if (!state) {
            server.atomic_retire_group(owner_io, generation);
            reply_err(op.sink(), "ERR out of memory");
            session->active = false;
            session->clear_queue();
            return MultiIoAction::LocalDone;
        }
        state->admitted = true;
        // snapstall12: the snapshot apply window opens at PUBLICATION (multi_dispatch_attempt), not
        // here. An admitted EXEC that publication refuses (an owner inbox or this IO's read-cut
        // window full) waits unpublished in session->pending, and only its IO's parse pass can
        // publish it -- which script_window_resume holds back while a snapshot barrier is armed. A
        // window opened here made that cut drain wait for it forever (chaos11: SAVE/BGSAVE/
        // BGREWRITEAOF stalled with every owner queue empty). Unpublished, it has installed nothing
        // a cut could split; it publishes, and opens its window, after the barrier clears.
        state->admission_generation = generation;
        state->reset_watch = true;
        state->watched = std::move(session->watched);
        state->final_reply =
            session->queue_error ? MultiFinalReply::ExecAbort : MultiFinalReply::Exec;
        bool prepared = true;
        if (!session->queue_error)
            prepared = prepare_commands(server, *state, session->queue);
        else
            try {
                // Queue-time errors skip prepare_commands, but watched EXECABORT
                // still runs the owner WATCH phase before releasing reservations.
                if (!state->watched.empty())
                    state->database_map =
                        std::make_unique<DatabaseMap::Map>(server.databases().capture());
                for (const auto& watched : state->watched) add_state_shard(*state, watched.shard);
                allocate_participant_state(*state, state->shards.size());
            } catch (const std::bad_alloc&) {
                prepared = false;
            }
        if (!prepared) {
            destroy_multi_state(state);
            reply_err(op.sink(), "ERR out of memory");
            session->active = false;
            session->clear_queue();
            return MultiIoAction::LocalDone;
        }
        if ((!state->write_keys.empty() || state->database_publish) && server.aof().recording()) {
            std::vector<uint32_t> participants;
            try {
                participants.reserve(state->write_keys.size());
                for (const MultiWriteKey& write : state->write_keys)
                    // Registry ranges may include option words. Only task
                    // shards can emit a fragment satisfying the GCMT.
                    if (contains_shard(state->shards, write.shard))
                        participants.push_back(static_cast<uint32_t>(write.shard));
                if (state->database_publish) participants.push_back(0);
            } catch (const std::bad_alloc&) {
                destroy_multi_state(state);
                reply_err(op.sink(), "ERR out of memory");
                session->active = false;
                session->clear_queue();
                return MultiIoAction::LocalDone;
            }
            if (!participants.empty())
                state->aof_group =
                    aof_create_group(server.aof(), participants, state->origin_conn_id);
            if (!participants.empty() && !state->aof_group) {
                destroy_multi_state(state);
                reply_err(op.sink(), "ERR out of memory");
                session->active = false;
                session->clear_queue();
                return MultiIoAction::LocalDone;
            }
        }
        session->active = false;
        session->queue_error = false;
        session->clear_queue();
        for (const MultiWatchedKey& key : state->watched) add_state_shard(*state, key.shard);
        if (state->shards.empty()) {
            if (state->final_reply == MultiFinalReply::ExecAbort)
                reply_err(op.sink(), "EXECABORT Transaction discarded because of previous errors.");
            else
                reply_array_header(op.sink(), 0);
            release_admission(*state);
            client.next_watch_generation();
            client.clear_watch_dirty();
            delete state;
            return MultiIoAction::LocalDone;
        }
        state->watch_pending.store(static_cast<uint32_t>(state->shards.size()),
                                   std::memory_order_relaxed);
        state->lists_pending.store(static_cast<uint32_t>(state->shards.size()),
                                   std::memory_order_relaxed);
        state->tasks_pending.store(static_cast<uint32_t>(state->shards.size()),
                                   std::memory_order_relaxed);
        session->pending = state;
        dispatch = state;
        return MultiIoAction::Dispatch;
    }

    if (!session || !session->active) return MultiIoAction::NotHandled;
    if (command_metadata_no_multi(op) || multi_engine_policy_refusal(op)) {
        session->queue_error = true;
        reply_err(op.sink(), "ERR Command not allowed inside a transaction");
        return MultiIoAction::LocalDone;
    }
    MultiQueuedCommand queued;
    try {
#ifdef TOMO_EXECSETUP_NO_REUSE
        // Allocation falsifier, defined only by the serverless control target.
        if (session->queue.empty()) session->arena.reset();
#endif
        if (!session->arena || (session->queue.empty() && session->arena.use_count() != 1))
            session->arena = std::make_shared<MultiArgArena>();
        if (session->queue.empty()) {
            if (session->arena->bytes.capacity()) {
                ++session->arena_reuses;
                server.note_txn(owner_io, TxnCounter::SetupArenaReuses);
            }
            session->arena->bytes.clear();
            session->arena->ranges.clear();
        }
    } catch (const std::bad_alloc&) {
        session->queue_error = true;
        reply_err(op.sink(), "ERR out of memory");
        return MultiIoAction::LocalDone;
    }
    if (!queued_copy(op, queued, session->arena)) {
        session->queue_error = true;
        reply_err(op.sink(), "ERR out of memory");
        return MultiIoAction::LocalDone;
    }
    // Redis processCommand refuses for memory before queueing; rejectCommand flags the
    // transaction. The copy's arena bytes are reclaimed with the queue.
    if (__builtin_expect(multi_queue_oom(server, client, *session, op, queued, owner_io), false)) {
        session->queue_error = true;
        reply_err(op.sink(), kMultiOomError);
        return MultiIoAction::LocalRejected;
    }
    if constexpr (!kSingleDatabase) {
        if (__builtin_expect(queued.verb == MultiVerb::V_select, false)) {
            uint8_t selected = 0;
            if (session->queued_db != -2 && op.argc() > 1 &&
                multidb_parse_index(op.arg(1), server.cfg().databases, selected))
                session->queued_db = selected;
        } else if (__builtin_expect(queued.verb == MultiVerb::V_swapdb, false)) {
            session->queued_db = -2;
        }
    }
    try {
        session->queue.push_back(std::move(queued));
    } catch (const std::bad_alloc&) {
        session->queue_error = true;
        reply_err(op.sink(), "ERR out of memory");
        return MultiIoAction::LocalDone;
    }
    for (const auto arg : session->queue.back().argv)
        session->query_bytes += arg.size() + sizeof(void*);
    reply_simple(op.sink(), "QUEUED");
    return MultiIoAction::LocalDone;
}

// Shared first-dispatch/retry tail. Only begin_dispatch publishes the initial
// ROB slot; a retry supplies an empty callback and preserves that slot/barrier.
template <bool IofusedPrivateQueue, typename Begin>
bool multi_dispatch_attempt(Server& server, ThreadCtx& self, ScatterArenaPool& pool, Client& client,
                            Op& op, MultiExecState* dispatch, uint64_t op_id, bool* touched,
                            uint32_t* touched_list, uint32_t& ntouched, Begin&& begin_dispatch) {
    uint32_t needed[kMaxThreads] = {};
    const uint32_t count = multi_dispatch_count(dispatch);
    for (uint32_t i = 0; i < count; i++) {
        const int32_t sid = multi_dispatch_shard(dispatch, i);
        needed[server.worker_of_shard(sid)]++;
    }
    for (uint32_t tid = 0; tid < server.nthreads(); tid++) {
        if (!needed[tid]) continue;
        ThreadCtx& owner = server.thread(tid);
        const uint32_t free_slots = [&] {
            if constexpr (IofusedPrivateQueue)
                return owner.iofused_task_free_slots(self.id());
            else
                return owner.task_free_slots(self.id());
        }();
        if (free_slots < needed[tid]) {
            // Returning through the one parse-loop continuation reaches the existing top-of-loop
            // backpressure check, which has the same effect as the old in-line break.
            client.set_atomic_backpressure(true);
            return false;
        }
    }

    // PIN THE TRANSACTION'S READ CUT, BEFORE ANY FRAGMENT IS POSTED.
    // Drawn here rather than at execution for the same reason a bare cross-shard read draws it at
    // prepare: this is the connection's program order, and register_snapshot publishes the cleanup
    // floor synchronously, so no owner can resolve under a cut whose predecessors cleanup has
    // already been free to collapse. `op` reuses the parse pass's cut when IO stamped one, which
    // keeps a plain read and a transaction prepared back to back on one connection from disagreeing
    // about which of them is older. Untaken -- and therefore free -- for any transaction that
    // carries no multi-owner read.
    if (__builtin_expect(
            dispatch->exec_read_fanout || (dispatch->kind == MultiStateKind::Execute &&
                                           dispatch->read_only && dispatch->shards.size() > 1),
            false)) {
        // Newly dispatched EXEC readers share the plain-cut FIFO. A retry of an already
        // published transaction keeps its existing progress rule: it is completing the
        // admitted unit, and must not queue behind a younger frame of its own connection.
        // STRICT14 LEANWIN: a lean reader's claim fallback registers its cut in the slot it
        // inherited from the reader (no window test), so fallbacks never wait for one another.
        if (
#if TOMO_STRICT_BUILD
            !dispatch->strict14_window_inherited &&
#endif
            (server.multi_retry_lane(self.id()).cut_waiting || !pool.can_register_snapshot()) &&
            !(op_id == client.rob().dispatch_id()
                  ? cut_window_wait(server, pool, self.id(), &client)
                  : pool.can_register_snapshot())) {
            // The window is full or an older FIFO member owns the next slot. Falling through
            // without a cut would restore the defect, so this is backpressure: the state stays in
            // session->pending and the same EXEC is re-dispatched on a later pass.
            client.set_atomic_backpressure(true);
            return false;
        }
        dispatch->snapshot =
            op.has_read_cut() ? op.read_cut(server.atomic_snapshot()) : server.atomic_snapshot();
        if (!pool.register_snapshot(server, dispatch, self.id())) {
            dispatch->snapshot = UINT64_MAX;
            client.set_atomic_backpressure(true);
            return false;
        }
        // Vacuous-validation guard: one per transaction that really entered the machinery. A gate
        // row for this defect that never moves this counter never armed the window it claims to
        // close. register_snapshot may have adopted a confirmed newer cut, so the children are
        // stamped from dispatch->snapshot afterwards, never from the value asked for.
        server.note_atomic_exec_read_cut();
        for (const auto& command : dispatch->commands)
            if (command->scatter) command->scatter->snapshot = multi_read_cut(*dispatch);
#if TOMO_STRICT_BUILD && !defined(TOMO_POOL20_NC_LAST_WRITER)
        // POOL20: the transaction's cut, registered above on this IO, is at or below every cut its
        // children read at (the stamp above, an owner's collect cut, the claim cut, or the newest),
        // so it now protects them. A child's own cut was drawn at prepare (strict RANDOMKEY and
        // PFCOUNT children, in the private pool); the IO's floor slot honours every pool since
        // POOL20, so release that older cut here instead of pinning the slot below the
        // transaction's for the rest of its life. Children of a transaction that takes no cut keep
        // theirs (their only protection) until xshard_destroy.
        if (dispatch->scatter_pool)
            for (const auto& command : dispatch->commands)
                if (command->scatter && command->scatter->snapshot_registered)
                    dispatch->scatter_pool->unregister_snapshot(server, command->scatter,
                                                                dispatch->owner_io);
#endif
        // TEST HOOK arming, after the participant set exists so a lead shard can be named. Only a
        // transaction carrying a multi-owner read arms it -- the writer transaction the battery
        // races must stay free to run and publish its ticket inside the window.
        const uint32_t fanout_defer = server.debug_atomic_fanout_defer();
        if (__builtin_expect(fanout_defer != 0, false) && dispatch->shards.size() > 1) {
            dispatch->debug_fanout_lead = dispatch->shards[0];
            dispatch->debug_fanout_deadline =
                now_ns() + static_cast<uint64_t>(fanout_defer) * 1000ull;
        }
    }

    // PIN THE TRANSACTION'S TIME CUT, BEFORE ANY FRAGMENT IS POSTED.
    // Same argument as the read cut above, for the other axis a fan-out can straddle. Unlike the
    // read cut this one is unconditional and free of any registry: a deadline is not a ticket
    // anybody has to wait on, so pinning one costs a single clock read per EXEC and nothing else.
    // The cross-shard children inherit it rather than stamping their own, so a transaction is one
    // instant end to end and not one instant per lowered command.
    if (dispatch->kind == MultiStateKind::Execute && dispatch->attempt == 0) {
        const auto delay = server.take_debug_txn_place_defer();
        if (delay) dispatch->debug_place_deadline = now_ns() + uint64_t(delay) * 1000;
    }
    dispatch->now_cut_ms = now_realtime_ms();
    dispatch->now_cut_mono_ms = now_ns() / 1000000ull;
    for (const auto& command : dispatch->commands)
        if (command->scatter) command->scatter->now_cut_ms = dispatch->now_cut_ms;

    // A pending EXEC may survive queue or snapshot-window backpressure while shard ownership
    // migrates. Derive owner sentinels only on the final, no-failure path immediately before the
    // first task can become visible, so their slots match the routes used by this publication.
    // This is also where an admitted EXEC's snapshot apply window opens: a first attempt
    // (snapstall12; not at admission) and a retry alike. Both arrive right after a snapshot-barrier
    // check (atomic_try_admit, or script_window_resume clearing a refused frame's backpressure, or
    // txn_retry_held), so a cut drain never waits on a window that only the barrier's release can
    // publish.
    if (!dispatch->apply_open.load(std::memory_order_relaxed))
        server.atomic_apply_open(self.id(), dispatch->apply_open);
    dispatch->exec_op_id = op_id;
    op.attach_multi_state(dispatch);
    begin_dispatch();
    multi_dispatch_started(client, dispatch);
    if (dispatch->kind == MultiStateKind::Execute) server.note_txn(self.id(), TxnCounter::Attempts);
    LoopSignals& sig = self.sig();
    for (uint32_t i = 0; i < count; i++) {
        const int32_t sid = multi_dispatch_shard(dispatch, i);
        const uint32_t tid = server.worker_of_shard(sid);
        ThreadCtx& owner = server.thread(tid);
        const Task task = multi_make_task(&client, op_id, sid, dispatch);
        const bool posted = [&] {
            if constexpr (IofusedPrivateQueue)
                return owner.post_iofused_task_quiet(self.id(), task, sig);
            else
                return owner.post_task_quiet(self.id(), task, sig);
        }();
        if (!posted) std::abort();
        if (!touched[tid]) {
            touched[tid] = true;
            touched_list[ntouched++] = tid;
        }
    }
    return true;
}

MultiTrackingView multi_tracking_view(const MultiExecState& state) {
    return {state.snapshot, state.kind == MultiStateKind::Execute,
            state.kind == MultiStateKind::Execute && state.final_reply == MultiFinalReply::Exec &&
                !state.watch_failed.load(std::memory_order_acquire) &&
                !state.decision.aborted.load(std::memory_order_acquire),
            state.server->cfg().strict_order && state.has_publication &&
                state.io_cursor == state.commands.size()};
}

void multi_tracking_children(MultiExecState& state, void* context,
                             void (*visit)(void*, Op&, bool, bool, bool, bool&, uint32_t)) {
    for (const auto& command : state.commands)
        visit(context, *command->op, command->kind == MultiCommandKind::Prebuilt,
              command->kind == MultiCommandKind::IoLocal, command->queued.verb == MultiVerb::V_acl,
              command->io_effect_done, command->notify_order_base);
}

#if TOMO_STRICT_BUILD
void strict_pending_discard_mismatch(Client& client, uint8_t kind, uint64_t op);
bool strict_key_hold_blocks(Client& client, const Op& frame);
void strict_order_park(Client& client);
#endif
template <bool IofusedPrivateQueue>
bool multi_dispatch_entry_impl(IoLoop& loop, Client& client, Op& op, uint32_t consumed) {
#if TOMO_STRICT_BUILD
    // F6: a pending synthetic state is dispatched only for its own frame.
    strict_pending_discard_mismatch(client, 1, client.rob().dispatch_id());
    // Item 4: transactions and every other frame here also respect the key hold.
    if (strict_key_hold_blocks(client, op)) {
        strict_order_park(client);
        return true;
    }
#endif
    // RESET is immediate even inside MULTI. Use the existing owner-routed
    // WATCH cleanup before the ordinary connection-local RESET handler.
    if (op.cmd_name().eq_icase("reset")) {
        multi_close_entry(loop, client);
        client.next_watch_generation();
        client.clear_watch_dirty();
        return false;
    }
    MultiSession* queue_session = client.multi_session();
    const bool was_queueing = queue_session && queue_session->active;
    const uint64_t op_id = client.rob().dispatch_id();
    if (was_queueing && op_id != queue_session->next_queue_op_id) queue_session->queue_error = true;
    MultiExecState* dispatch = nullptr;
    const uint64_t latency_started =
        __builtin_expect(loop.srv_->latency_tracking(), false) ? latency_tracking_start() : 0;
    const MultiIoAction action =
        multi_handle_io(*loop.srv_, client, op, loop.self_->id(), dispatch);
    if (action == MultiIoAction::NotHandled) return false;
    if (action == MultiIoAction::Backpressure) {
        client.set_atomic_backpressure(true);
        return true;
    }
    if (auto* tracking = loop.climon_conn_find(client.id())) {
        tracking->tracking_dispatch =
            tracking->tracking_on && (!clientcompat_post() || !multi_session_active(client));
        if ((action == MultiIoAction::LocalDone || action == MultiIoAction::LocalRejected) &&
            was_queueing && !multi_session_active(client))
            tracking->caching_armed = false;
    }
    if (was_queueing) queue_session->next_queue_op_id = op_id + 1;
    if (action == MultiIoAction::LocalDone || action == MultiIoAction::LocalRejected) {
        // A rejected command is not executed: Redis counts it in rejected_calls and records no
        // latency sample for it.
        const bool rejected = action == MultiIoAction::LocalRejected;
        if (!rejected && latency_started && (op.spec->flags & CmdFlags::Transaction))
            latency_tracking_finish(loop.self_->id(), op, latency_started);
        client.advance_parse(consumed);
        if (rejected)
            loop.self_->note_command_rejected(op.spec->id);
        else
            loop.self_->note_command(op.spec->id);
        loop.flip_fingerprint_note(*op.spec, op);
        loop.finish_prebuilt(&client, op);
        return true;
    }

    if (!multi_dispatch_attempt<IofusedPrivateQueue>(
            *loop.srv_, *loop.self_, loop.scatter_pool_, client, op, dispatch, op_id, loop.touched_,
            loop.touched_list_, loop.ntouched_, [&] {
                if (loop.climon_local_trackers_) loop.tracking_prepare_multi(client, *dispatch);
                client.atomic_group_started();
#if TOMO_STRICT_BUILD
                order::mark_barrier(op);
#endif
                client.rob().publish();
            }))
        return true;
#if TOMO_STRICT_BUILD
    strict_census_barrier_raise(*loop.srv_, *dispatch);  // a write EXEC holding a whole-scope reader
#endif
    LoopSignals& sig = loop.self_->sig();
    loop.self_->note_command(op.spec->id);
    loop.flip_fingerprint_note(*op.spec, op);
    client.advance_parse(consumed);
    sig.ops++;
    // Released by the quiescence backstop in flush_ready: EXEC's parked lifetime IS its ROB slot,
    // so "nothing in flight" and "this transaction is done" are the same instant. Unlike a blocking
    // command, EXEC takes the barrier WITHOUT requiring an empty ROB -- older ops of this
    // connection may still be in flight when it does.
    loop.barrier_arm(&client, BarrierOwner::Exec);
    loop.mark_active(&client);
    return true;
}

bool multi_dispatch_entry(IoLoop& loop, Client& client, Op& op, uint32_t consumed) {
    return multi_dispatch_entry_impl<false>(loop, client, op, consumed);
}

#if TOMO_STRICT_BUILD
// F6: an unpublished synthetic state carries the kind (1 parsed reader, 2
// blocking XREAD wake) and op id of the frame that prepared it.
bool strict_pending_reusable(const MultiExecState& state, uint8_t kind, uint64_t op) {
    return state.strict_pending_kind == kind && state.strict_pending_op == op;
}
void strict_pending_discard_mismatch(Client& client, uint8_t kind, uint64_t op) {
    MultiSession* session = client.multi_session();
    if (!session || !session->pending) return;
    MultiExecState* state = session->pending;
    if (state->published || !state->strict_single_reply || strict_pending_reusable(*state, kind, op))
        return;
    session->pending = nullptr;
    multi_abandon_unpublished(state);
}

// Item 4, key-scoped hold. A keyed reader's argument list is a superset of its
// key set (option words only add false overlaps). Hashes ignore the database:
// equal names in different databases also count as overlapping.
uint64_t strict_hold_hash(Slice key) { return FlatStore::hash_key(Slice(key.p, key.n)); }
bool strict_reader_names(const Op& reader, uint64_t hash) {
    for (uint32_t i = 1; i < reader.argc(); ++i)
        if (strict_hold_hash(reader.arg(i)) == hash) return true;
    return false;
}
// May `frame` (older or younger, same connection) run independently of the keyed
// reader? Only a point command whose key the reader does not name, or a keyless
// command that writes nothing. Every multi-key command (including atomic MSET
// groups, which could meet a claimed reader's whole-shard claims), broad,
// cursor, script, blocking, stream, transaction, pub/sub and admin routes, and
// every multi-key reader are treated as overlapping.
bool strict_frame_disjoint(const Op& reader, const Op& frame) {
    const CommandSpec* spec = frame.spec;
    if (!spec) return false;
    if (spec->id < 256 && strict_reader_classes[spec->id] != StrictReaderClass::None) return false;
    constexpr uint32_t opaque = CmdFlags::AllShards | CmdFlags::RandomShard | CmdFlags::CursorShard |
                                CmdFlags::ConfigRoute | CmdFlags::ScriptRoute | CmdFlags::Blocking |
                                CmdFlags::Transaction | CmdFlags::StreamRoute | CmdFlags::SubcmdRoute |
                                CmdFlags::PubSub | CmdFlags::Admin;
    if (spec->flags & opaque) return false;
    if (spec->first_key <= 0)
        return !(spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite | CmdFlags::MultiShard));
#ifdef TOMO_STRICT4MK_NC_HOLD_IGNORES_KEYS
    if (read_local_command_is_precise_point(frame)) return true; // negative-control
#endif
    if (read_local_command_is_precise_point(frame))
        return frame.argc() > uint32_t(spec->first_key) &&
               !strict_reader_names(reader, strict_hold_hash(frame.arg(uint32_t(spec->first_key))));
    return false;
}
// Precondition replacing the empty ROB: every older op that may overlap the
// reader is Done (this includes pending read-local reads, which stay Issued in
// the ROB until their lane executes them).
bool strict_older_overlap_unfinished(Client& client, const Op& reader) {
    auto& rob = client.rob();
    for (uint64_t id = rob.flush_id(); id < rob.dispatch_id(); ++id) {
        const Op& older = rob.at(id);
        if (older.state.load(std::memory_order_acquire) == OpState::Done) continue;
        if (!strict_frame_disjoint(reader, older)) return true;
    }
    return false;
}
// ---- MKOPT item 1: the key-overlap hold of lean readers ----
// A lean reader (MGET, EXISTS, TOUCH) holds a younger frame of its connection, and waits for an
// older one, only when that frame may touch one of the reader's keys: a point command on one of
// its keys, a simple multi-key command (MGET, EXISTS, TOUCH, DEL, UNLINK, MSET, MSETNX) naming
// one of its keys, or any frame whose keys are not known exactly (broad, cursor, script,
// blocking, stream, transaction, pub/sub, admin routes, other multi-key commands, keyless
// writers). Disjoint MGETs and MSETs pass each other. Broad and pattern readers keep their
// full-connection hold (unchanged). Hashes ignore the database (equal names overlap).
// STRICT10EFF item 2: the filter bit of a key hash (its top 10 bits: word, bit).
inline uint32_t strict_lean_filter_bit(uint64_t hash) { return static_cast<uint32_t>(hash >> 54); }
inline void strict_lean_filter_set(MultiSession::StrictLeanHold& hold, uint64_t hash) {
    const uint32_t bit = strict_lean_filter_bit(hash);
    hold.filter[bit >> 6] |= uint64_t{1} << (bit & 63);
}
inline bool strict_lean_filter_has(const MultiSession::StrictLeanHold& hold, uint64_t hash) {
    const uint32_t bit = strict_lean_filter_bit(hash);
    return hold.filter[bit >> 6] & (uint64_t{1} << (bit & 63));
}
void strict_lean_hold_build(MultiSession::StrictLeanHold& hold, const Op& reader, uint64_t op) {
    hold.op = op;
    std::memset(hold.filter, 0, sizeof(hold.filter));
    hold.count = 0;
    hold.wide = reader.argc() - 1 > MultiSession::StrictLeanHold::kInlineKeys;
    hold.sorted.clear();
    if (hold.wide) {
        // MKOPT3 item 3: hash every key once; a failed allocation keeps the per-comparison path.
        try {
            hold.sorted.reserve(reader.argc() - 1);
        } catch (const std::bad_alloc&) {
            hold.sorted = std::vector<uint64_t>{};
        }
    }
    const bool sorted = hold.wide && hold.sorted.capacity() >= reader.argc() - 1;
    for (uint32_t i = 1; i < reader.argc(); ++i) {
        const uint64_t hash = strict_hold_hash(reader.arg(i));
#ifdef TOMO_MKOPT_NC_STRICT10_FILTER
        if (i == 1)  // negative-control: the filter records only the reader's first key
#endif
        strict_lean_filter_set(hold, hash);
        if (!hold.wide) hold.hashes[hold.count++] = hash;
        else if (sorted) hold.sorted.push_back(hash);  // reserved: cannot throw
    }
    if (sorted) std::sort(hold.sorted.begin(), hold.sorted.end());
}
bool strict_lean_hold_names(const MultiSession::StrictLeanHold& hold, const Op& reader,
                            uint64_t hash) {
#ifdef TOMO_MKOPT_NC_HOLD_IGNORES_KEYS
    (void)hold; (void)reader; (void)hash;
    return false;  // negative-control: the hold ignores a shared key
#else
    // A clear filter bit proves no key of the reader has this hash (every reader hash set its
    // bit in strict_lean_hold_build); a set bit falls through to the exact comparison below.
    if (!strict_lean_filter_has(hold, hash)) return false;
    if (hold.wide) {
        if (!hold.sorted.empty())
            return std::binary_search(hold.sorted.begin(), hold.sorted.end(), hash);
        return strict_reader_names(reader, hash);
    }
    for (uint32_t i = 0; i < hold.count; ++i)
        if (hold.hashes[i] == hash) return true;
    return false;
#endif
}
// StrictLeanFrameKeys: defined before MultiSession (its frame memo holds them).
void strict_lean_frame_keys(const Op& frame, StrictLeanFrameKeys& keys) {
    keys.kind = StrictLeanFrameKeys::Opaque;
    keys.count = 0;
    const CommandSpec* spec = frame.spec;
    if (!spec) return;
    const uint8_t shape = spec->id < 256 ? strict_lean_shapes[spec->id] : 0;
    if (shape) {
        if ((frame.argc() - 1 + shape - 1) / shape > StrictLeanFrameKeys::kFrameKeys) {
            keys.kind = StrictLeanFrameKeys::Wide;
            return;
        }
        for (uint32_t i = 1; i < frame.argc(); i += shape)
            keys.hashes[keys.count++] = strict_hold_hash(frame.arg(i));
        keys.kind = StrictLeanFrameKeys::Exact;
        return;
    }
    if (spec->id < 256 && strict_reader_classes[spec->id] != StrictReaderClass::None) return;
    constexpr uint32_t opaque = CmdFlags::AllShards | CmdFlags::RandomShard | CmdFlags::CursorShard |
                                CmdFlags::ConfigRoute | CmdFlags::ScriptRoute | CmdFlags::Blocking |
                                CmdFlags::Transaction | CmdFlags::StreamRoute | CmdFlags::SubcmdRoute |
                                CmdFlags::PubSub | CmdFlags::Admin;
    if (spec->flags & opaque) return;
    if (spec->first_key <= 0) {
        if (!(spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite | CmdFlags::MultiShard)))
            keys.kind = StrictLeanFrameKeys::None;
        return;
    }
    if (read_local_command_is_precise_point(frame) && frame.argc() > uint32_t(spec->first_key)) {
        keys.hashes[keys.count++] = strict_hold_hash(frame.arg(uint32_t(spec->first_key)));
        keys.kind = StrictLeanFrameKeys::Exact;
    }
}
// May a frame with `keys` touch a key of the lean reader `hold`?
bool strict_lean_overlaps(const MultiSession::StrictLeanHold& hold, const Op& reader, const Op& frame,
                          const StrictLeanFrameKeys& keys) {
    switch (keys.kind) {
        case StrictLeanFrameKeys::None: return false;
        case StrictLeanFrameKeys::Exact:
            for (uint32_t i = 0; i < keys.count; ++i)
                if (strict_lean_hold_names(hold, reader, keys.hashes[i])) return true;
            return false;
        case StrictLeanFrameKeys::Wide: {
            const uint8_t shape = strict_lean_shapes[frame.spec->id];
            for (uint32_t i = 1; i < frame.argc(); i += shape)
                if (strict_lean_hold_names(hold, reader, strict_hold_hash(frame.arg(i)))) return true;
            return false;
        }
        case StrictLeanFrameKeys::Opaque: break;
    }
    return true;
}
bool strict_lean_overlaps(const MultiSession::StrictLeanHold& hold, const Op& reader,
                          const Op& frame) {
    StrictLeanFrameKeys keys;
    strict_lean_frame_keys(frame, keys);
    return strict_lean_overlaps(hold, reader, frame, keys);
}
bool strict_lean_hold_live(Client& client, const MultiSession::StrictLeanHold& hold) {
    auto& rob = client.rob();
    return hold.op >= rob.flush_id() && hold.op < rob.dispatch_id() &&
           rob.at(hold.op).state.load(std::memory_order_acquire) != OpState::Done;
}
// A younger frame waits (backpressure, frame unconsumed) while an unfinished lean reader of its
// connection may share a key with it. Finished readers are dropped here. Returns the holding
// reader's op id (UINT64_MAX: not held).
uint64_t strict_lean_holds_block(Client& client, MultiSession& session, const Op& frame) {
    auto& holds = session.strict_lean_holds;
    uint64_t blocker = UINT64_MAX;
    size_t kept = 0;
    StrictLeanFrameKeys keys;
    bool classified = false;
    for (size_t i = 0; i < holds.size(); ++i) {
        if (!strict_lean_hold_live(client, holds[i])) continue;
        if (blocker == UINT64_MAX) {
            if (!classified) {
                strict_lean_frame_keys(frame, keys);  // the frame's keys are hashed once
                classified = true;
            }
            if (strict_lean_overlaps(holds[i], client.rob().at(holds[i].op), frame, keys))
                blocker = holds[i].op;
        }
        if (kept != i) holds[kept] = std::move(holds[i]);
        ++kept;
    }
    holds.resize(kept);
    return blocker;
}
// The lean reader's precondition: every older op of the connection that may touch one of its
// keys is Done (this includes pending read-local reads, Issued until their lane runs them).
// Returns the first such unfinished op's id (UINT64_MAX: none).
// STRICT10EFF item 1: the classified keys of DISPATCHED op `id` (rob.at(id), id in [flush_id,
// dispatch_id)) from the connection's memo, classifying it on a miss. An op id names one dispatched
// frame for good (ids are never reused, a dispatched frame's spec and arguments do not change), so a
// slot holding `id` holds exactly what strict_lean_frame_keys(rob.at(id)) returns. nullptr: no
// memory for the memo (the caller classifies, as before).
const StrictLeanFrameKeys* strict_lean_memo_keys(MultiSession& session, uint64_t id, const Op& frame) {
    if (!session.strict_lean_memo) {
        session.strict_lean_memo.reset(
            new (std::nothrow) MultiSession::StrictLeanFrameMemo[MultiSession::kLeanMemo]);
        if (!session.strict_lean_memo) return nullptr;
    }
    auto& slot = session.strict_lean_memo[id % MultiSession::kLeanMemo];
    if (slot.op != id) {
        strict_lean_frame_keys(frame, slot.keys);
#ifdef TOMO_MKOPT_NC_STRICT10_MEMO
        slot.keys.kind = StrictLeanFrameKeys::Exact;  // negative-control: the memo forgets the keys
        slot.keys.count = 0;
#endif
        slot.op = id;
    }
    return &slot.keys;
}
uint64_t strict_lean_older_overlap_unfinished(Client& client, const MultiSession::StrictLeanHold& hold,
                                              const Op& reader, MultiSession* memo = nullptr) {
    auto& rob = client.rob();
    for (uint64_t id = rob.flush_id(); id < rob.dispatch_id(); ++id) {
        const Op& older = rob.at(id);
        if (older.state.load(std::memory_order_acquire) == OpState::Done) continue;
        // STRICT10EFF item 1: each older op is hashed once for all the readers that check it.
        if (const StrictLeanFrameKeys* keys = memo ? strict_lean_memo_keys(*memo, id, older) : nullptr) {
            if (strict_lean_overlaps(hold, reader, older, *keys)) return id;
            continue;
        }
        if (strict_lean_overlaps(hold, reader, older)) return id;
    }
    return UINT64_MAX;
}
// A younger frame waits (backpressure, frame not consumed) while the held
// keyed reader is unretired and the frame may overlap it.
bool strict_key_hold_blocks(Client& client, const Op& frame) {
    MultiSession* session = client.multi_session();
    if (session) {
        session->strict_lean_park_op = UINT64_MAX;
        if (!session->strict_lean_holds.empty()) {
            session->strict_lean_park_op = strict_lean_holds_block(client, *session, frame);
            if (session->strict_lean_park_op != UINT64_MAX) return true;
        }
    }
    if (!session || session->strict_hold_op == UINT64_MAX) return false;
    auto& rob = client.rob();
    if (session->strict_hold_op < rob.flush_id()) {
        session->strict_hold_op = UINT64_MAX;  // the reader retired
        return false;
    }
    return !strict_frame_disjoint(rob.at(session->strict_hold_op), frame);
}
// STRICT4FIX: the current frame waits for its own connection's order (the key-scoped hold or a
// strict reader's older-op precondition). It stays unconsumed under atomic backpressure; the
// mark tells script_window_resume that re-parsing it needs no cut room (see there).
void strict_order_park(Client& client) {
    client.set_atomic_backpressure(true);
#ifndef TOMO_STRICT4FIX_NC_CUT_GATE
    client.set_strict_order_parked(true);
#endif
}
// STRICT4FIX: true while an order-parked frame is certainly still held: a keyed reader of its
// connection is unretired. Every order-parked frame overlaps that reader (the hold parks only
// overlapping frames; the precondition parks only readers, which overlap every reader).
bool strict_order_still_held(Client& client) {
    // MKOPT: a frame a lean decision parked waits exactly for the op it was parked behind; once
    // that op is Done the frame is re-parsed and re-evaluated (it may park behind another).
    if (MultiSession* lean = client.multi_session(); lean && lean->strict_lean_park_op != UINT64_MAX) {
        const uint64_t id = lean->strict_lean_park_op;
        auto& rob = client.rob();
        if (id >= rob.flush_id() && id < rob.dispatch_id() &&
            rob.at(id).state.load(std::memory_order_acquire) != OpState::Done)
            return true;
        lean->strict_lean_park_op = UINT64_MAX;
        return false;
    }
    const MultiSession* session = client.multi_session();
    return session && session->strict_hold_op != UINT64_MAX &&
           session->strict_hold_op >= client.rob().flush_id();
}
// MKOPT: dispatch one lean reader as an ordinary read scatter (no MultiExecState, no cut slot):
// the IO's non-atomic scatter arm, plus the reader's key hold. Called by
// strict_read_dispatch_entry on the connection's IO thread (an IoLoop friend, like it).
bool strict_lean_dispatch(IoLoop& loop, Client& client, Op& op, uint32_t consumed) {
    auto* session = ensure_multi_session(client);
    auto out_of_memory = [&] {
        reply_err(op.sink(), "ERR out of memory");
        client.advance_parse(consumed);
        loop.finish_prebuilt(&client, op);
        return true;
    };
    if (!session) return out_of_memory();
    auto& rob = client.rob();
    const uint64_t op_id = rob.dispatch_id();
    // F6: a refused synthetic publication belongs to its own frame only.
    strict_pending_discard_mismatch(client, 1, op_id);
    MultiSession::StrictLeanHold hold;
    strict_lean_hold_build(hold, op, op_id);
#ifndef TOMO_STRICT4MK_NC_CONNECTION_HOLD
    const uint64_t older = strict_lean_older_overlap_unfinished(client, hold, op, session);
#else
    const uint64_t older = rob.in_flight() ? rob.flush_id() : UINT64_MAX;
#endif
    if (older != UINT64_MAX) {
        session->strict_lean_park_op = older;
        strict_order_park(client);
        return true;
    }
    try {
        session->strict_lean_holds.reserve(session->strict_lean_holds.size() + 1);
    } catch (const std::bad_alloc&) {
        return out_of_memory();
    }
    Server& server = *loop.srv_;
    const uint32_t self_id = loop.self_->id();
    ScatterDispatch dispatch;
    order::strict_lean_request = true;
    const ScatterPrepare prepared =
        xshard_prepare(server, op, loop.scatter_pool_, self_id, client.id(), dispatch, false, &client);
    order::strict_lean_request = false;
    if (prepared == ScatterPrepare::Error) {
        client.advance_parse(consumed);
        loop.finish_prebuilt(&client, op);
        return true;
    }
    if (prepared == ScatterPrepare::Backpressure) {
        client.set_atomic_backpressure(true);
        return true;
    }
    if (prepared != ScatterPrepare::Ready || !dispatch.state || !dispatch.state->strict_lean ||
        dispatch.barrier || dispatch.atomic_write) {
        if (dispatch.state) xshard_abandon_unpublished(dispatch.state, loop.scatter_pool_, self_id);
        return false;  // not a lean scatter (unreachable for MGET/EXISTS/TOUCH): ordinary path
    }
    ScatterState& state = *dispatch.state;
    uint32_t* const needed = loop.dispatch_needed_;
    uint32_t participants[kMaxThreads];
    uint32_t nparticipants = 0;
    for (uint32_t i = 0; i < dispatch.nshards; i++) {
        const uint32_t tid = server.worker_of_shard(xshard_dispatch_shard(dispatch, i));
        if (needed[tid]++ == 0) participants[nparticipants++] = tid;
    }
    bool room = true;
    for (uint32_t p = 0; p < nparticipants; p++)
        if (server.thread(participants[p]).task_free_slots(self_id) < needed[participants[p]]) {
            room = false;
            break;
        }
    for (uint32_t p = 0; p < nparticipants; p++) needed[participants[p]] = 0;
    if (!room) {
        xshard_abandon_unpublished(&state, loop.scatter_pool_, self_id);
        client.set_atomic_backpressure(true);
        return true;
    }
    state.strict_lean->client = &client;
    state.strict_lean->op = op_id;
    state.strict_lean->attempt = 1;
    op.attach_scatter_state(&state);
    rob.publish();
    for (uint32_t i = 0; i < dispatch.nshards; i++) {
        const int32_t sid = xshard_dispatch_shard(dispatch, i);
        const uint32_t tid = server.worker_of_shard(sid);
        ThreadCtx& owner = server.thread(tid);
        if (loop.wb_group_policy()) wblat::route(client, op, op_id, owner.id(), true);
        if (!owner.post_task_quiet(self_id, Task{&client, op_id, sid, &state}, loop.self_->sig()))
            std::abort();
        if (!loop.touched_[tid]) {
            loop.touched_[tid] = true;
            loop.touched_list_[loop.ntouched_++] = tid;
        }
    }
    session->strict_lean_holds.push_back(std::move(hold));  // reserved above: cannot throw
    strict_order_note(server, self_id, StrictOrderEvent::MkreadAttempts);
    loop.self_->note_command(op.spec->id);
    loop.flip_fingerprint_note(*op.spec, op);
    client.advance_parse(consumed);
    ++loop.self_->sig().ops;
    loop.mark_active(&client);
    return true;
}

// MKOPTFIX2: the first op of the connection older than the lean reader `reader` that is not
// Done (UINT64_MAX: every older op is Done). strict_lean_fallback dispatches the claim fallback
// only when it is UINT64_MAX.
//
// Why. The lean reader's precondition and hold compare keys exactly, so the reader dispatched
// while older MSETs/MGETs of its connection on other keys were still in flight, and younger ones
// passed it. Today's keyed synthetic EXEC never meets such a unit: its precondition and hold treat
// every multi-key command as overlapping (strict_frame_disjoint). The claim fallback is that
// synthetic EXEC, but it inherited the lean rules, and its tagged fragments count as touching
// every key of their shard for program order (for_each_task_key). Dispatched with an older MSET W
// of its connection still in flight, a fallback fragment on a shard where W has keys is deferred
// behind W (R6 in strict_gate_or_park, or has_parked_predecessor) for as long as W waits at the
// write gate for its own predecessors or for another unit's read claim; and while that fragment is
// deferred, EVERY younger task of the connection on that shard queues behind it (R6 again: the
// deferred fragment touches the whole shard), whatever its keys: the later lean readers and
// MSETs that passed the hold. With 32-key commands spanning most shards, one fallback stalled its
// whole pipeline behind the connection's oldest gated write (docs/mkopt/fix2: at c16 depth 32
// 9:1 the fast-lane fix alone still showed gate deferrals of 1.4 s at p90 and 11.8 s at most;
// with this wait, 113 ms p50, 230 ms max, the run's queueing latency).
// Dispatching only after every older op is Done means no older task of the connection is deferred
// on any owner, so no fallback fragment is ever deferred and none holds a younger task. Nothing
// older can wait for the reader (it holds no claim, install or ticket while waiting; older ops
// wait only for older ops, the gate, retirement of older ops, and other connections' units), so
// the wait is bounded. Younger frames never order the fallback (R6 and the parked-predecessor
// rule look only at older tasks) and the fallback skips the own-undecided park (MKOPTFIX). The
// contract is unchanged: the fallback reads under read claims at one instant, later at most.
uint64_t strict_lean_fallback_waits_for(Client& client, uint64_t reader) {
#ifdef TOMO_MKOPTFIX2_NC_NO_WAIT
    (void)client; (void)reader;
    return UINT64_MAX;  // negative-control: the fallback dispatches with older ops in flight
#else
    auto& rob = client.rob();
    for (uint64_t id = rob.flush_id(); id < reader; ++id)
        if (rob.at(id).state.load(std::memory_order_acquire) != OpState::Done) return id;
    return UINT64_MAX;
#endif
}

// MKOPT: the claim fallback of a lean reader whose optimistic attempts failed (or whose
// database map changed): today's synthetic read-only EXEC for the same frame, dispatched under
// read claims at once (attempt = kReadCollectAttempts). Runs in the owning IO's retry-lane pass.
// The Op stays unfinished throughout, so the reader's key hold continues. MKOPTFIX2: it waits
// (a later pass retries) until every older op of the connection is Done.
bool strict_lean_fallback(IoLoop& loop, ScatterState& lean) {
    Server& server = *loop.srv_;
    const uint32_t self_id = loop.self_->id();
    Client& client = *lean.strict_lean->client;
    const uint64_t op_id = lean.strict_lean->op;
    Op& op = client.rob().at(op_id);
    if (client.closing() || client.dead()) {
        op.detach_scatter_state();
        xshard_destroy(&lean, loop.scatter_pool_, self_id);
        reply_err(op.sink(), "ERR connection closing");
        op.state.store(OpState::Done, std::memory_order_release);
        loop.mark_active(&client);
        return true;
    }
    if (strict_lean_fallback_waits_for(client, op_id) != UINT64_MAX) {
#ifdef TOMO_CORE_CONCURRENCY_TEST
        order::test_strict_lean_fallback_waits.fetch_add(1, std::memory_order_relaxed);
#endif
        multi_enqueue_node(server, self_id, lean.strict_lean->node);  // a later pass retries
        return false;
    }
    auto* state = allocate_state(server, client, self_id, MultiStateKind::Execute);
    if (state) {
        state->strict_single_reply = true;
        state->strict_lean_fallback = true;  // MKOPTFIX: no own-undecided park (multi.h)
        MultiQueuedCommand queued;
        std::vector<MultiQueuedCommand> queue;
        bool ok = queued_copy(op, queued);
        try { if (ok) queue.push_back(std::move(queued)); }
        catch (...) { ok = false; }
        if (!ok || !prepare_commands(server, *state, queue)) {
            destroy_multi_state(state);
            state = nullptr;
        }
    }
    if (!state) {
        multi_enqueue_node(server, self_id, lean.strict_lean->node);  // a later pass retries
        return false;
    }
    const auto count = state->shards.size();
    state->watch_pending.store(count, std::memory_order_relaxed);
    state->lists_pending.store(count, std::memory_order_relaxed);
    state->tasks_pending.store(count, std::memory_order_relaxed);
    state->attempt = order::kReadCollectAttempts;  // read claims at once
#if !defined(TOMO_STRICT14_NC_LEANWIN_NO_INHERIT)
    // STRICT14 LEANWIN: the fallback inherits the reader's slot. Its cut is registered without the
    // window test (multi_dispatch_attempt) and the reader's slot is freed only once the dispatch
    // succeeded (xshard_destroy below); a refused dispatch keeps the reader's slot. So a fallback
    // never waits for a slot, and no set of fallbacks can hold every slot while each waits for one.
    // (TOMO_STRICT14_NC_LEANWIN_NO_INHERIT, the negative-control: the fallback needs a second slot.)
    // WIN19: a reader narrower than order::kLeanWindowMinKeys bypassed the window and holds no
    // slot: its fallback inherits nothing and passes the window test like any other cut (the rule
    // every lean fallback followed before strict14). Liveness: while it waits it holds nothing
    // (no slot, no cut; its synthetic EXEC is destroyed before any claim is taken and re-queued),
    // so no window entry waits for it; every entry's holder (a cut, or a wide reader's slot, whose
    // fallback inherits it) completes without a second entry, so slots keep freeing, and the
    // waiting fallback, retried on every pass of its IO, takes the next free one (a retry of a
    // published unit does not queue behind the cut FIFO). (TOMO_STRICT14_NC_LEANWIN_BYPASS_INHERIT,
    // the negative-control: the bypassing reader's fallback skips the window test too.)
#if defined(TOMO_STRICT14_NC_LEANWIN_BYPASS_INHERIT)
    state->strict14_window_inherited = true;
#else
    state->strict14_window_inherited = lean.strict_lean->window_slot;
#endif
#endif
    op.detach_scatter_state();
    // The Op stops being a scatter: wblat must not read its zc_ptr as a ScatterState
    // (xshard_wb_queued) once it carries the MultiExecState.
    const uint16_t wb_route_shard = op.wb_route_shard;
    op.wb_route_shard &= static_cast<uint16_t>(~wblat::kScatter);
    if (!multi_dispatch_attempt<false>(server, *loop.self_, loop.scatter_pool_, client, op, state,
                                       op_id, loop.touched_, loop.touched_list_, loop.ntouched_,
                                       [&] {
                                           if (loop.climon_local_trackers_)
                                               loop.tracking_prepare_multi(client, *state);
                                           client.atomic_group_started();
                                           order::mark_barrier(op);
                                       })) {
        op.attach_scatter_state(&lean);
        op.wb_route_shard = wb_route_shard;
        destroy_multi_state(state);
        multi_enqueue_node(server, self_id, lean.strict_lean->node);  // a later pass retries
        return false;
    }
    xshard_destroy(&lean, loop.scatter_pool_, self_id);
    loop.flush_ifid_posts();
    loop.mark_active(&client);
    return true;
}
// STRICT14 R2IO: the lean reader's round 2 on its coordinator IO (proof: strict14_lean_complete in
// scatter_engine.inc). Runs in this IO's retry-lane pass on a StrictLeanRound2 node, which the
// owner that completed the wave's last fragment queued. strict_lean_round2 is today's function:
// the remote check, a retry wave or an owner validation wave posted from this IO, or the claim
// fallback hand-off (its node is queued on this same lane: a later pass dispatches it). On Accept
// this IO publishes Done (release; the reply is assembled at retirement from the values) and
// serves the connection now, as the retry lane's other finishers do; the reader's window slot,
// if it holds one, is freed first (STRICT14 LEANWIN). A lean reader is a read-only row, so none of
// the owner's finish hooks applies (no AOF completion, no NB successor, no notification: an armed
// notification row keeps round 2 on its owner).
void strict14_round2_io(IoLoop& loop, ScatterState& lean) {
#ifdef TOMO_CORE_CONCURRENCY_TEST
    order::test_strict14_round2_io.fetch_add(1, std::memory_order_relaxed);
#endif
    Server& server = *loop.srv_;
    Client& client = *lean.strict_lean->client;
    const uint64_t op_id = lean.strict_lean->op;
#if defined(TOMO_STRICT14_NC_R2IO_EARLY)
    // Negative-control image only: the early check (scatter_engine.inc) of the groups sampled so
    // far; the last completer releases the reply with no check if this one accepted.
    if (lean.strict_lean->nc_early == 3) {
        int64_t instant = 0;
        lean.strict_lean->nc_early = strict_lean_remote_check(lean, instant) ? 1 : 2;
        return;
    }
#endif
    if (strict_lean_round2<false>(server, *loop.self_, loop.ring_, lean) == StrictLeanStep::Waiting)
        return;
    loop.scatter_pool_.lean_slot_release(&lean);
    Op& op = client.rob().at(op_id);
    op.state.store(OpState::Done, std::memory_order_release);
    if (!client.dead()) loop.enqueue_serve(&client);
    loop.mark_active(&client);
}
// Reuse EXEC's owner queues, claim arbitration, cancellation, lifetime and IO
// retry path for a single-event reader. The public reply remains the command's
// own RESP value. The connection barrier retains all its positions on retry.
bool strict_read_dispatch_entry(IoLoop& loop, Client& client, Op& op, uint32_t consumed) {
    // Item 4: a frame overlapping a held keyed reader waits, unconsumed.
    if (__builtin_expect(client.multi_session() != nullptr, false) && strict_key_hold_blocks(client, op)) {
        strict_order_park(client);
        return true;
    }
    // Item 5: one predictable table test for every non-reader row.
    const auto reader = op.spec && op.spec->id < 256 ? strict_reader_classes[op.spec->id]
                                                     : StrictReaderClass::None;
    if (__builtin_expect(reader == StrictReaderClass::None, true)) return false;
    bool selected = reader == StrictReaderClass::Keyed || reader == StrictReaderClass::Whole;
    if (reader == StrictReaderClass::Sort) {
        SortOptions options;
        // The ordinary parser owns syntax errors. A STORE is already a claimed writer.
        selected = parse_sort_options(op, options) && !options.store;
        if (!selected && op.reply.size()) {
            client.advance_parse(consumed);
            loop.finish_prebuilt(&client, op);
            return true;
        }
    }
    if (reader == StrictReaderClass::Xread) selected = !blocking_wants_dispatch(op);
    if (reader == StrictReaderClass::Routed) selected = command_config_routes_all_shards(op, true);
    if (!selected) return false;
    // MKOPT: MGET, EXISTS and TOUCH take the lean optimistic path (scatter + round 2).
    if (reader == StrictReaderClass::Keyed && strict_lean_shapes[op.spec->id] == 1)
        return strict_lean_dispatch(loop, client, op, consumed);
    // Item 4: a keyed reader waits only for older ops that may overlap it; other
    // readers keep the empty-ROB precondition and the connection hold.
    const bool keyed = reader == StrictReaderClass::Keyed;
#ifndef TOMO_STRICT4MK_NC_CONNECTION_HOLD
    if (keyed ? strict_older_overlap_unfinished(client, op) : client.rob().in_flight()) {
#else
    if (client.rob().in_flight()) {
#endif
        strict_order_park(client);
        return true;
    }
    auto* session = ensure_multi_session(client);
    if (!session) {
        reply_err(op.sink(), "ERR out of memory");
        client.advance_parse(consumed);
        loop.finish_prebuilt(&client, op);
        return true;
    }
    // F6: a refused publication leaves its state for the SAME frame only.
    strict_pending_discard_mismatch(client, 1, client.rob().dispatch_id());
    auto* state = session->pending;
    if (!state) {
        state = allocate_state(*loop.srv_, client, loop.self_->id(), MultiStateKind::Execute);
        if (state) {
            state->strict_single_reply = true;
            state->strict_pending_kind = 1;
            state->strict_pending_op = client.rob().dispatch_id();
            MultiQueuedCommand queued;
            std::vector<MultiQueuedCommand> queue;
            bool ok = queued_copy(op, queued);
            try { if (ok) queue.push_back(std::move(queued)); }
            catch (...) { ok = false; }
#if TOMO_STRICT_BUILD
            // BUGS15: a standalone RANDOMKEY's first attempt probes one owner (randomkey.inc).
            StrictRandomProbeScope random_probe(
                op.cmd_name().eq_icase("randomkey") ? strict_random_probe_pick(*loop.srv_, op) : -1);
#endif
            if (!ok || !prepare_commands(*loop.srv_, *state, queue)) {
                destroy_multi_state(state);
                state = nullptr;
            }
        }
        if (!state) {
            reply_err(op.sink(), "ERR out of memory");
            client.advance_parse(consumed);
            loop.finish_prebuilt(&client, op);
            return true;
        }
        const auto count = state->shards.size();
        state->watch_pending.store(count, std::memory_order_relaxed);
        state->lists_pending.store(count, std::memory_order_relaxed);
        state->tasks_pending.store(count, std::memory_order_relaxed);
        session->pending = state;
    }
#if TOMO_STRICT_BUILD
    // STRICT11INFO: a whole-scope reader's optimistic attempts certify only an owner whose M did
    // not move while it read (or that had no version record at either end): while any atomic
    // group or version record exists anywhere they fail, after an O(keys) walk per owner that also
    // recorded every key it read (KEYS and RANDOMKEY: ~1.5 s at 4 M keys). Such a reader takes its
    // claimed attempt at once (as the lean MGET's claim fallback does) and, once published, raises
    // the census barrier; with no atomic work in flight it stays optimistic and holds no writer. Only the
    // all-owner scatter readers (INFO keyspace, DBSIZE, KEYS, RANDOMKEY): a SCAN step keeps its
    // optimistic attempts, which certify it under multi-key write load (1-4 ms per step measured;
    // its claimed attempt cost 270 ms, docs/strict/info11).
    const auto census_reader = [&] {
        if (!state->strict_broad || state->shards.size() < 2) return false;
        for (const auto& command : state->commands) {
            const auto* child = command->scatter;
            if (!child || (child->kind != Kind::DatabaseInfo && child->kind != Kind::DbsizeExact &&
                           child->kind != Kind::Keys && child->kind != Kind::RandomKey))
                return false;
        }
        return true;
    };
    if (state->attempt == 0 && census_reader() && loop.srv_->atomic_work_active())
        state->attempt = order::kReadCollectAttempts;
#endif
    const uint64_t reader_id = client.rob().dispatch_id();
    if (!multi_dispatch_attempt<false>(*loop.srv_, *loop.self_, loop.scatter_pool_, client,
            op, state, reader_id, loop.touched_, loop.touched_list_,
            loop.ntouched_, [&] {
                if (loop.climon_local_trackers_) loop.tracking_prepare_multi(client, *state);
                client.atomic_group_started();
                order::mark_barrier(op);
                client.rob().publish();
            })) return true;
#if TOMO_STRICT_BUILD
    strict_census_barrier_raise(*loop.srv_, *state);
#endif
    loop.self_->note_command(op.spec->id);
    loop.flip_fingerprint_note(*op.spec, op);
    client.advance_parse(consumed);
    ++loop.self_->sig().ops;
#ifndef TOMO_STRICT4MK_NC_CONNECTION_HOLD
    if (keyed)
        session->strict_hold_op = reader_id;  // younger frames on other keys proceed
    else
#endif
        loop.barrier_arm(&client, BarrierOwner::Exec);
    loop.mark_active(&client);
    return true;
}

// A blocking XREAD readiness observation chooses its resolved cursors; the
// resumed command must recollect ALL streams at one instant. Keeping one old
// wake payload while gathering its peers at a newer cut can tear an atomic unit.
bool strict_blocking_read_dispatch(Server& server, ThreadCtx& self, Ring& ring, Client& client,
                                  Op& op, uint64_t id, BlockingState& block, ScatterArenaPool& pool) {
    auto* session = ensure_multi_session(client);
    if (!session) return false;
    // F6: reuse only this blocked op's own unpublished state.
    strict_pending_discard_mismatch(client, 2, id);
    auto* state = session->pending;
    if (!state) {
        state = allocate_state(server, client, self.id(), MultiStateKind::Execute);
        if (!state) return false;
        state->strict_single_reply = true;
        state->strict_pending_kind = 2;
        state->strict_pending_op = id;
        try {
            std::vector<std::string> args{"XREAD"};
            if (block.count) { args.push_back("COUNT"); args.push_back(std::to_string(block.count)); }
            args.push_back("STREAMS");
            for (const auto& key : block.keys) args.push_back(key.key);
            for (const auto& key : block.keys)
                args.push_back(std::to_string(key.cursor.ms) + "-" + std::to_string(key.cursor.seq));
            Op normalized; normalized.spec = op.spec;
            for (const auto& arg : args)
                if (!normalized.push_arg(Slice(arg.data(), arg.size()))) throw std::bad_alloc();
            MultiQueuedCommand queued;
            if (!queued_copy(normalized, queued)) throw std::bad_alloc();
            std::vector<MultiQueuedCommand> queue; queue.push_back(std::move(queued));
            if (!prepare_commands(server, *state, queue)) throw std::bad_alloc();
        } catch (const std::bad_alloc&) {
            destroy_multi_state(state); return false;
        }
        const auto count = state->shards.size();
        state->watch_pending.store(count); state->lists_pending.store(count); state->tasks_pending.store(count);
        session->pending = state;
    }
    bool touched[kMaxThreads] = {}; uint32_t list[kMaxThreads], count = 0;
    if (!multi_dispatch_attempt<false>(server, self, pool, client, op, state, id,
            touched, list, count, [&] {
                state->strict_blocking_origin = &block;
                block.phase.store(BlockingPhase::Transferred, std::memory_order_release);
                client.atomic_group_started();
            })) return false;
    for (uint32_t i = 0; i < count; ++i)
        server.thread(list[i]).flush_task_notify(self.id(), ring, self.sig());
    return true;
}

void strict_finish_blocking_read(MultiExecState& state, Client& client) {
    if (!state.strict_blocking_origin) return;
    // Reuse the existing Blocking barrier, count and lifetime release.
    ScatterState release;
    release.blocking_origin = std::exchange(state.strict_blocking_origin, nullptr);
    blocking_scatter_retire(*state.server, client, release);
}
#endif

void multi_retire_entry(IoLoop& loop, Client& client, Op& op) {
    command_set_local_context(&client, loop.self_);
    snapshot_bind_io(loop.self_, &loop.ring_);
    if (client.is_tls()) {
        auto* state = static_cast<MultiExecState*>(op.multi_state());
        if (state)
            for (const auto& command : state->commands) {
                ScatterState* scatter = command->scatter;
                if (!scatter || scatter->kind != Kind::Mget || !scatter->values) continue;
                for (uint32_t i = 0; i < scatter->key_count; i++) {
                    ValueSlot& slot = scatter->values[i];
                    if (slot.kind != ValueKind::Borrow) continue;
                    loop.queue_borrow_release(slot.shard, slot.ptr);
                    loop.wb_.note_zc_suppressed_tls();
                    slot.kind = ValueKind::Nil;
                }
            }
    }
    // RELEASE THE CUT ONLY AFTER THE LAST FRAGMENT HAS ANSWERED. Retirement is that moment: the
    // final reply is assembled once every participating owner has reported, and this is the one
    // retire path a published transaction takes (io_loop.h routes op.has_multi_state() here). The
    // state object is still alive -- multi_retire below is what releases or defers it.
    if (auto* cut = static_cast<MultiExecState*>(op.multi_state())) {
        if (__builtin_expect(cut->snapshot_registered, false))
            loop.scatter_pool_.unregister_snapshot(*loop.srv_, cut, loop.self_->id());
    }
    multi_retire(client, op, loop.multi_deferred_);
    loop.climon_refresh_armed();
    snapshot_bind_io(nullptr, nullptr);
    command_set_local_context(nullptr, nullptr);
}

uint32_t multi_owner_reap_entry(IoLoop& loop) { return multi_reap_deferred(loop.multi_deferred_); }

namespace {
MultiExecState* multi_rebuild_attempt(MultiExecState& previous) {
    Server& server = *previous.server;
    auto* next = allocate_state(server, *previous.client, previous.owner_io,
                                MultiStateKind::Execute, previous.decision.age_ns);
    if (!next) return nullptr;
    try {
        std::vector<MultiQueuedCommand> queue;
        queue.reserve(previous.commands.size());
        // Old child Ops and the replacement retain the immutable arena generation
        // until their independent record-retirement fences complete.
        for (const auto& command : previous.commands) queue.push_back(command->queued);
        next->watched = previous.watched;
#if TOMO_STRICT_BUILD
        if (previous.strict_reads) {
            next->strict_reads_spare = std::move(previous.strict_reads);
            next->strict_reads_spare_capacity = previous.strict_reads_capacity;
            previous.strict_reads_capacity = 0;
        }
        // BUGS15: a standalone RANDOMKEY whose probe missed tries another drawn owner while its
        // attempts are optimistic; the claimed attempt is the census (full walk, nil if empty).
        const bool random_probe_retry =
            previous.strict_single_reply && previous.commands.size() == 1 &&
            previous.commands[0]->scatter && previous.commands[0]->op &&
            previous.commands[0]->scatter->kind == Kind::RandomKey &&
            previous.attempt + 1 < order::kReadCollectAttempts;
        StrictRandomProbeScope random_probe(
            random_probe_retry ? strict_random_probe_pick(server, *previous.commands[0]->op) : -1);
#endif
        if (!prepare_commands(server, *next, queue)) throw std::bad_alloc();
        for (const auto& key : next->watched) add_state_shard(*next, key.shard);
        if ((!next->write_keys.empty() || next->database_publish) && server.aof().recording()) {
            std::vector<uint32_t> participants;
            for (const auto& write : next->write_keys)
                if (contains_shard(next->shards, write.shard)) participants.push_back(write.shard);
            if (next->database_publish) participants.push_back(0);
            if (!participants.empty()) {
                next->aof_group =
                    aof_create_group(server.aof(), participants, next->origin_conn_id);
                if (!next->aof_group) throw std::bad_alloc();
            }
        }
    } catch (const std::bad_alloc&) {
        destroy_multi_state(next);
        return nullptr;
    }
    next->decision.age_ns = previous.decision.age_ns;
    next->decision.age_io = previous.decision.age_io;
    next->decision.age_seq = previous.decision.age_seq;
    next->attempt = previous.attempt + 1;
#if TOMO_STRICT_BUILD
    // STRICT11INFO: a held census barrier count moves to the next attempt of the same reader (the
    // retry lane raises one after the next attempt is published, strict_census_barrier_raise).
    next->census_barrier.store(previous.census_barrier.exchange(false, std::memory_order_acq_rel),
                               std::memory_order_relaxed);
    next->strict_single_reply = previous.strict_single_reply;
    next->strict_blocking_origin = previous.strict_blocking_origin;
    next->strict_lean_fallback = previous.strict_lean_fallback;
    next->strict14_window_inherited = previous.strict14_window_inherited;
#endif
    next->exec_op_id = previous.exec_op_id;
    next->watch_generation = previous.watch_generation;
#if TOMO_STRICT_BUILD
    next->reset_watch = previous.reset_watch;
#else
    next->reset_watch = true;
#endif
    next->final_reply = MultiFinalReply::Exec;
    const auto count = static_cast<uint32_t>(next->shards.size());
    next->watch_pending.store(count, std::memory_order_relaxed);
    next->lists_pending.store(count, std::memory_order_relaxed);
    next->tasks_pending.store(count, std::memory_order_relaxed);
    return next;
}
}

void multi_bind_retry_lane(Server& server, uint32_t io) {
    auto& lane = server.multi_retry_lane(io);
    multi_retry_signal.pending.store(false, std::memory_order_relaxed);
    lane.signal.store(&multi_retry_signal.pending, std::memory_order_seq_cst);
    if (lane.head.load(std::memory_order_seq_cst))
        multi_retry_signal.pending.store(true, std::memory_order_release);
}

__attribute__((noinline, cold)) void multi_retry_lane_note_pending() {
    multi_retry_signal.pending.store(true, std::memory_order_release);
}

void multi_io_child_completed(void* raw) {
    multi_enqueue_retry(*static_cast<MultiExecState*>(raw));
}

bool multi_exec_io_commands(IoLoop& loop, MultiExecState& state) {
#if TOMO_STRICT_BUILD
    // STRICTFIX8 3(c): the IO phase reveals the committed unit's writes: a PUBLISH is causally
    // after every write before it in the transaction, and the tracking chains below invalidate its
    // keys. The unit decided at its ticket, but M covers that ticket only later, and until then a
    // reader resolves without the writes: a subscriber that receives the message and then reads
    // would miss them (MP over pub/sub), and a tracker invalidated now could re-read the old value
    // and keep it. Start no IO effect before M covers the ticket. The retry lane polls: requeue
    // (counted as IO work, so the loop does not park on its own inbox) until M passes it.
    if (state.io_cursor < state.commands.size()) {
        const uint64_t ticket = state.decision.epoch.load(std::memory_order_acquire);
        if (ticket && ticket != kAtomicCancelledEpoch && state.server->atomic_snapshot() < ticket) {
            multi_enqueue_retry(state);
            return false;
        }
    }
#endif
    auto wb_slow = loop.wb_slow_scope(state.io_cursor < state.commands.size());
    // Reuse the post-commit publication phase. Subscription homes acknowledge
    // each child before the next IO effect starts, while EXEC retains its ROB
    // slot and connection barrier. No child publishes a second ROB slot.
    Client& client = *state.client;
    while (state.io_cursor < state.commands.size()) {
        auto& command = *state.commands[state.io_cursor];
        // Data children have committed, but their buffered keyspace events
        // must see the subscription set at their own child position. Join
        // that delivery before applying the next subscription change.
        if (auto chain =
                notify_multi_before(*state.server, state.notify.load(std::memory_order_acquire),
                                    command.notify_order_base)) {
            chain->completed = multi_io_child_completed;
            chain->completion = &state;
            loop.pubsub_notification_enqueue(std::move(chain));
            return false;
        }
        if (state.server->cfg().strict_order) {
            notify_tracking_commit(client.rob().at(state.exec_op_id));
            // Retire this child's tracking read receipt at its program position.
            // A later child write must invalidate that enrollment before PUBLISH.
            if (clientcompat_post())
                loop.tracking_retire_exec_read(client, *command.op,
                    state.notify.load(std::memory_order_acquire), command.notify_order_base, true);
            if (auto chain = notify_tracking_multi_chain(
                    state.notify.load(std::memory_order_acquire), client.id(), command.notify_order_base)) {
                chain->completed = multi_io_child_completed;
                chain->completion = &state;
                loop.pubsub_notification_enqueue(std::move(chain));
                return false;
            }
        }
        ++state.io_cursor;
        if (command.kind == MultiCommandKind::Ping) {
            // Ownerless PING replies were prepared before the IO effects.
            // RESP2 observes subscription changes at this child position.
            if (client.subscriber_mode() && !command.op->resp3()) {
                command.op->clear_reply();
                loop.pubsub_reply_ping(*command.op);
            }
            continue;
        }
        if (command.kind != MultiCommandKind::IoLocal || command.io_effect_done) continue;
        Op& child = *command.op;
        const auto verb = command.queued.verb;
        command.io_effect_done = true;
        if (multi_subscription(verb)) {
            if (verb == MultiVerb::V_ssubscribe) {
                reply_err(child.sink(), "ERR SSUBSCRIBE isn't allowed for a DENY BLOCKING client");
                continue;
            }
            const bool pattern =
                verb == MultiVerb::V_psubscribe || verb == MultiVerb::V_punsubscribe;
            const bool subscribe =
                verb == MultiVerb::V_subscribe || verb == MultiVerb::V_psubscribe;
            if (subscribe && state.server->acl_active() &&
                !acl_pubsub_channel_entry(client, child, pattern, *loop.self_))
                continue;
            if (loop.pubsub_start_modify(&client, child, pattern, subscribe,
                                         verb == MultiVerb::V_sunsubscribe, &state,
                                         state.exec_op_id) == IoLoop::PubSubStartResult::Async)
                return false;
        } else if (verb == MultiVerb::V_publish || verb == MultiVerb::V_spublish) {
            auto chain = std::make_shared<PubSubNotificationChain>();
            chain->items.push_back(PubSubNotificationItem{std::string(command.queued.argv[1]),
                                                          std::string(command.queued.argv[2]), &child,
                                                          verb == MultiVerb::V_spublish});
            chain->completed = multi_io_child_completed;
            chain->completion = &state;
            loop.pubsub_notification_enqueue(chain);
            return false;
        } else {
            command_set_local_context(&client, loop.self_);
            if (verb == MultiVerb::V_acl)
                acl_command_entry(loop, client, child);
            else if (child.cmd_name().eq_icase("client") &&
                     loop.tracking_client_subcommand(&client, child) !=
                         IoLoop::ClimonStartResult::NotHandled) {
            } else if (!command_client_pause(*state.server, child, state.now_cut_mono_ms,
                                             loop.self_->id()))
                child.spec->handler(state.server->shard(0), child);
            command_set_local_context(nullptr, nullptr);
        }
    }
    return true;
}

template <bool IofusedPrivateQueue>
__attribute__((noinline)) uint32_t multi_owner_pass_entry_impl(IoLoop& loop) {
    uint32_t work = 0;
    // Reset before the acquire/release exchange. A producer after the exchange
    // acquires this reset before setting the signal; an earlier node is drained.
    multi_retry_signal.pending.store(false, std::memory_order_release);
    auto& inbox = loop.srv_->multi_retry_lane(loop.self_->id()).head;
    if (__builtin_expect(inbox.load(std::memory_order_relaxed) != nullptr, false)) {
        MultiRetryNode* stack = inbox.exchange(nullptr, std::memory_order_acq_rel);
        MultiRetryNode* pending = nullptr;
        while (stack) {
            auto* next = stack->next;
            stack->next = pending;
            pending = stack;
            stack = next;
        }
        while (pending) {
            auto* node = pending;
            pending = node->next;
#if TOMO_STRICT_BUILD
            if (node->kind == MultiRetryNode::Kind::StrictLean) {
                strict_lean_fallback(loop, *static_cast<ScatterState*>(node->unit));
                ++work;
                continue;
            }
            if (node->kind == MultiRetryNode::Kind::StrictLeanRound2) {
                strict14_round2_io(loop, *static_cast<ScatterState*>(node->unit));
                ++work;
                continue;
            }
#endif
            if (node->kind == MultiRetryNode::Kind::Group) {
                auto& previous = *static_cast<ScatterState*>(node->unit);
                const auto& attempt = *previous.group_attempt();
                Client* client = attempt.script_front_waiting ? attempt.script_front_task.client
                                                             : previous.commit_client;
                if (attempt.script_front_waiting)
                    script_front_resume<IofusedPrivateQueue>(
                        *loop.srv_, *loop.self_, loop.ring_, previous,
                        client->rob().at(attempt.script_front_task.op_id));
                else if (previous.kind == Kind::Script)
                    script_escalate_redispatch<IofusedPrivateQueue>(
                        *loop.srv_, *loop.self_, loop.ring_, loop.scatter_pool_, previous);
                else
                    txn_group_redispatch<IofusedPrivateQueue>(*loop.srv_, *loop.self_, loop.ring_,
                                                              loop.scatter_pool_, previous);
                // A redispatch may finish the command here (an error reply): serve it now, not
                // at the every-64th-pass backstop. An empty serve costs one visit.
                if (!client->dead()) loop.enqueue_serve(client);
                loop.mark_active(client);
                ++work;
                continue;
            }
            auto* previous = static_cast<MultiExecState*>(node->unit);
            // The IO's existing park decision consumes this hook's work count.
            // A held/requeued attempt is still work: returning zero can park
            // with the only retry already in our own inbox and nobody left to wake us.
            ++work;
            Client& client = *previous->client;
            Op& op = client.rob().at(previous->exec_op_id);
#if TOMO_STRICT_BUILD
            if (previous->strict_blocking_repark) {
                try { loop.multi_deferred_.reserve(loop.multi_deferred_.size() + 1); }
                catch (const std::bad_alloc&) { multi_enqueue_retry(*previous); continue; }
                if (previous->snapshot_registered)
                    loop.scatter_pool_.unregister_snapshot(*loop.srv_, previous, loop.self_->id());
                auto* block = std::exchange(previous->strict_blocking_origin, nullptr);
                op.clear_reply(); op.attach_blocking_state(block);
                block->phase.store(BlockingPhase::RemapRequested, std::memory_order_release);
                client.atomic_group_finished();
                release_admission(*previous); previous->retired = true;
                if (multi_records_done(*previous)) destroy_multi_state(previous);
                else loop.multi_deferred_.push_back(previous);
                loop.mark_active(&client);
                continue;
            }
#endif
            if (previous->finalized.load(std::memory_order_acquire) && !previous->doomed) {
                if (previous->has_subscription || loop.srv_->cfg().strict_order) {
                    if (multi_exec_io_commands(loop, *previous)) {
                        op.state.store(OpState::Done, std::memory_order_release);
                        loop.enqueue_serve(&client);  // mark_active alone waits for the backstop
                        loop.mark_active(&client);
                    }
                    continue;
                }
                if (!previous->publication_started) {
                    std::shared_ptr<PubSubNotificationChain> chain;
                    try {
                        chain = std::make_shared<PubSubNotificationChain>();
                        for (const auto& command : previous->commands) {
                            if (command->kind != MultiCommandKind::IoLocal ||
                                !((command->queued.verb == MultiVerb::V_publish) ||
                                  (command->queued.verb == MultiVerb::V_spublish)))
                                continue;
                            chain->items.push_back(PubSubNotificationItem{
                                std::string(command->queued.argv[1]), std::string(command->queued.argv[2]), command->op.get(),
                                (command->queued.verb == MultiVerb::V_spublish)});
                        }
                        chain->completed = [](void* context) {
                            multi_enqueue_retry(*static_cast<MultiExecState*>(context));
                        };
                        chain->completion = previous;
                    } catch (const std::bad_alloc&) {
                        // No publication was queued; retain this already committed
                        // attempt until the IO can allocate its one effect batch.
                        multi_enqueue_retry(*previous);
                        continue;
                    }
                    // Enqueue can start publishing immediately. Its allocation
                    // failures follow the existing pub/sub policy; they must
                    // never be mistaken for an unqueued batch and replayed.
                    previous->publication_started = true;
                    loop.pubsub_notification_enqueue(chain);
                } else {
                    op.state.store(OpState::Done, std::memory_order_release);
                    loop.enqueue_serve(&client);  // mark_active alone waits for the backstop
                    loop.mark_active(&client);
                }
                ++work;
                continue;
            }
            if (client.closing() || client.dead()) {
                previous->decision.aborted.store(true, std::memory_order_release);
                if (auto* session = ensure_multi_session(client))
                    session->watched = std::move(previous->watched);
                multi_close_entry(loop, client);
                op.state.store(OpState::Done, std::memory_order_release);
                loop.mark_active(&client);
                ++work;
                continue;
            }
            if (loop.srv_->txn_retry_held(&previous->retry) ||
                now_ns() < previous->retry_after_ns) {
                multi_enqueue_retry(*previous);
                continue;
            }
            // No owner can still read P. Release its cleanup pin before asking
            // for N's slot, or eight cancelled cut holders deadlock the window.
            if (previous->snapshot_registered)
                loop.scatter_pool_.unregister_snapshot(*loop.srv_, previous, loop.self_->id());
            MultiExecState* next = multi_rebuild_attempt(*previous);
            if (!next) {
                previous->retry_after_ns = now_ns() + 1000000;
                multi_enqueue_retry(*previous);
                continue;
            }
            try {
                loop.multi_deferred_.reserve(loop.multi_deferred_.size() + 1);
            } catch (const std::bad_alloc&) {
                destroy_multi_state(next);
                multi_enqueue_retry(*previous);
                continue;
            }
            next->admitted = previous->admitted;
            next->admission_generation = previous->admission_generation;
            previous->admitted = false;
            if (!multi_dispatch_attempt<IofusedPrivateQueue>(
                    *loop.srv_, *loop.self_, loop.scatter_pool_, client, op, next,
                    previous->exec_op_id, loop.touched_, loop.touched_list_, loop.ntouched_, [&] {
                        if (loop.climon_local_trackers_) {
                            loop.tracking_finish_multi(client, *previous, nullptr);
                            loop.tracking_prepare_multi(client, *next);
                        }
                    })) {
                previous->admitted = next->admitted;
                next->admitted = false;
                destroy_multi_state(next);
                multi_enqueue_retry(*previous);
                continue;
            }
#if TOMO_STRICT_BUILD
            strict_census_barrier_raise(*loop.srv_, *next);
#endif
            if (__builtin_expect(loop.srv_->latency_tracking(), false))
                for (size_t i = 0; i < previous->commands.size(); ++i)
                    latency_tracking_retry(*previous->commands[i]->op, *next->commands[i]->op);
            for (size_t i = 0; i < previous->commands.size(); ++i)
                next->commands[i]->slow_ns.fetch_add(
                    previous->commands[i]->slow_ns.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
            previous->watched.clear();
#if TOMO_STRICT_BUILD
            previous->strict_blocking_origin = nullptr; // ownership moved only after publication
#endif
            previous->retired = true;
            loop.multi_deferred_.push_back(previous);
            loop.srv_->note_txn(loop.self_->id(), TxnCounter::Retries);
            loop.flush_ifid_posts();
            loop.mark_active(&client);
            ++work;
        }
    }
    while (!loop.pending_multi_cleanups_.empty()) {
        MultiExecState* state = loop.pending_multi_cleanups_.front();
        uint32_t needed[kMaxThreads] = {};
        const uint32_t count = multi_dispatch_count(state);
        for (uint32_t i = 0; i < count; i++)
            needed[loop.srv_->worker_of_shard(multi_dispatch_shard(state, i))]++;
        bool room = true;
        for (uint32_t tid = 0; tid < loop.srv_->nthreads(); tid++) {
            if (!needed[tid]) continue;
            ThreadCtx& owner = loop.srv_->thread(tid);
            const uint32_t free_slots = [&] {
                if constexpr (IofusedPrivateQueue)
                    return owner.iofused_task_free_slots(loop.self_->id());
                else
                    return owner.task_free_slots(loop.self_->id());
            }();
            if (free_slots < needed[tid]) {
                room = false;
                break;
            }
        }
        if (!room) break;
        // The last owner task of an ownerless unit destroys it (multi_execute_task's tail), so
        // the state is marked published before the first task can be seen, never after.
        multi_internal_dispatch_started(state);
        for (uint32_t i = 0; i < count; i++) {
            const int32_t sid = multi_dispatch_shard(state, i);
            ThreadCtx& owner = loop.srv_->thread(loop.srv_->worker_of_shard(sid));
            const Task task = multi_make_task(nullptr, UINT64_MAX, sid, state);
            const bool posted = [&] {
                if constexpr (IofusedPrivateQueue)
                    return owner.post_iofused_task(loop.self_->id(), task, loop.ring_,
                                                   loop.self_->sig());
                else
                    return owner.post_task(loop.self_->id(), task, loop.ring_, loop.self_->sig());
            }();
            if (!posted) std::abort();
        }
        loop.pending_multi_cleanups_.pop_front();
        work++;
    }
    return work;
}

uint32_t multi_owner_pass_entry(IoLoop& loop) {
    uint32_t work = multi_owner_reap_entry(loop);
    // Keep allocation, posting and their large stack frame off an empty pass.
    if (__builtin_expect(multi_retry_signal.pending.load(std::memory_order_relaxed), false) ||
        !loop.pending_multi_cleanups_.empty())
        work += multi_owner_pass_entry_impl<false>(loop);
    return work;
}

void multi_close_entry(IoLoop& loop, Client& client) {
    // A pinned close refuses a reversible FLIP before any cleanup is prepared.
    // After commitment the same pin defers cleanup until Idle. Keep this cold:
    // the ordinary command dispatch and close_client bodies gain no instruction.
#if TOMO_SPLIT_BUILD
    if (loop.flip_close_pin_ && loop.flip_session_close_held()) return;
#endif
    // AT4.12: leave the per-IO script FIFO here. close_client calls this on EVERY non-dead entry,
    // before mark_dead; QUIT, CLIENT KILL of self and the parse-error/receive-limit arms mark the
    // connection closing first and reach close_client later from flush_ready, so a removal under
    // close_client's !closing() block would free such a member with its pointer still queued.
    // Living in this out-of-line function keeps close_client, which the IO templates inline into
    // parse_and_dispatch, byte-identical to PRE. A no-op for a connection that never queued.
    // Script routing metadata and its scatter pointer are IO-published and remain stable
    // until retirement. Publish close without reading IO-owned Client flags on a peer EX.
    for (uint64_t id = client.rob().flush_id(); id < client.rob().dispatch_id(); ++id) {
        Op& op = client.rob().at(id);
        if (op.spec && (op.spec->flags & CmdFlags::ScriptRoute))
            if (auto* state = op.scatter_state()) script_front_cancel(*state);
    }
    script_window_forget(*loop.srv_, loop.self_->id(), client);
    if (MultiExecState* cleanup = multi_prepare_close(*loop.srv_, client, loop.self_->id()))
        loop.pending_multi_cleanups_.push_back(cleanup);
}

static void multi_shutdown_attempt(MultiExecState* state, ScatterArenaPool& pool,
                                   std::vector<MultiExecState*>& deferred) {
    uint64_t undecided = 0;
    if (state->decision.epoch.compare_exchange_strong(undecided, kAtomicCancelledEpoch,
                                                      std::memory_order_relaxed)) {
        state->decision.aborted.store(true, std::memory_order_relaxed);
        abort_multi_children(*state);
        aof_abort_group(state->aof_group);
    }
    for (const MultiWatchedKey& watched : state->watched)
        state->server->shard(watched.shard)
            .watch_remove(
                Slice(watched.key.data(), static_cast<uint32_t>(watched.key.size()), watched.ns),
                state->client, state->watch_generation);
    for (int32_t sid : state->shards)
        state->server->shard(sid).watch_finish_unit(state->claims[state->slot(sid)], state);
    if (state->snapshot_registered)
        pool.unregister_snapshot(*state->server, state, state->owner_io);
    if (!state->published) clear_unpublished_multi_record_refs(*state);
    Op& op = state->client->rob().at(state->exec_op_id);
    if (op.multi_state() != state) std::abort();
    op.detach_scatter_state();
    op.state.store(OpState::Done, std::memory_order_relaxed);
    state->client->atomic_group_finished();
    release_admission(*state);
    state->retired = true;
    if (multi_records_done(*state))
        destroy_multi_state(state);
    else
        deferred.push_back(state);
}

void multi_shutdown_entry(IoLoop& loop) {
    if (loop.srv_ && loop.self_) {
        // Every producer is joined and the store records have drained. Only
        // completed attempts remain in this IO-owned retry inbox.
        auto* pending = loop.srv_->multi_retry_lane(loop.self_->id())
                            .head.exchange(nullptr, std::memory_order_relaxed);
        while (pending) {
            auto* node = pending;
            pending = node->next;
#if TOMO_STRICT_BUILD
            if (node->kind == MultiRetryNode::Kind::StrictLean
                || node->kind == MultiRetryNode::Kind::StrictLeanRound2  // STRICT14: round 2 owed
            ) {
                // MKOPT: a lean reader handed over for its fallback; nothing will run it now.
                auto& lean = *static_cast<ScatterState*>(node->unit);
                Op& op = lean.strict_lean->client->rob().at(lean.strict_lean->op);
                op.detach_scatter_state();
                op.state.store(OpState::Done, std::memory_order_relaxed);
                xshard_destroy(&lean, loop.scatter_pool_, loop.self_->id());
                continue;
            }
#endif
            if (node->kind == MultiRetryNode::Kind::Group) {
                txn_group_shutdown(*static_cast<ScatterState*>(node->unit), loop.scatter_pool_);
                continue;
            }
            multi_shutdown_attempt(static_cast<MultiExecState*>(node->unit), loop.scatter_pool_,
                                   loop.multi_deferred_);
        }
        multi_owner_reap_entry(loop);
    }
    for (MultiExecState* state : loop.pending_multi_cleanups_) multi_abandon_unpublished(state);
    loop.pending_multi_cleanups_.clear();
}

uint32_t multi_dispatch_count(const MultiExecState* state) {
    return state ? static_cast<uint32_t>(state->shards.size()) : 0;
}

int32_t multi_dispatch_shard(const MultiExecState* state, uint32_t index) {
    return state && index < state->shards.size() ? state->shards[index] : -1;
}

void multi_dispatch_started(Client& client, MultiExecState* state) {
    if (!state) return;
    if (state->published) std::abort();
    // Internal owner drivers may have prepared sentinels already. The public
    // dispatch boundary must also support callers that leave preparation to us,
    // without counting any owner twice. Initialization itself stays one-shot.
    if (!state->record_refs_precounted) initialize_multi_owner_record_refs(*state);
    state->published = true;
    MultiSession* session = client.multi_session();
    if (session && session->pending == state) session->pending = nullptr;
}

void multi_internal_dispatch_started(MultiExecState* state) {
    if (state) state->published = true;
}

void multi_abandon_unpublished(MultiExecState* state) {
    if (!state || state->published) return;
    clear_unpublished_multi_record_refs(*state);
    destroy_multi_state(state);
}

bool multi_task_tagged(const Task& task) {
    return (reinterpret_cast<uintptr_t>(task.scatter) & kMultiTaskTag) != 0;
}

bool multi_task_connection_barrier(const Task& task) {
    const auto& state = *reinterpret_cast<const MultiExecState*>(
        reinterpret_cast<uintptr_t>(task.scatter) & ~kMultiTaskTag);
    if (state.database_publish || state.kind == MultiStateKind::Close) return false;
    constexpr uint32_t global = CmdFlags::Admin | CmdFlags::AllShards |
        CmdFlags::ConfigRoute | CmdFlags::PubSub | CmdFlags::FlipAsync;
    for (const auto& command : state.commands)
        if (!command->queued.spec || (command->queued.spec->flags & global)) return false;
    return true;
}

// A posted task pins this attempt until its owner completes. IO retries build a
// replacement only after all old tasks finish; no claim bytes are read from a child
// ScatterState, whose groups can change while other shard tasks wait at a barrier.
uint32_t multi_weave_keys(const Task& task, int32_t shard, WeaveKey* out, uint32_t cap, bool* keyless) {
    const auto* state = reinterpret_cast<const MultiExecState*>(
        reinterpret_cast<uintptr_t>(task.scatter) & ~kMultiTaskTag);
    if (state->kind != MultiStateKind::Execute || shard < 0 ||
        state->decision.aborted.load(std::memory_order_acquire)) {
        if (keyless) *keyless = true;
        return 0;
    }
    const auto slot = state->slot(shard);
    // These two fields have exactly one writer: this shard's owner. Hint arrival
    // once, not each continuation of placement/execution/finalization.
    if (state->watch_shard_done[slot] || (state->execution_noted[slot] & 4u)) {
        if (keyless) *keyless = true;
        return 0;
    }
    uint32_t n = 0;
    for (const auto& claim : state->claims[slot]) {
        if (n == cap) break;
        if (claim.key.empty()) continue; // whole-shard dependency has no probe key
        if (out) out[n] = {claim.hash, claim.key.slice(), 0, false, true};
        ++n;
    }
    return n;
}

bool multi_task_owns_epoch(const Task& task, const void* group_epoch) {
    const uintptr_t tagged = reinterpret_cast<uintptr_t>(task.scatter);
    const auto* state = reinterpret_cast<const MultiExecState*>(tagged & ~kMultiTaskTag);
    return state && multi_state_owns_epoch(*state, group_epoch);
}
#if TOMO_STRICT_BUILD
bool multi_task_strict_lean_fallback(const Task& task) {
#ifdef TOMO_MKOPTFIX_NC_OWN_PARK
    (void)task;
    return false;  // negative-control: the claim fallback keeps the own-undecided park
#else
    const uintptr_t tagged = reinterpret_cast<uintptr_t>(task.scatter);
    const auto* state = reinterpret_cast<const MultiExecState*>(tagged & ~kMultiTaskTag);
    return state && state->strict_lean_fallback;
#endif
}
#endif

// INFO atomic_exec_order_late. Defined HERE, outside this file's anonymous namespace, because
// t_server.cc calls it through multi.h: inside, it would be internal-linkage and the reference
// from the other translation unit would not resolve.
uint64_t multi_exec_order_late() { return g_exec_order_late.load(std::memory_order_relaxed); }

Task multi_make_task(Client* client, uint64_t op_id, int32_t shard, MultiExecState* state) {
    const uintptr_t tagged = reinterpret_cast<uintptr_t>(state) | kMultiTaskTag;
    return Task{client, op_id, shard, reinterpret_cast<ScatterState*>(tagged)};
}

bool multi_aof_emit_fragment(MultiExecState& state, Shard& shard) {
    if (!state.aof_group) return true;
    uint8_t& done = state.aof_shard_done[state.slot(static_cast<uint32_t>(shard.id()))];
    if (done) return true;
    uint32_t count = 0;
    for (const MultiWriteKey& write : state.write_keys) count += write.shard == shard.id();
    if (shard.id() == 0 && state.database_publish) ++count;
    if (!count) {
        done = 1;
        return true;
    }
    AofProducer& producer = shard.store().aof();
    if (!producer.begin_group(state.aof_group)) return false;
    // Runtime-error children keep any already-installed candidates private under their own abort
    // word. The physical table head may therefore be a rejected RENAMENX source tombstone. Resolve
    // the transaction's own overlay and record its LOGICAL final image, which skips that child but
    // still sees successful private candidates from the same connection.
    shard.store().atomic_set_read_context(UINT64_MAX, state.origin_conn_id);
    bool ok = true;
    if (shard.id() == 0 && state.database_publish)
        ok &= producer.record_group_database_map(state.database_publish->data());
    for (const MultiWriteKey& write : state.write_keys) {
        if (write.shard != shard.id()) continue;
        const Slice key(write.key.data(), static_cast<uint32_t>(write.key.size()), write.ns);
        ok &= producer.record_group_visible_post_image(shard.store(), write.hash, key);
    }
    shard.store().atomic_clear_read_epoch();
    ok &= producer.finish_group();
    done = 1;
    return ok;
}

bool multi_task_markless(const Task& task) {
    const auto tagged = reinterpret_cast<uintptr_t>(task.scatter);
    return reinterpret_cast<MultiExecState*>(tagged & ~kMultiTaskTag)->kind !=
           MultiStateKind::Execute;
}
bool multi_task_continuation(const Task& task) {
    const auto tagged = reinterpret_cast<uintptr_t>(task.scatter);
    const auto& state = *reinterpret_cast<MultiExecState*>(tagged & ~kMultiTaskTag);
    return state.kind != MultiStateKind::Execute ||
           state.watch_shard_done[state.slot(task.shard)] ||
           state.decision.aborted.load(std::memory_order_acquire);
}
bool txn_task_markless(const Task& task) {
    if (multi_task_tagged(task)) return multi_task_markless(task);
    if (!task.scatter) return false;
    const auto& state = *task.scatter;
    return !state.multi_child &&
           ((state.atomic_group && !state.group_attempt()) || state.kind == Kind::DebugReload ||
            state.kind == Kind::DebugLoadAof);
}

MultiOwnerRetryNode& multi_owner_retry_node(const Task& task) {
    const auto tagged = reinterpret_cast<uintptr_t>(task.scatter);
    auto& state = *reinterpret_cast<MultiExecState*>(tagged & ~kMultiTaskTag);
    return state.owner_retries[state.slot(task.shard)];
}

// Only the owner writes its own counters: a load and a store, never a locked add on the
// waiting path.
static inline void exec_wait_note(std::atomic<uint64_t>& counter) {
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

// Retry queues retain ownership/lifetime while the owner samples an existing
// release-published barrier word. No remote links or owner-private fields are read.
bool multi_exec_wait_ready(const Task& task, uint32_t owner, bool event) {
    auto& state = *reinterpret_cast<MultiExecState*>(
        reinterpret_cast<uintptr_t>(task.scatter) & ~kMultiTaskTag);
    auto& server = *state.server;
#ifdef TOMO_EXECWAIT_NO_GUARD
    return true;
#endif
    auto& counters = server.exec_poll_counters(owner);
    // Always let the normal dispatch path forward a stale route.
    if (server.worker_of_shard(task.shard) != owner) return true;
    const auto reason = static_cast<ExecPollWait>(state.owner_retries[state.slot(task.shard)].wait_reason);
    bool ready;
    switch (reason) {
    case ExecPollWait::Arrival:
        ready = state.watch_arrived.load(std::memory_order_acquire) == state.shards.size() ||
                state.decision.aborted.load(std::memory_order_acquire);
        break;
    case ExecPollWait::Placement:
        ready = state.watch_phase_done.load(std::memory_order_acquire);
        break;
    case ExecPollWait::Decision:
        ready = state.finalized.load(std::memory_order_acquire);
        break;
#if TOMO_STRICT_BUILD
    case ExecPollWait::Stage:
        // STRICT4MK: a participant parked at the certificate join is not re-run
        // every owner pass; the last collector/validator rings it.
        if (state.strict_reads) {
            const uint32_t slot = state.slot(task.shard);
            if (state.strict_reads[slot].collected) {
                ready = strict_multi_read_join_ready(state, slot);
                break;
            }
            // A cross-owner reader command finished on this owner and waits for
            // its other fragments: the last fragment rings the participants.
            const auto& list = state.shard_commands[slot];
            const uint32_t cursor = state.shard_cursors[slot];
            if (!state.decision.aborted.load(std::memory_order_acquire) && cursor < list.size()) {
                // Every kind publishes stage/finished and rings its participants
                // when the last fragment advances it (finish_command, Xshard).
                const MultiCommand& command = *state.commands[list[cursor]];
                const uint32_t stage = command.stage.load(std::memory_order_acquire);
                const uint8_t done =
                    command.shard_done[command.shard_done.size() == 1 ? 0 : task.shard];
                ready = command.finished.load(std::memory_order_acquire) || done != stage + 1;
                break;
            }
        }
        if (!event) exec_wait_note(counters.wait_backstops);
        return true;
#endif
    default:
        if (!event) exec_wait_note(counters.wait_backstops);
        return true;
    }
#ifdef TOMO_EXECWAIT_DROP_RELEASE
    ready = false;
#endif
#ifdef TOMO_EXECWAIT_BACKSTOP
    if (ready) {
        exec_wait_note(counters.wait_backstops);
        return true;
    }
#endif
    exec_wait_note(ready ? counters.wait_releases : counters.wait_skips);
    return ready;
}

// This snapshot reads only the running shard owner's fields. Shared publications
// by peers do not count as this task advancing. The command done bytes capture
// stage work even when the shard cursor has not moved yet.
struct ExecPollProgress {
    uint32_t cursor;
    uint64_t command_steps = 0;
    uint8_t watch, joined, noted;
    ExecPollProgress(const MultiExecState& state, uint32_t sid)
        : cursor(state.shard_cursors[state.slot(sid)]),
          watch(state.watch_shard_done[state.slot(sid)]),
          joined(state.execution_joined[state.slot(sid)]),
          noted(state.execution_noted[state.slot(sid)] & (4u | 16u)) {
        for (uint32_t index : state.shard_commands[state.slot(sid)]) {
            const auto& done = state.commands[index]->shard_done;
            command_steps += done[done.size() == 1 ? 0 : sid];
        }
    }
    bool operator==(const ExecPollProgress&) const = default;
};
struct ExecPollOff { void record(ExecPollWait) {} };
struct ExecPollObservation {
    MultiExecState& state;
    uint32_t sid, owner;
    bool resumed;
    ExecPollProgress before;
    ExecPollObservation(MultiExecState& s, uint32_t shard, uint32_t tid)
        : state(s), sid(shard), owner(tid),
          resumed(s.execution_noted[s.slot(shard)] & 32u), before(s, shard) {
        // Existing spare owner-local noted bit. Reset with the participant at admission.
        state.execution_noted[state.slot(sid)] |= 32u;
    }
    void record(ExecPollWait wait) {
#ifdef TOMO_EXECPOLL_DROP_OBSERVATION
        // Negative control: real tasks still finish, but the diagnostic must fail.
        return;
#endif
        const bool advanced = wait == ExecPollWait::Complete ||
                              !(before == ExecPollProgress(state, sid));
        state.server->exec_poll_counters(owner)
            .values[resumed][advanced][static_cast<unsigned>(wait)].fetch_add(
                1, std::memory_order_relaxed);
    }
};

// Pre-handler program-order holds share the same owner-local observation bit.
// The caller has already checked routing, so no foreign participant state is read.
void multi_exec_poll_dispatch_wait(const Task& task, uint32_t owner) {
    const auto tagged = reinterpret_cast<uintptr_t>(task.scatter);
    auto& state = *reinterpret_cast<MultiExecState*>(tagged & ~kMultiTaskTag);
    ExecPollObservation observation(state, task.shard, owner);
    observation.record(ExecPollWait::OlderUnit);
}

template <bool Arrival, bool Tracked>
__attribute__((noinline, cold)) static MultiTaskResult multi_execute_task_diagnostic(
    Server& server, const Task& task, Shard& shard, uint32_t owner_thread_id, uint32_t owner_domain,
    AofOwnerContext* aof_context, const MultiRetryPromoter* promoter) {
    constexpr bool Diagnostic = true;
#include "multi_execute.inc"
}

template <bool Arrival>
__attribute__((noinline, cold)) static MultiTaskResult multi_execute_task_tracked(
    Server& server, const Task& task, Shard& shard, uint32_t owner_thread_id, uint32_t owner_domain,
    AofOwnerContext* aof_context, const MultiRetryPromoter* promoter) {
    constexpr bool Tracked = true;
    constexpr bool Diagnostic = false;
#include "multi_execute.inc"
}

template <bool Arrival>
[[gnu::cold]] [[gnu::noinline]] MultiTaskResult multi_execute_task_mode(Server& server, const Task& task, Shard& shard,
                                   uint32_t owner_thread_id, uint32_t owner_domain,
                                   AofOwnerContext* aof_context,
                                   const MultiRetryPromoter* promoter) {
    if (__builtin_expect(server.debug_exec_poll(owner_thread_id), false)) {
        if (server.latency_tracking())
            return multi_execute_task_diagnostic<Arrival, true>(server, task, shard, owner_thread_id,
                                                       owner_domain, aof_context, promoter);
        return multi_execute_task_diagnostic<Arrival, false>(server, task, shard, owner_thread_id,
                                                    owner_domain, aof_context, promoter);
    }
    if (__builtin_expect(server.latency_tracking(), false))
        return multi_execute_task_tracked<Arrival>(server, task, shard, owner_thread_id, owner_domain,
                                          aof_context, promoter);
    constexpr bool Tracked = false;
    constexpr bool Diagnostic = false;
#include "multi_execute.inc"
}

#define TOMO_MULTI_ENTRY(name, arrival) \
MultiTaskResult name(Server& server, const Task& task, Shard& shard, \
                    uint32_t owner_thread_id, uint32_t owner_domain, \
                    AofOwnerContext* aof_context, const MultiRetryPromoter* promoter) { \
    return multi_execute_task_mode<arrival>(server, task, shard, owner_thread_id, \
                                            owner_domain, aof_context, promoter); \
}
#if TOMO_SPLIT_BUILD  // split executors (tomokv-split)
TOMO_MULTI_ENTRY(multi_execute_task_split, true)
#endif
#ifdef TOMO_EXECONEWAVE_RESTORE_ARRIVAL
TOMO_MULTI_ENTRY(multi_execute_task_fused, true)
#else
TOMO_MULTI_ENTRY(multi_execute_task_fused, false)
#endif
#undef TOMO_MULTI_ENTRY

MultiTaskResult multi_execute_task(Server& server, const Task& task, Shard& shard,
                                  uint32_t owner_thread_id, uint32_t owner_domain,
                                  AofOwnerContext* aof_context, const MultiRetryPromoter* promoter) {
#if TOMO_SPLIT_BUILD
    if (server.thread_mode() == ThreadMode::Fused)
        return multi_execute_task_fused(server, task, shard, owner_thread_id,
                                       owner_domain, aof_context, promoter);
    return multi_execute_task_split(server, task, shard, owner_thread_id,
                                   owner_domain, aof_context, promoter);
#else
    return multi_execute_task_fused(server, task, shard, owner_thread_id, owner_domain,
                                    aof_context, promoter);
#endif
}

void multi_retire(Client& client, Op& op, std::vector<MultiExecState*>& deferred) {
    auto* state = static_cast<MultiExecState*>(op.multi_state());
    if (!state) return;
    if (state->kind == MultiStateKind::Execute)
        if (auto* session = ensure_multi_session(client))
            session->last_attempts = state->attempt + 1;
    if (state->kind == MultiStateKind::Execute && state->final_reply == MultiFinalReply::Exec &&
        !state->watch_failed.load(std::memory_order_acquire) &&
        !state->decision.aborted.load(std::memory_order_acquire)) {
        // Connection-local handlers deliberately return to their owning IO thread.  This preserves
        // their thread-local client/snapshot context and keeps every shard-owning handler on EX.
        for (const auto& command : state->commands) {
            if (command->kind == MultiCommandKind::IoLocal && !command->io_effect_done &&
                !(state->publication_started &&
                  ((command->queued.verb == MultiVerb::V_publish) ||
                   (command->queued.verb == MultiVerb::V_spublish)))) {
                const uint64_t started = multi_slowlog_start(*state, state->owner_io);
                if (__builtin_expect(state->server->latency_tracking(), false)) {
                    LatencyTrackingScope latency(state->owner_io, *command->op);
                    if (!command_client_pause(*state->server, *command->op, state->now_cut_mono_ms,
                                              state->owner_io))
                        command->op->spec->handler(state->server->shard(0), *command->op);
                } else if (!command_client_pause(*state->server, *command->op,
                                                 state->now_cut_mono_ms, state->owner_io))
                    command->op->spec->handler(state->server->shard(0), *command->op);
                multi_slowlog_part(*command, started);
                multi_slowlog_finish(*state, *command, state->owner_io);
            }
            // Emit once, in EXEC order, after the logical transaction commits.
            // Wounded attempts contribute time but cannot leak log entries.
            multi_slowlog_record(*state, *command, state->owner_io);
        }
    }
    // A completed child can belong to an internally wounded attempt. Publish
    // samples only at logical EXEC retirement; retries transfer their active
    // slices to replacement children instead of incrementing call counts.
    if (__builtin_expect(state->server->latency_tracking(), false))
        for (const auto& command : state->commands)
            latency_tracking_retire(state->owner_io, *command->op);
    set_state_reply(*state, op);
#if TOMO_STRICT_BUILD
    strict_finish_blocking_read(*state, client);
#endif
    op.detach_scatter_state();
    client.atomic_group_finished();
    if (state->reset_watch) {
        client.next_watch_generation();
        client.clear_watch_dirty();
    }
    release_admission(*state);
    state->retired = true;
    if (multi_records_done(*state)) {
        destroy_multi_state(state);
        return;
    }
    try {
        deferred.push_back(state);
    } catch (const std::bad_alloc&) {
        // The record refs keep the state valid.  An allocation failure leaks one transaction state
        // rather than freeing epoch/abort words still named by shard-local MVCC entries.
    }
}

uint32_t multi_reap_deferred(std::vector<MultiExecState*>& deferred) {
    uint32_t reaped = 0;
    for (size_t i = 0; i < deferred.size();) {
        MultiExecState* state = deferred[i];
        if (!multi_records_done(*state)) {
            i++;
            continue;
        }
        destroy_multi_state(state);
        deferred[i] = deferred.back();
        deferred.pop_back();
        reaped++;
    }
    return reaped;
}

MultiExecState* multi_prepare_close(Server& server, Client& client, uint32_t owner_io) {
    MultiSession* session = client.multi_session();
    if (!session) return nullptr;
    if (session->pending && !session->pending->published) {
        MultiExecState* pending = session->pending;
        session->pending = nullptr;
        multi_abandon_unpublished(pending);
    }
    session->active = false;
    session->queue_error = false;
    session->clear_queue();
    if (session->watched.empty()) return nullptr;
    MultiExecState* state = prepare_unwatch_state(server, client, owner_io, *session,
                                                  MultiStateKind::Close, MultiFinalReply::Ok);
    return state;
}

void multi_session_destroy(MultiSession* session) {
    if (!session) return;
    if (session->pending && !session->pending->published)
        multi_abandon_unpublished(session->pending);
    delete session;
}

#if TOMO_STRICT_BUILD
bool multi_session_writes(const Client& client) {
    const auto* session = client.multi_session();
    if (!session) return false;
    for (const auto& queued : session->queue) {
        if (!queued.spec) continue;
        if (queued.spec->flags & CmdFlags::Write) return true;
        if ((queued.spec->flags & CmdFlags::ScriptRoute) &&
            std::strcmp(queued.spec->name, "EVAL_RO") &&
            std::strcmp(queued.spec->name, "EVALSHA_RO") &&
            std::strcmp(queued.spec->name, "FCALL_RO")) return true;
    }
    return false;
}
#endif

bool multi_session_active(const Client& client) {
    const MultiSession* session = client.multi_session();
    return session && session->active;
}

uint32_t multi_session_queue_size(const Client& client) {
    const MultiSession* session = client.multi_session();
    return session && session->active ? static_cast<uint32_t>(session->queue.size()) : 0;
}

uint32_t multi_session_watch_size(const Client& client) {
    const MultiSession* session = client.multi_session();
    if (!session) return 0;
    if constexpr (kSingleDatabase) return static_cast<uint32_t>(session->watched.size());
    // WATCH installs one alias per physical namespace for each (logical DB, key).
    // Exactly one alias has ns=0, even after SWAPDB; count that representative.
    return static_cast<uint32_t>(
        std::count_if(session->watched.begin(), session->watched.end(),
                      [](const MultiWatchedKey& watched) { return watched.ns == 0; }));
}

uint64_t multi_session_memory(const Client& client) {
    const MultiSession* session = client.multi_session();
    if (!session) return 0;
    uint64_t bytes = 0;
    for (const MultiQueuedCommand& command : session->queue)
        for (const auto arg : command.argv) bytes += arg.size();
    return bytes;
}

uint32_t multi_last_attempts(const Client& client) {
    const auto* session = client.multi_session();
    return session ? session->last_attempts : 0;
}

uint64_t multi_session_query_bytes(const Client& client) {
    const MultiSession* session = client.multi_session();
    return session ? session->query_bytes : 0;
}

namespace {

[[maybe_unused]] std::string watch_key_string(Slice key) { return database_owned_key(key); }

TxnKeyName watch_key_name(Slice key) {
    return TxnKeyName::borrowed(key, FlatStore::hash_key(key));
}

template <typename Fn>
void for_each_spec_key(Op& op, Fn&& fn) {
    // EVAL/FCALL's legacy registry range extends through ARGV so generic command metadata can
    // express a variable key count.  The numkeys field is the authoritative touched range: treating
    // trailing arguments as keys spuriously dirties an unrelated WATCH when a script command runs
    // between WATCH and EXEC.
    if (op.spec && (op.spec->flags & CmdFlags::ScriptRoute)) {
        uint32_t first = 0, count = 0;
        if (!command_script_key_range(op, first, count)) return;
        for (uint32_t i = 0; i < count; i++) fn(op.arg(first + i));
        return;
    }
    if (!op.spec || op.spec->first_key <= 0 || op.spec->key_step <= 0) return;
    const uint32_t last =
        op.spec->last_key < 0
            ? op.argc() - 1
            : std::min<uint32_t>(static_cast<uint32_t>(op.spec->last_key), op.argc() - 1);
    for (uint32_t arg = static_cast<uint32_t>(op.spec->first_key); arg <= last;
         arg += static_cast<uint32_t>(op.spec->key_step))
        fn(op.arg(arg));
}

}  // namespace

namespace {
struct TxnUnitView {
    std::atomic<TxnPhase>* phase;
    uint64_t age_ns;
    uint32_t age_io, age_seq;
};
TxnUnitView txn_unit_view(const Shard::WatchReservation& unit) {
    if (unit.unit_kind == 1) {
        auto& state = *static_cast<MultiExecState*>(const_cast<void*>(unit.token));
        auto& d = state.decision;
        return {&d.phase, d.age_ns, d.age_io, d.age_seq};
    }
    auto& state = *static_cast<ScatterState*>(const_cast<void*>(unit.token));
    auto& d = *state.group_attempt();
    return {&d.phase, d.age_ns, d.age_io, d.age_seq};
}
bool txn_version_before(const TxnUnitView& a, const TxnUnitView& b) {
    if (a.age_ns != b.age_ns) return a.age_ns < b.age_ns;
    if (a.age_io != b.age_io) return a.age_io < b.age_io;
    return a.age_seq < b.age_seq;
}
bool txn_reservation_live(const Shard::WatchReservation& r) {
    return r.entry_kind == 2 || (r.epoch && r.epoch->load(std::memory_order_acquire) == 0 &&
                                 !(r.aborted && r.aborted->load(std::memory_order_acquire)));
}
bool /* TOMO_TOOL_BIND txn_wound */ txn_wound(const Shard::WatchReservation& holder, Shard& shard,
                                              Server& server) {
    if (TOMO_EXECONEWAVE_TEST(4)) return false;
    auto view = txn_unit_view(holder);
    TxnPhase placing = TxnPhase::Placing;
    if (!view.phase->compare_exchange_strong(placing, TxnPhase::Wounded, std::memory_order_acq_rel))
        return false;
    uint64_t zero = 0;
    // The successful phase CAS is the wound. A victim can complete the epoch
    // CAS first; that must neither lose the count nor suppress the abort store.
    server.note_txn(server.worker_of_shard(shard.id()),
                    holder.unit_kind == 1 ? TxnCounter::Wounds : TxnCounter::GroupWounds);
    if (holder.unit_kind == 2) {
        // Only claim-first script holders contribute to this counter.
        const auto& state = *static_cast<const ScatterState*>(holder.token);
        if (state.kind == Kind::Script && state.group_attempt())
            server.note_script_onewave(server.worker_of_shard(shard.id()),
                                        Server::ScriptOnewaveCounter::Wounds);
    }
    holder.epoch->compare_exchange_strong(zero, kAtomicCancelledEpoch, std::memory_order_acq_rel);
    holder.aborted->store(true, std::memory_order_release);
    return true;
}
}

#include "txn_key_queue.inc"

uint64_t Shard::watch_writer_stamp(Slice key, const void* token, bool whole) const {
    const auto found = watch_reservations_.find(whole ? TxnKeyName{} : watch_key_name(key));
    if (found == watch_reservations_.end()) return 0;
    for (const auto& r : found->second.marks)
        if ((TOMO_TXN_REGISTRY_VISIT(), r.entry_kind == 2) && r.token == token)
            return r.writer_generation;
    return 0;
}

bool Shard::watch_writer_mark(Slice key, const void* token, bool whole, uint64_t stamp) {
    const auto owned = whole ? TxnKeyName{} : watch_key_name(key);
    if (auto found = watch_reservations_.find(owned); found != watch_reservations_.end())
        for (const auto& r : found->second.marks)
            if ((TOMO_TXN_REGISTRY_VISIT(), r.entry_kind == 2) && r.token == token)
                return r.writer_generation == stamp;
    WatchReservation mark;
    mark.token = token;
    mark.entry_kind = 2;
    mark.writer_generation = stamp;
    if (!watch_append_reservation(owned, mark)) return false;
#ifdef TOMO_TXNORDER_DEBUG
    txn_debug_writer_mark(token, 1);
#endif
    server_->note_txn(server_->worker_of_shard(id()), TxnCounter::WriterMarks);
    return true;
}

bool Shard::watch_writer_unmark(Slice key, const void* token, bool whole) {
    const auto found = watch_reservations_.find(whole ? TxnKeyName{} : watch_key_name(key));
    if (found == watch_reservations_.end()) return false;
    auto& list = found->second.marks;
    const auto removed = std::erase_if(list, [&](const auto& r) {
        TOMO_TXN_REGISTRY_VISIT();
        return r.entry_kind == 2 && r.token == token;
    });
#ifdef TOMO_TXNORDER_DEBUG
    if (removed) txn_debug_writer_mark(token, -static_cast<int>(removed));
#else
    (void)removed;
#endif
    if (found->second.empty()) {
        watch_reservations_.erase(found);
        refresh_has_watches();
    }
    return removed != 0;
}

// Allocation failure must not leave a partial episode. This fallback does not
// allocate, including for long keys whose owned spelling could not be built.
void Shard::watch_writer_forget(const void* token) {
    for (auto it = watch_reservations_.begin(); it != watch_reservations_.end();) {
        const auto removed = std::erase_if(it->second.marks, [&](const auto& r) {
            TOMO_TXN_REGISTRY_VISIT();
            return r.entry_kind == 2 && r.token == token;
        });
#ifdef TOMO_TXNORDER_DEBUG
        if (removed) txn_debug_writer_mark(token, -static_cast<int>(removed));
#else
        (void)removed;
#endif
        if (it->second.empty())
            it = watch_reservations_.erase(it);
        else
            ++it;
    }
    refresh_has_watches();
}

// Invariant I, checked only on the blocked path. A placing validator or a
// started TO-B claim must predate every episode covering that key.
void Shard::watch_writer_check(Slice key, bool whole, uint64_t stamp) {
    const auto check = [&](const auto& entries) {
        for (const auto& r : entries) {
            TOMO_TXN_REGISTRY_VISIT();
            if (!r.unit_kind || !r.blocking || !txn_reservation_live(r)) continue;
            const auto unit = txn_unit_view(r);
            if (unit.age_ns <= stamp) continue;
            if (r.entry_kind == 1 ||
                (unit.phase->load(std::memory_order_acquire) == TxnPhase::Placing &&
                 (r.entry_kind == 0 ||
                  (r.unit_kind == 2 &&
                   (static_cast<const ScatterState*>(r.token)->group_attempt()->arrived[id()] &
                    4u)))))
                server_->note_txn(server_->worker_of_shard(id()), TxnCounter::OrderViolations);
        }
    };
    if (whole) {
        for (const auto& [name, entries] : watch_reservations_) check(entries.held);
    } else {
        if (auto it = watch_reservations_.find(""); it != watch_reservations_.end())
            check(it->second.held);
        if (auto it = watch_reservations_.find(watch_key_name(key));
            it != watch_reservations_.end())
            check(it->second.held);
    }
}

// Retires every reservation on `key` whose unit has DECIDED, applying its effect, and answers
// whether anything still blocks a foreign unit on this key.
//
// "Decided" is epoch != 0 (the unit published a commit ticket) or aborted. An undecided
// reservation is kept. Only an undecided BLOCKING reservation -- the EXEC validate claim --
// makes this return false; an undecided atomic-group write reservation is left in place and
// answers "ready", because nothing may wait on it (Shard::WatchReservation::blocking).
bool Shard::watch_finalize_queue(const TxnKeyName& key, TxnKeyQueue& queue) {
    auto& list = queue.held;
    bool blocked = false;
    std::array<uint64_t, 4> dirty{};
    size_t keep = 0;
    for (size_t i = 0; i < list.size(); i++) {
        auto& reservation = list[i];
        TOMO_TXN_REGISTRY_VISIT();
        const uint64_t epoch =
            reservation.epoch ? reservation.epoch->load(std::memory_order_acquire) : 1;
        const bool aborted =
            epoch == kAtomicCancelledEpoch ||
            (reservation.aborted && reservation.aborted->load(std::memory_order_acquire));
        if (!aborted && epoch == 0) {
            if (reservation.blocking) {
                stats_.watch_reservation_waits++;
                blocked = true;
            }
            if (keep != i) list[keep] = reservation;
            keep++;
            continue;
        }
        if (!aborted && reservation.mutates)
            for (unsigned db = 0; db < dirty.size(); ++db)
                dirty[db] |= reservation.dirty_databases[db];
        if (reservation.handle) reservation.handle->queue = nullptr;
        if (reservation.refs) reservation.refs->fetch_sub(1, std::memory_order_release);
    }
    list.erase(list.begin() + keep, list.end());
    if (!watchers_.empty() && (dirty[0] || dirty[1] || dirty[2] || dirty[3])) {
#ifdef TOMO_EXECSETUP_NO_REUSE
        auto watchers = watchers_.find(key.encoded());
#else
        // queue belongs to this map. Use its owned encoding, not a fresh string
        // from a borrowed claim: deciding a reservation must not allocate.
        const auto registered = watch_reservations_.find(key);
        TOMO_ASSERT(registered != watch_reservations_.end());
        if (server_)
            server_->note_txn(server_->worker_of_shard(id()), TxnCounter::SetupKeyProbes);
        auto watchers = watchers_.find(registered->first.owned_encoding());
#endif
        if (watchers != watchers_.end()) {
            for (const WatchEntry& entry : watchers->second)
                if ((dirty[entry.db / 64] & (uint64_t{1} << (entry.db % 64))) && entry.client &&
                    entry.client->watch_generation() == entry.generation)
                    entry.client->set_watch_dirty();
        }
    }
    return !blocked;
}

bool Shard::watch_finalize_reservation(const TxnKeyName& key) {
    auto found = watch_reservations_.find(key);
    if (found == watch_reservations_.end()) return true;
    const bool ready = watch_finalize_queue(key, found->second);
    txn_live_head(found->second);
    txn_live_head(found->second, true);
    if (found->second.empty()) {
        watch_reservations_.erase(found);
        refresh_has_watches();
    }
    return ready;
}

void Shard::watch_prune_stale(const std::string& key) {
    auto found = watchers_.find(key);
    if (found == watchers_.end()) return;
    auto& entries = found->second;
    size_t keep = 0;
    for (const Shard::WatchEntry& entry : entries) {
        if (entry.client && entry.client->watch_generation() == entry.generation) {
            entries[keep++] = entry;
        } else if (entry.client) {
            entry.client->watch_unref();
        }
    }
    entries.resize(keep);
    if (entries.empty()) {
        watchers_.erase(found);
        refresh_has_watches();
    }
}

bool Shard::watch_add(Slice key, Client* client, uint64_t generation, uint16_t db) {
    const std::string owned = watch_key_name(key);
    if (!watch_write_ready(key)) return false;
    bool pending = false;
#if TOMO_STRICT_BUILD
    // STRICTFIX8: a version decided at a ticket above M is not visible yet. A WATCH registered
    // now observes the key at a cut <= M, without that version, while the version takes effect
    // before the transaction's own later ticket; no reservation names this watcher (reservations
    // are placed at install, for the watchers registered then), so EXEC would commit over it (a
    // lost update). Wait, as for an undecided group, until M covers every decided version of the
    // key (group, transaction or plain record); the WATCH then observes the key with it.
    const uint64_t cut = server_ ? server_->atomic_snapshot() : UINT64_MAX;
#endif
    store_.atomic_visit_unit_records(FlatStore::hash_key(key), key, false, [&](AtomicEntry& e) {
        if (e.group && e.group_epoch && !e.group_epoch->load(std::memory_order_acquire) &&
            !(e.group_aborted && e.group_aborted->load(std::memory_order_acquire)))
            pending = true;
#if TOMO_STRICT_BUILD
        // atomic_epoch: 0 while undecided or cancelled; an aborted unit never becomes visible.
        if (atomic_epoch(e) > cut &&
            !(e.group_aborted && e.group_aborted->load(std::memory_order_acquire)))
            pending = true;
#endif
    });
    if (pending) return false;  // F8: WATCH cannot miss an installed group's eventual write
    watch_prune_stale(owned);
    const uint8_t logical = server_ ? server_->databases().logical(key.ns) : key.ns;
    if (db == 256) db = logical;
    auto& entries = watchers_[owned];
    for (const WatchEntry& entry : entries)
        if (entry.client == client && entry.generation == generation && entry.db == db) return true;
    const int64_t deadline =
        db == logical ? store_.watch_deadline(FlatStore::hash_key(key), key) : -1;
    try {
        entries.push_back(WatchEntry{client, generation, static_cast<uint8_t>(db), deadline});
    } catch (const std::bad_alloc&) {
        if (entries.empty()) watchers_.erase(owned);
        return false;
    }
    client->watch_ref();
    arm_watches();
    return true;
}

void Shard::watch_remove(Slice key, Client* client, uint64_t generation) {
    const std::string owned = watch_key_name(key);
    auto found = watchers_.find(owned);
    if (found == watchers_.end()) return;
    auto& entries = found->second;
    size_t keep = 0;
    for (const WatchEntry& entry : entries) {
        if (entry.client == client && entry.generation == generation)
            client->watch_unref();
        else
            entries[keep++] = entry;
    }
    entries.resize(keep);
    if (entries.empty()) {
        watchers_.erase(found);
        refresh_has_watches();
    }
}

bool Shard::watch_validate_and_reserve(Slice key, Client* client, uint64_t generation,
                                       const void* token, std::atomic<uint64_t>* epoch,
                                       std::atomic<bool>* aborted, std::atomic<uint32_t>* refs,
                                       bool mutates, MultiExecState* unit, bool reserve) {
    const std::string owned = watch_key_name(key);
    watch_finalize_reservation(owned);
    // A key that was alive when this client armed the WATCH and whose deadline has since elapsed is
    // a change, even when nothing has reaped it yet: redis aborts EXEC in that case whether the
    // removal came from its active cycle or is still pending. No command wrote the key, so the
    // reservation path never hears about it -- the armed deadline is the whole record.
    if (const auto watched = watchers_.find(owned); watched != watchers_.end()) {
        const int64_t now = now_ms_;
        const uint8_t logical = server_ ? server_->databases().logical(key.ns) : key.ns;
        for (const WatchEntry& entry : watched->second)
            if (entry.client == client && entry.generation == generation && entry.db == logical &&
                entry.expire_at_ms >= 0 && entry.expire_at_ms < now) {
                client->set_watch_dirty();
                break;
            }
    }
    if (client->watch_generation() != generation || client->watch_dirty()) return true;
    if (!reserve) return true;
    if (auto existing = watch_reservations_.find(owned); existing != watch_reservations_.end())
        for (auto& r : existing->second.held)
            if ((TOMO_TXN_REGISTRY_VISIT(), r.token == token)) {
                r.entry_kind = 0;  // WATCH blocks from validation, before the started bit
                r.blocking = true;
                if (r.mutates) watch_note_database(r, server_, key.ns);
                return true;
            }
    WatchReservation claim{token, epoch, aborted, refs, client, generation, false, true};
    claim.unit_kind = unit ? 1 : 0;
    claim.unit_mode = static_cast<uint8_t>(mutates ? TxnClaimMode::Write : TxnClaimMode::Read);
    if (!watch_append_reservation(owned, claim)) aborted->store(true, std::memory_order_release);
    return true;
}

template <bool Fifo>
bool Shard::watch_key_ready_impl(const TxnKeyName& owned, const void* token, bool all_units,
                                 uint64_t stamp) {
    if (server_)
        server_->note_txn(server_->worker_of_shard(id()), TxnCounter::SetupKeyProbes);
    const auto found = watch_reservations_.find(owned);
    if (found == watch_reservations_.end()) return true;
    auto& queue = found->second;
    if (token && queue.size() == 1 && queue.front().token == token) return true;
    watch_finalize_queue(owned, queue);
    if (queue.empty()) {
        watch_reservations_.erase(found);
        refresh_has_watches();
        return true;
    }
    if constexpr (Fifo) {
        while (queue.ehead && !txn_reservation_live(queue.ehead->entry))
            txn_unlink_waiter(*queue.ehead);
        if (queue.ehead) {
            for (const auto& mark : queue.marks)
                if (mark.token == token) {
                    stamp = mark.writer_generation;
                    break;
                }
            if (txn_unit_view(queue.ehead->entry).age_ns <= stamp) {
                server_->note_txn(server_->worker_of_shard(id()), TxnCounter::FifoWaits);
                return false;
            }
        }
    }
    // Waiters and writer marks cannot falsify unit execution. Preserve the
    // exact validation/all-units/started predicate and OrderViolations caller.
    for (const auto& r : queue.held) {
        TOMO_TXN_REGISTRY_VISIT();
        if (r.token == token || !r.blocking || !txn_reservation_live(r)) continue;
        if (r.entry_kind != 1 || all_units) return false;
        if (r.unit_kind == 1) {
            const auto& holder = *static_cast<const MultiExecState*>(r.token);
            if (holder.execution_noted[holder.slot(id())] & 8u) return false;
        } else if (r.unit_kind == 2) {
            const auto& holder = *static_cast<const ScatterState*>(r.token);
            if (holder.group_attempt()->arrived[id()] & 4u) return false;
        }
    }
    return true;
}

bool Shard::watch_key_ready(const TxnKeyName& owned, const void* token, bool all_units) {
    return watch_key_ready_impl<false>(owned, token, all_units);
}

bool Shard::watch_write_ready(Slice key, const void* token) {
    return !has_watches() || (watch_key_ready("", token, false) &&
                              watch_key_ready(watch_key_name(key), token, false));
}
bool Shard::watch_group_write_ready(Slice key, const void* token) {
    return !has_watches() || (watch_key_ready("", token, true) &&
                              watch_key_ready(watch_key_name(key), token, true));
}

bool Shard::watch_txn_write_ready(Slice key, MultiExecState& state) {
    return watch_txn_write_ready(key, state, FlatStore::hash_key(key));
}
bool Shard::watch_txn_write_ready(Slice key, MultiExecState& state, uint64_t hash) {
    if (!has_watches() || (watch_key_ready("", &state, true) &&
                          watch_key_ready(TxnKeyName::borrowed(key, hash), &state, true)))
        return true;
    server_->note_txn(server_->worker_of_shard(id()), TxnCounter::OrderViolations);
    return false;
}

void Shard::watch_reserve_write(Slice key, Client* writer, uint64_t writer_generation,
                                const void* token, std::atomic<uint64_t>* epoch,
                                std::atomic<bool>* aborted, std::atomic<uint32_t>* refs) {
    if (watchers_.empty()) return;
    // A later WATCH cannot enter while this key has an undecided record. Only
    // existing registrations need a dirty reservation for this decision.
    const std::string owned = watch_key_name(key);
    if (auto existing = watch_reservations_.find(owned); existing != watch_reservations_.end())
        for (WatchReservation& reservation : existing->second.held)
            if ((TOMO_TXN_REGISTRY_VISIT(), reservation.token == token)) {
                reservation.mutates = true;
                watch_note_database(reservation, server_, key.ns);
                return;
            }
    if (watchers_.find(owned) == watchers_.end()) return;
    // Never exclusive, never a wait: this group's reservation sits alongside whatever else is
    // undecided on the key, and each one dirties the key's watchers at its OWN decision.
    if (auto found = watch_reservations_.find(owned);
        found != watch_reservations_.end() && !found->second.empty())
        stats_.watch_reservation_coexist++;
    if (!watch_append_reservation(
            owned, WatchReservation{token, epoch, aborted, refs, writer, writer_generation, true,
                                    /*blocking=*/false}))
        aborted->store(true, std::memory_order_release);
}

// Appends one reservation, leaving the map unchanged on allocation failure. Returns false when the
// caller must abort its unit rather than proceed with an unrecorded reservation.
bool Shard::watch_append_reservation(const TxnKeyName& key, const WatchReservation& reservation,
                                     TxnWaiter* handle) {
    try {
        auto& queue = watch_reservations_[key];
        if (reservation.entry_kind == 3) {
            TOMO_ASSERT(handle && !reservation.mutates);
            txn_link_waiter(queue, *handle, reservation);
        } else if (reservation.entry_kind == 2) {
            const auto at =
                std::upper_bound(queue.marks.begin(), queue.marks.end(),
                                 reservation.writer_generation, [](uint64_t stamp, const auto& r) {
                                     TOMO_TXN_REGISTRY_VISIT();
                                     return stamp < r.writer_generation;
                                 });
            queue.marks.insert(at, reservation);
        } else {
            queue.held.emplace_back(reservation, handle);
            if (reservation.mutates)
                watch_note_database(queue.held.back(), server_, static_cast<uint8_t>(key[0]));
            if (handle) handle->queue = &queue;
            if (reservation.refs) reservation.refs->fetch_add(1, std::memory_order_release);
        }
        arm_watches();
    } catch (const std::bad_alloc&) {
        auto found = watch_reservations_.find(key);
        if (found != watch_reservations_.end() && found->second.empty())
            watch_reservations_.erase(found);
        return false;
    }
    return true;
}

void Shard::watch_write_committed(Slice key, Client*, uint64_t) {
    if (!has_watches()) return;
    const std::string owned = watch_key_name(key);
    if (!watch_write_ready(key)) return;
    watch_prune_stale(owned);
    auto found = watchers_.find(owned);
    if (found == watchers_.end()) return;
    const uint8_t logical = server_ ? server_->databases().logical(key.ns) : key.ns;
    for (const WatchEntry& entry : found->second)
        if (entry.db == logical && entry.client &&
            entry.client->watch_generation() == entry.generation)
            entry.client->set_watch_dirty();
}

void Shard::watch_physical_delete(Slice key, bool expired) {
    if (!has_watches()) return;
    const std::string owned = watch_key_name(key);
    watch_prune_stale(owned);
    const auto found = watchers_.find(owned);
    if (found == watchers_.end()) return;
    const uint8_t logical = server_ ? server_->databases().logical(key.ns) : key.ns;
    for (const auto& entry : found->second)
        if (entry.db == logical && entry.client &&
            entry.client->watch_generation() == entry.generation &&
            (!expired || entry.expire_at_ms >= 0))
            entry.client->set_watch_dirty();
}

bool Shard::watch_all_write_ready(const void* token) {
    if (!has_watches()) return true;
    std::vector<std::string> keys;
    try {
        keys.reserve(watch_reservations_.size());
        for (const auto& item : watch_reservations_) keys.push_back(item.first);
    } catch (const std::bad_alloc&) {
        return false;
    }
    for (const std::string& key : keys)
        if (!watch_key_ready(key, token, false)) return false;
    return true;
}

bool Shard::watch_flush(int physical_db) {
    // Capture existence before tombstones/clear erase it. WATCH registrations
    // pin these clients for this owner turn. Failed preparation dirties nobody.
    std::vector<Client*> dirty;
    try {
        for (const auto& [owned, entries] : watchers_) {
            const uint8_t ns = static_cast<uint8_t>(owned[0]);
            if (physical_db >= 0 && ns != physical_db) continue;
            const uint8_t logical = server_ ? server_->databases().logical(ns) : ns;
            const Slice key(owned.data() + 1, owned.size() - 1, ns);
            const bool present = store_.find_no_touch(FlatStore::hash_key(key), key) != nullptr;
            for (const auto& entry : entries)
                if (entry.db == logical && entry.client &&
                    entry.client->watch_generation() == entry.generation &&
                    (present || (entry.expire_at_ms >= 0 && entry.expire_at_ms < now_ms_)))
                    dirty.push_back(entry.client);
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    if (!store_.atomic_tombstone_all(physical_db)) return false;
    for (Client* client : dirty) client->set_watch_dirty();
    return true;
}

void Shard::watch_database_swap(uint8_t first, uint8_t second) {
    if (!has_watches() || first == second) return;
    DatabaseMap::Read map(server_->databases());
    watch_database_swap(first, second, map[first], map[second]);
}

bool Shard::watch_database_swap(uint8_t first, uint8_t second, uint8_t physical_first,
                                uint8_t physical_second,
                                std::vector<std::pair<Client*, uint64_t>>* deferred) {
    if (!has_watches() || first == second) return true;
    for (auto& [owned, entries] : watchers_) {
        const uint8_t ns = static_cast<uint8_t>(owned[0]);
        if (ns != physical_first && ns != physical_second) continue;
        const Slice key(owned.data() + 1, owned.size() - 1, ns);
        // Both pre-swap physical namespaces have an alias on THEIR owner. A
        // present key in either side changes both logical keys; absent/absent
        // must preserve WATCH. Expired keys are absent at this owner's cut.
        const bool present = store_.find_no_touch(FlatStore::hash_key(key), key) != nullptr;
        for (const WatchEntry& entry : entries)
            if ((entry.db == first || entry.db == second) && entry.client &&
                entry.client->watch_generation() == entry.generation &&
                (present || (entry.expire_at_ms >= 0 && entry.expire_at_ms < now_ms_))) {
                if (deferred) {
                    try {
                        deferred->emplace_back(entry.client, entry.generation);
                    } catch (const std::bad_alloc&) {
                        return false;
                    }
                    entry.client->watch_ref();
                } else
                    entry.client->set_watch_dirty();
            }
    }
    return true;
}

namespace {
template <typename Fn>
void for_each_plain_write_key(Op& op, Fn&& fn) {
    if (op.local_xshard())
        for_each_touched_key(op, fn);
    else if (op.spec->flags & CmdFlags::ScriptRoute)
        for_each_spec_key(op, [&](Slice key) { fn(0, key); });
    else
        fn(op.hash, op_routed_key(op));
}

// Each enumerator visits the complete mark set on this owner, including "" for
// FLUSH. The first mark carries the episode stamp; all marks share its lifetime.
template <typename Each>
void txn_writer_episode(Shard& shard, Op& op, Each&& each) {
    try {
        uint64_t stamp = 0;
        unsigned key_count = 0;
        each([&](Slice key, bool whole) {
            if (!key_count++) stamp = shard.watch_writer_stamp(key, &op, whole);
        });
        const bool single_existing = stamp && key_count == 1;
        if (!stamp) stamp = now_ns();
        bool complete = true;
        if (!single_existing)
            each([&](Slice key, bool whole) {
                complete &= shard.watch_writer_mark(key, &op, whole, stamp);
            });
        if (!complete) {
            shard.watch_writer_forget(&op);
            return;
        }
        each([&](Slice key, bool whole) { shard.watch_writer_check(key, whole, stamp); });
    } catch (const std::bad_alloc&) {
        shard.watch_writer_forget(&op);
    }
}
}

#include "txn_fifo.inc"

namespace {
bool txn_scatter_write_ready(const Task& task, Shard& shard, Op& op) {
    auto& state = *task.scatter;
    auto& group = *group_for(state, shard.id());
    const void* token = state.multi_parent   ? state.multi_parent
                        : state.atomic_group ? static_cast<const void*>(&state)
                                             : nullptr;
    const bool fifo = !state.atomic_group && !state.multi_child && state.kind != Kind::Script;
    bool ready = true;
    if (state.group_attempt()) {
        // Placement arbitrates these groups, including MSETNX before its first
        // install. The early scatter visitor and gate must not bypass that order.
        if (!txn_group_ready(state, shard, op))
            return state.aborted.load(std::memory_order_acquire);
    }
    if (!group.count && !state.group_attempt()) {
        ready = fifo ? shard.watch_fifo_all_write_ready(&op) : shard.watch_all_write_ready(token);
    }
    for (uint32_t i = 0; i < group.count; ++i) {
        const Slice key = op.arg(state.keys[state.key_order[group.begin + i]].arg);
        const bool key_ready = fifo ? shard.watch_fifo_write_ready(key, &op)
                               : state.atomic_group && !state.multi_child
                                   ? shard.watch_group_write_ready(key, token)
                                   : shard.watch_write_ready(key, token);
        if (!key_ready) ready = false;
    }
    if (!ready) {
        if (state.atomic_group && !state.multi_child && !state.group_attempt())
            shard.note_txn_boundary(Shard::TxnBlindNote);
        if (!state.atomic_group)
            txn_writer_episode(shard, op, [&](auto&& fn) {
                if (!group.count) fn(Slice{}, true);
                for (uint32_t i = 0; i < group.count; ++i)
                    fn(op.arg(state.keys[state.key_order[group.begin + i]].arg), false);
            });
        if (state.kind != Kind::Script) {
            state.server->note_txn(state.server->worker_of_shard(shard.id()),
                                   TxnCounter::WriterWaits);
            return false;
        }
        if (state.group_attempt())
            state.server->note_txn(state.server->worker_of_shard(shard.id()),
                                   TxnCounter::OrderViolations);
        // F2: optimistic APPLY owns a reserved ticket, so waiting here would freeze rule P
        // behind the unit that owns this claim. Cancel and finish the APPLY wave;
        // the script finalizer closes the bracket and hands off to claims.
        uint64_t zero = 0;
        state.epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch, std::memory_order_acq_rel);
        state.script_conflict.store(true, std::memory_order_release);
        state.aborted.store(true, std::memory_order_release);
        return true;
    }
    if (state.atomic_group && !state.multi_child && !state.group_attempt())
        shard.clear_txn_boundary_notes(Shard::TxnBlindNote);
    bool stamped = false;
    if (!state.atomic_group && !group.count) stamped |= shard.watch_writer_unmark({}, &op, true);
    for (uint32_t i = 0; i < group.count; ++i) {
        const Slice key = op.arg(state.keys[state.key_order[group.begin + i]].arg);
        if (!state.atomic_group) stamped |= shard.watch_writer_unmark(key, &op);
    }
    if (fifo && stamped)
        state.server->note_txn(state.server->worker_of_shard(shard.id()), TxnCounter::FifoPasses);
    return true;
}
}

// ---- post-join shutdown (IoLoop::shutdown_clients_after_join only) ---------------------------
// Same borrow walk as multi_retire_entry's TLS branch, returning each borrow to its store
// directly: every owner has joined, so queue_borrow_release would post to a dead inbox.
static void multi_shutdown_return_tls_borrows(Server& server, WbEngine& wb, Client& client,
                                              MultiExecState& state) {
    if (!client.is_tls()) return;
    for (const auto& command : state.commands) {
        ScatterState* scatter = command->scatter;
        if (!scatter || scatter->kind != Kind::Mget || !scatter->values) continue;
        for (uint32_t i = 0; i < scatter->key_count; i++) {
            ValueSlot& slot = scatter->values[i];
            if (slot.kind != ValueKind::Borrow) continue;
            server.shard(slot.shard).store().unborrow(slot.ptr);
            wb.note_zc_suppressed_tls();
            slot.kind = ValueKind::Nil;
        }
    }
}

bool multi_shutdown_retirable(Server& server, WbEngine& wb, Client& client, Op& op) {
    auto* state = static_cast<MultiExecState*>(op.multi_state());
    if (!state) return true;
    // Exactly multi_retire's condition for running connection-local handlers.
    if (state->kind == MultiStateKind::Execute && state->final_reply == MultiFinalReply::Exec &&
        !state->watch_failed.load(std::memory_order_acquire) &&
        !state->decision.aborted.load(std::memory_order_acquire))
        for (const auto& command : state->commands)
            if (command->kind == MultiCommandKind::IoLocal && !command->io_effect_done &&
                !(state->publication_started && ((command->queued.verb == MultiVerb::V_publish) ||
                                                 (command->queued.verb == MultiVerb::V_spublish))))
                return false;
    multi_shutdown_return_tls_borrows(server, wb, client, *state);
    return true;
}

// multi_retire_entry without its handlers, reply and session bookkeeping: the Client is freed
// next. Owners released every record reference before IO destruction, so the state normally
// dies here; otherwise it waits exactly as an ordinary retirement would.
void multi_shutdown_discard(Server& server, WbEngine& wb, Client& client, Op& op,
                            ScatterArenaPool& pool, uint32_t owner_io,
                            std::vector<MultiExecState*>& deferred) {
    auto* state = static_cast<MultiExecState*>(op.multi_state());
    if (!state) return;
    multi_shutdown_return_tls_borrows(server, wb, client, *state);
    if (state->snapshot_registered) pool.unregister_snapshot(server, state, owner_io);
#if TOMO_STRICT_BUILD
    strict_finish_blocking_read(*state, client);
#endif
    op.detach_scatter_state();
    client.atomic_group_finished();
    release_admission(*state);
    state->retired = true;
    if (multi_records_done(*state)) {
        destroy_multi_state(state);
        return;
    }
    try {
        deferred.push_back(state);
    } catch (const std::bad_alloc&) {
        // As in multi_retire: leak one state rather than free words a record still names.
    }
}

}  // namespace tomo
