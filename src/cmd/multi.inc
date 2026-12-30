// Test hook: makes a child of an in-place EXEC report that it did not run.
#ifndef TOMO_EXEC_IN_PLACE_REFUSE
#define TOMO_EXEC_IN_PLACE_REFUSE(command) false
#endif
#ifndef TOMO_EXECONEWAVE_TEST
#define TOMO_EXECONEWAVE_TEST(n) false
#endif
#include "txn_retry_queue.h"
#include "multi_args.h"
// multi.inc -- MULTI/EXEC/DISCARD/WATCH/UNWATCH on the epoch-MVCC seam.
//
// This file is textually included by xshard.cc.  It shares the command-image helpers in the same
// anonymous namespace and deliberately creates no extra translation unit.

#include <bitset>
#include "cmdmeta.h"
#include "client_pause.h"
#include "acl_categories_generated.h"

namespace tomo {

uint64_t TxnKeyName::hash_slice(Slice key) { return FlatStore::hash_key(key); }

bool hash_exec_clone(Shard&, KvObj* visible, KvObj*& clone);
#if TOMO_STRICT_BUILD
void pfcount_refresh_accepted(Shard& shard, const order::ReadCollect& read);  // t_string.cc
#endif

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
    V_pfmerge,
    V_function,
    V_script,
    V_quit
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
        if (const auto* row = command_lookup(Slice("function")))
            result[row->id] = MultiVerb::V_function;
        if (const auto* row = command_lookup(Slice("script")))
            result[row->id] = MultiVerb::V_script;
        if (const auto* row = command_lookup(Slice("quit"))) result[row->id] = MultiVerb::V_quit;
        return result;
    }();
    return spec && spec->id < by_id.size() ? by_id[spec->id] : MultiVerb::Other;
}

struct MultiQueuedCommand {
    const CommandSpec* spec = nullptr;
    MultiVerb verb = MultiVerb::Other;
    MultiArgs argv;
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
    uint64_t notify_order_base = 0;
    std::array<uint8_t, 2> swap_physical{};
    std::unique_ptr<DatabaseMap::Map> watch_map;
    // The script of an EVALSHA child that an earlier child of the same EXEC entered
    // (ScriptExecView): the cache does not have it when the child runs.
    std::shared_ptr<const void> script;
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

struct MultiSession : MultiGate {  // the base stays first: Client::multi_open reads it
    MultiExecState* inflight = nullptr;
    bool queue_error = false;
    uint64_t next_queue_op_id = 0;
#ifdef TOMO_EXEC1S_WB
    uint64_t wb_block_start = 0, wb_exec_id = UINT64_MAX;
#endif
    uint32_t last_attempts = 0;
    std::vector<MultiQueuedCommand> queue;
    std::shared_ptr<MultiArgArena> arena;
    std::shared_ptr<MultiStatePool> pool;
    uint64_t arena_reuses = 0;     // IO-private debug witness
    uint64_t query_bytes = 0;      // Redis query accounting: argv payload plus one pointer per arg
    bool tracking_change = false;  // the queue holds a CLIENT TRACKING
    void clear_queue() {
        queue.clear();
        tracking_change = false;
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
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(MultiSession, pending) == offsetof(MultiGate, pending));
static_assert(offsetof(MultiSession, active) == offsetof(MultiGate, active));
static_assert(offsetof(MultiSession, watched) == offsetof(MultiGate, watched));
#pragma GCC diagnostic pop

#include "closing_client.inc"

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
template <auto Member>
struct MultiParticipantView {
    MultiParticipantSlot* data = nullptr;
    decltype(auto) operator[](size_t i) const { return data[i].*Member; }
    explicit operator bool() const { return data != nullptr; }
    template <class T>
    void assign(size_t n, T value) {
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

#if TOMO_STRICT_BUILD
using MultiShardClaims = std::vector<TxnClaim>;
#else
// CONFIG SET can enable eviction between owner turns. Keep the shield
// with the claims themselves, including when the limit starts at zero.
// Only the IO can move a list, before publication or after all owners exit.
struct MultiShardClaims final : std::vector<TxnClaim> {
    VictimShield shield;

    MultiShardClaims() = default;
    MultiShardClaims(MultiShardClaims&& from) noexcept : std::vector<TxnClaim>(std::move(from)) {
        if (from.shield.link) std::abort();
    }
};
#endif

// EXEC MUST NEVER BE WEAKER THAN THE SAME COMMANDS RUN BARE.  A bare cross-shard read pins a read
// cut, so a transaction that carries one has to pin a cut too; SnapshotCut is the shared header
// that lets it do so through the connection-owning IO thread's ScatterArenaPool, which is the one
// object allowed to write that thread's published cleanup floor (see xshard.h).
struct alignas(64) MultiExecState : SnapshotCut {
    std::shared_ptr<MultiStatePool> recycling;
    std::vector<std::unique_ptr<MultiCommand>> spare_commands;
    std::vector<MultiShardClaims> spare_claims;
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
    bool first_visit = false;  // IO checked the whole prefix before publishing this attempt
    bool unsaved = false;      // see multi_mark_unsaved
    // A SCRIPT FLUSH child. It runs at retirement, behind the EVAL children after it, whose
    // scripts it must leave in the cache (multi_script_cache_step). The second: it has run.
    bool script_flush = false, script_flushed = false;
    bool config_users = false;  // a CONFIG SET among them can concern the users
#if TOMO_STRICT_BUILD
    bool strict_single_reply = false;
    BlockingState* strict_blocking_origin = nullptr;
    bool strict_blocking_repark = false;
    uint64_t strict_claim_cut = 0;  // snapshot remains the immutable registered GC floor
    std::unique_ptr<order::ReadCollect[]> strict_reads;
    std::atomic<uint32_t> strict_collect_pending{0}, strict_validate_pending{0};
    std::atomic<bool> strict_collect_failed{false};
    // STRICT4MK: whole-owner readers validate membership; certificate arrays
    // (and their per-key vectors' capacity) survive recycling and retries.
    bool strict_broad = false;
    bool strict_claim_first = false;  // names every key it reads, on more than one owner
    // STRICT11INFO: this claimed whole-scope reader holds one count of the census barrier
    // (Server::census_barrier_raise) until its last claim is placed or it is destroyed.
    std::atomic<bool> census_barrier{false};
    uint32_t strict_reads_capacity = 0;
    std::unique_ptr<order::ReadCollect[]> strict_reads_spare;
    uint32_t strict_reads_spare_capacity = 0;
    // An unpublished synthetic state belongs to exactly one frame.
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
    [[gnu::always_inline]] uint32_t slot(uint32_t sid) const {
        return shard_slots.empty() ? sid : shard_slots[sid];
    }
    std::vector<MultiShardClaims> claims;
    // THE TRANSACTION'S EXPIRY CUT, the time-axis twin of the read cut above.  Absolute
    // CLOCK_REALTIME milliseconds, stamped once before any fragment is posted and installed on
    // every owner that runs part of this transaction.  Redis reaches the same place from the other
    // direction: EXEC is the top-level call, the queued commands run nested inside it, and
    // server.mstime is only refreshed at nesting depth zero -- so a key cannot expire part-way
    // through a transaction.  Unconditional: a single-owner transaction spans several tasks too,
    // and its clock moved between them just as readily.
    int64_t now_cut_ms = 0;
    uint64_t now_cut_mono_ms = 0;
#if !TOMO_STRICT_BUILD
    // What an EXEC that only reads, reads at (multi_read_ready). Not older than what the IO
    // registered: `snapshot` keeps the versions for it.
    uint64_t read_cut = UINT64_MAX;
    // The same for the owners whose keys it has reserved (FlatStore::atomic_unseen).
    std::atomic<uint64_t> kept_point{FlatStore::kNoPoint};
#endif
    // The instant at which it judges lifetimes and from which those that it sets are counted. It takes that
    // when it has all its places: the wait for them can be long, and what it finds alive has to live until
    // its decision. Not older than `now_cut_ms`, for which the owners keep lapsed keys.
    int64_t instant_ms = 0;
    std::atomic<int64_t> live_until{
        LiveUntil::kNoDeadline};  // of the keys found alive so far (LiveUntil)
    std::atomic<int64_t> watch_until{LiveUntil::kNoDeadline};  // of the watched ones alone
    // TEST HOOK (DEBUG ATOMIC-FANOUT-DEFER), the MULTI half.  Deadline and lead shard are written
    // once on the owning IO thread before the tasks are posted and read by the owners through the
    // task handoff's release/acquire pair.  Zero in production.
    uint64_t debug_fanout_deadline = 0;
    uint64_t debug_place_deadline = 0;
    int32_t debug_fanout_lead = -1;
    // Nested builders belong to one attempt. Wounding the attempt must
    // discard its reservations without closing the public connection.
    std::unique_ptr<output_limit::Account> child_output;
    std::unique_ptr<AclLent> lent_users;  // who runs its scripts, if it changes users itself
    std::vector<std::unique_ptr<MultiCommand>> commands;
    std::vector<std::shared_ptr<WatchList>> watched;  // shared with the session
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
    // Local-only EXECs never prepare a scatter child. Its arena class heads
    // belong to the lowered-child path, not every two-INCR transaction.
    std::unique_ptr<ScatterArenaPool> scatter_pool;
    alignas(64) MultiDecision decision;
    alignas(64) MultiRetryNode retry;
    TxnRefusal refusal;  // written by any owner that a blind group refuses
    atomic_window::ReturnedRoom room;  // W5, travels with the receipt across attempts
    uint64_t exec_op_id = UINT64_MAX;
    uint32_t attempt = 0;
    uint32_t lapses = 0;  // attempts that ended because a key had ended (LiveUntil)
    bool has_publication = false;
    bool publication_started = false;  // IO-owned after all participant tasks finish
    bool has_subscription = false;
    size_t io_cursor = 0;
    alignas(64) bool doomed = false;  // published by finalized
    bool read_cut_sampled = false;
    std::atomic<uint32_t> record_refs{0};
    bool record_refs_precounted = false;
    std::atomic<uint32_t> watch_refs{0};
    std::atomic<bool> watch_failed{false};
    bool memory_admitted =
        false;  // there was room under maxmemory when EXEC began: it runs to its end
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
    AofReads aof_reads;
    MultiParticipantView<&MultiParticipantSlot::blocker> place_blockers;
    MultiParticipantView<&MultiParticipantSlot::retry> owner_retries;
    std::unique_ptr<MultiParticipantSlot[]> participants;
    uint32_t participant_capacity = 0;
    // What this posted attempt holds, priced once at publication while maxmemory-clients is set.
    // Without a limit nobody acts on the number and both stay 0.
    size_t budget_storage = 0;
    size_t budget_watches = 0;
    MultiExecState* budget_next = nullptr;  // the session's posted attempts
    bool budget_linked = false;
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
// IO owns sessions. Count a shared argv generation once, including when
// clear_queue retains it while the published commands still refer to it.
static size_t multi_arena_storage(const MultiArgArena* arena) {
    using namespace client_storage;
    return arena ? shared_object<MultiArgArena>() + heap(arena->bytes) + heap(arena->ranges) : 0;
}
// The session, attempts and owners share one list. WatchIndex owns only
// its directory. All key bytes and per-namespace records belong to the list.
static size_t multi_watch_allocation(const WatchList& list) {
    using namespace client_storage;
    return shared_object<WatchList>() + heap(list.bytes.get()) + heap(list.keys) +
           heap(list.groups) + heap(list.records);
}

// Transport loss can return a posted EXEC's lists to the session. An
// allocation failure queuing the cleanup can do the same for an unposted
// attempt. Both paths must leave the next close visit holding the full charge.
static void multi_restore_watches(MultiSession& session, MultiExecState& state) {
    if (state.budget_storage) {
        state.budget_storage -= client_storage::heap(state.watched);
        state.budget_watches = 0;
    }
    auto& watched = session.watched;
    watched.lists = std::move(state.watched);
    watched.reserved = watched.allocated = 0;
    for (const auto& list : watched.lists) {
        watched.reserved += list->memory;
        watched.allocated += multi_watch_allocation(*list);
    }
}

// Before publication (or after all owners leave) the IO can walk all
// private backing stores. Never inspect mutating executor vectors.
static size_t multi_state_storage(const MultiExecState& s) {
    using namespace client_storage;
    auto nested = [](const auto& v) {
        size_t n = heap(v);
        for (const auto& list : v) n += heap(list.data());
        return n;
    };
    size_t n = heap(&s) + heap(s.shard_slots) + heap(s.shards) + heap(s.write_keys) +
               table(s.write_key_set) + heap(s.owner_record_refs) + heap(s.watched) +
               heap(s.database_swaps) + heap(s.database_map.get()) +
               heap(s.database_publish.get()) + nested(s.database_watch) + nested(s.claims) +
               nested(s.spare_claims) + nested(s.shard_commands) + nested(s.spare_shard_commands) +
               array<MultiParticipantSlot>(s.participant_capacity) + heap(s.scatter_pool.get()) +
               heap(s.child_output.get());
    for (const auto* commands : {&s.commands, &s.spare_commands}) {
        n += heap(*commands);
        for (const auto& c : *commands) {
            if (!c) continue;
            n += object(c.get()) + heap(c->key_args) + heap(c->key_shards) + heap(c->participants) +
                 heap(c->shard_done) + heap(c->values) + heap(c->exec_argv) + heap(c->scatter) +
                 heap(c->xshard_stage_groups.get()) + heap(c->watch_map.get());
            for (const auto& arg : c->exec_argv) n += heap(arg);
            for (const auto& value : c->values) n += heap(value.value);
            if (c->op) n += heap(c->op.get()) + c->op->argument_allocation();
        }
    }
#if TOMO_STRICT_BUILD
    auto certificates = [](const auto& ptr, size_t count) {
        if (!ptr) return size_t{};
        size_t bytes = array<order::ReadCollect>(count);
        for (size_t i = 0; i < count; ++i) {
            bytes += heap(ptr[i].reads);
            for (const auto& read : ptr[i].reads) bytes += heap(read.key);
        }
        return bytes;
    };
    n += certificates(s.strict_reads, s.strict_reads_capacity) +
         certificates(s.strict_reads_spare, s.strict_reads_spare_capacity);
#endif
    return n;
}

// Command ownership is fixed through retirement. The only concurrent
// observation is the spill capacity published by each child's output sink.
static size_t multi_child_storage(const MultiExecState& s, const MultiSession& session) {
    size_t n = 0;
    const MultiArgArena* last = session.arena.get();
    for (const auto* commands : {&s.commands, &s.spare_commands}) {
        for (const auto& c : *commands) {
            if (!c) continue;
            if (c->op) {
                const size_t cap = c->op->reply.cap();
                if (cap > kInlineReply) n += client_storage::allocation(cap);
            }
            auto* arena = c->queued.argv.arena.get();
            if (arena && arena != last) {
                n += multi_arena_storage(arena);
                last = arena;
            }
        }
    }
    return n;
}

uint64_t multi_session_allocation(const Client& client) {
    using namespace client_storage;
    const auto* s = client.multi_session();
    if (!s) return 0;
    uint64_t n = heap(s) + heap(s->queue) + multi_arena_storage(s->arena.get()) +
                 heap(s->watched.lists) + table(s->watched.names) + s->watched.allocated;
    if (s->pool) n += shared_object<MultiStatePool>();
    for (auto* state : {s->pending, s->pool ? s->pool->idle : nullptr})
        if (state) n += multi_state_storage(*state) + multi_child_storage(*state, *s);
    for (auto* state = s->inflight; state; state = state->budget_next) {
        n += state->budget_storage + multi_child_storage(*state, *s);
        // The session drops the list vector at successful EXEC/UNWATCH
        // publication. The posted attempt keeps the lists through retirement.
        if (state->budget_watches &&
            (s->watched.empty() || state->watched.front() != s->watched.lists.front()))
            n += state->budget_watches;
    }
#if TOMO_STRICT_BUILD
    n += heap(s->strict_lean_holds);
    for (const auto& hold : s->strict_lean_holds) n += heap(hold.sorted);
    if (s->strict_lean_memo) n += array<MultiSession::StrictLeanFrameMemo>(MultiSession::kLeanMemo);
#endif
    return n;
}

[[gnu::noinline]] static void multi_budget_price(const MultiSession& session,
                                                 MultiExecState& state) {
    state.budget_storage = multi_state_storage(state);
    if (state.reset_watch && !state.watched.empty()) {
        if (!session.watched.empty() && state.watched.front() == session.watched.lists.front())
            state.budget_watches = session.watched.allocated;
        else  // replacement attempt after the session relinquished its lists
            for (const auto& list : state.watched)
                state.budget_watches += multi_watch_allocation(*list);
    }
}

// An intrusive list avoids an allocation at the non-failing publication
// edge. Detach before passing retired states to the server's MVCC cleanup.
// The list is kept with and without a client limit: a session with a posted attempt cannot
// migrate. The price is a walk over the whole attempt, so only a limit pays for it. A limit set
// while an attempt is under way counts that connection's next attempt.
static void multi_budget_publish(MultiSession& session, MultiExecState& state) {
    if (__builtin_expect(state.server->client_budget.limit() != 0, false))
        multi_budget_price(session, state);
    state.budget_linked = true;
    state.budget_next = session.inflight;
    session.inflight = &state;
}
static void multi_budget_unlink(MultiExecState& state) {
    auto** link = &state.client->multi_session()->inflight;
    while (*link != &state) link = &(*link)->budget_next;
    *link = state.budget_next;
    state.budget_storage = state.budget_watches = 0;
    state.budget_next = nullptr;
    state.budget_linked = false;
}
static void multi_budget_retire(MultiExecState& state) {
    if (state.budget_linked) multi_budget_unlink(state);
    state.retired = true;
}
// Cold owner-only sample of requested heap capacities, excluding allocator overhead.
static size_t multi_recycled_state_bytes(const MultiExecState& state) {
    auto bytes = [](const auto& v) {
        return v.capacity() * sizeof(typename std::decay_t<decltype(v)>::value_type);
    };
    size_t total = sizeof(state) + state.participant_capacity * sizeof(MultiParticipantSlot) +
                   bytes(state.commands) + bytes(state.spare_commands) + bytes(state.claims) +
                   bytes(state.spare_claims) + bytes(state.shard_commands) +
                   bytes(state.spare_shard_commands) + bytes(state.shard_slots) +
                   bytes(state.watched) + bytes(state.write_keys) + bytes(state.database_swaps) +
                   bytes(state.shards) + bytes(state.owner_record_refs) +
                   state.write_key_set.bucket_count() * sizeof(void*);
    for (const auto& v : state.spare_claims) total += bytes(v);
    for (const auto& v : state.spare_shard_commands) total += bytes(v);
    for (const auto& c : state.spare_commands) {
        total += sizeof(*c) + bytes(c->key_args) + bytes(c->key_shards) + bytes(c->participants) +
                 bytes(c->shard_done) + bytes(c->values) + bytes(c->exec_argv);
        if (c->op) total += sizeof(Op) + c->op->retained_heap_bytes();
    }
    return total;
}
size_t multi_recycled_bytes(const MultiSession* session) {
    return session && session->pool && session->pool->idle
               ? multi_recycled_state_bytes(*session->pool->idle)
               : 0;
}
// IO owner. States that are still on their way back hold the pool, and the arena, by themselves.
bool multi_release_idle(MultiSession* session) {
    if (!session || session->active || session->pending || !session->queue.empty()) return false;
    if (!session->pool && !session->arena && !session->queue.capacity()) return false;
    // Detach the whole generation. An EXEC that finishes cleanup after this visit must not
    // refill a sleeping client's pool. The last holder destroys it, including its idle state.
    session->pool.reset();
    session->arena.reset();
    decltype(session->queue){}.swap(session->queue);
    ++exec_retention_releases;
    return true;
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
    if (!pool || pool->idle) {
        delete state;
        return;
    }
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
    auto keep_strict_reads =
        keep_active ? std::move(state->strict_reads) : std::move(state->strict_reads_spare);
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

// How a cross-owner unit holds on to what its one expiry instant sees. The scatter engine
// and EXEC include their typed parts where the private types are complete. The ordinary
// aggregate include needs only the hook. The strict engine pins the keys it observes and
// uses neither part.
#if !TOMO_STRICT_BUILD
// Before the fragment's first read on this owner. A key evicted earlier is missing from
// every read of the unit alike. The claims list is immutable once the unit is published.
void multi_shield_claims(MultiExecState& state, Shard& shard) {
    const uint32_t slot = state.slot(static_cast<uint32_t>(shard.id()));
    auto& claims = state.claims[slot];
    VictimShield& shield = claims.shield;
    if (claims.empty() || shield.link) return;  // raised by an earlier pass of this fragment
    shield.hashes = reinterpret_cast<const char*>(&claims.front().hash);
    shield.stride = sizeof(TxnClaim);
    shield.count = static_cast<uint32_t>(claims.size());
    shard.store().shield_victims(shield);
}
#endif
void multi_notify_source(Shard& shard, Op& source, uint64_t order) {
    tracking_observe_read(shard, source);
    notify_execute_source(shard, source, order);
}

enum class MultiWaveBell { General, Placement, Cancel };
void multi_ring_participants(MultiExecState& state, uint32_t caller, bool changed = true,
                             [[maybe_unused]] MultiWaveBell event = MultiWaveBell::General,
                             const std::vector<int32_t>* recipients = nullptr) {
#ifdef TOMO_EXECWAVE_DROP_BARRIER
    // Negative-control build only: lose the placement release notification.
    if (event == MultiWaveBell::Placement) return;
#endif
    // A visit that changed nothing has nobody to tell.
    if (!changed) return;
    bool seen[kMaxThreads] = {};
    uint64_t bells = 0, skips = 0;
    for (int32_t sid : recipients ? *recipients : state.shards) {
        const auto owner = state.server->worker_of_shard(sid);
        if (std::exchange(seen[owner], true)) {
            ++skips;
            continue;
        }
        // The owner door names no task. Publish cancellation before the SC exchange on
        // that door. Include this worker: a local wound can follow its last look.
        if (event == MultiWaveBell::Cancel)
            state.server->txn_line_events(owner).cancellations.fetch_add(1, std::memory_order_release);
        else if (owner == caller) {
            ++skips;
            continue;
        }
        if (state.server->thread(owner).raise<Door::Owner>(state.server->thread(caller)))
            ++bells;
        else
            ++skips;
    }
    if (skips) state.server->note_txn_own(caller, TxnCounter::ExecWaveBellSkips, skips);
    if (bells) state.server->note_txn_own(caller, TxnCounter::ExecWaveBells, bells);
}

#if TOMO_STRICT_BUILD
#include "strict_reads.inc"
#if TOMO_STRICT_BUILD
// The claims list is immutable after publication, so pin and unpin walk
// the same entries. A store without marks falls back to a whole-shard pin.
void strict_expiry_pin_claims(MultiExecState& state, Shard& shard, bool pin) {
    auto& store = shard.store();
    const auto& claims = state.claims[state.slot(shard.id())];
    bool whole = !store.strict_marks_usable();
    for (const auto& claim : claims) whole |= claim.key.empty();
    if (whole) {
        if (pin)
            store.strict_expiry_pin();
        else
            store.strict_expiry_unpin();
        return;
    }
    for (const auto& claim : claims) {
        if (pin)
            (void)store.strict_expiry_pin_key(claim.hash);
        else
            store.strict_expiry_unpin_key(claim.hash);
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
// From another worker: the unit goes back to its IO, which is told. That IO can retire the unit as soon
// as the node is there, so nothing of it is read afterwards. An IO that puts a unit on its own lane
// needs no wake: it looks at the lane before it sleeps.
void multi_post_node(Server& server, ThreadCtx& from, Ring* ring, uint32_t io,
                     MultiRetryNode& node) {
    multi_enqueue_node(server, io, node);
    if (ring) server.thread(io).tell(from, *ring);
}
void multi_enqueue_retry(MultiExecState& state) {
    state.retry.unit = &state;
    multi_enqueue_node(*state.server, state.owner_io, state.retry);
}
void multi_post_retry(MultiExecState& state, uint32_t worker) {
    ThreadCtx& from = state.server->thread(worker);
    state.retry.unit = &state;
    multi_post_node(*state.server, from, from.ring(), state.owner_io, state.retry);
}

MultiDecision* multi_record_decision(const AtomicEntry& entry) {
    if (entry.plain())
        return entry.group_epoch ? reinterpret_cast<MultiDecision*>(entry.group_epoch) : nullptr;
    if (!entry.group->multi_child || !entry.group->multi_parent) return nullptr;
    return &const_cast<MultiExecState*>(
                static_cast<const MultiExecState*>(entry.group->multi_parent))
                ->decision;
}

std::atomic<uint64_t>* multi_decision_word(const void* exec) {
    return &const_cast<MultiExecState*>(static_cast<const MultiExecState*>(exec))->decision.epoch;
}
#if TOMO_STRICT_BUILD
BlockingState* multi_blocking_origin(const void* exec) {
    return static_cast<const MultiExecState*>(exec)->strict_blocking_origin;
}
#endif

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
        const uint32_t worker = state.server->worker_of_shard(shard);
        state.server->note_txn(worker, cause);
        decision.aborted.store(true, std::memory_order_release);
        multi_ring_participants(state, worker, true, MultiWaveBell::Cancel);
        return kAtomicCancelledEpoch;
    }
    return epoch;
}
}

struct TxnRefusal::Listing {
    Server& server;
    const std::vector<uint16_t> buckets;
    Listing(Server& owner, std::vector<uint16_t>&& keys) : server(owner), buckets(std::move(keys)) {
        server.txn_count_refused(buckets, 1);
    }
    ~Listing() { server.txn_count_refused(buckets, -1); }
};
void TxnRefusal::drop() {
    if (listed()) delete listing_.exchange(nullptr, std::memory_order_acq_rel);
}
// `keys` visits every key the unit claims on any shard. Several owners can be refused at once:
// one listing stays. Without memory the unit waits unlisted until its next refusal.
template <typename Keys>
void TxnRefusal::list(Server& server, Keys&& keys) {
    if (listed()) return;
    Listing* mine = nullptr;
    try {
        std::vector<uint16_t> buckets;
        keys([&](uint64_t hash) { buckets.push_back(bucket_of(hash)); },
             [&] { buckets.push_back(kNumBuckets); });
        mine = new Listing(server, std::move(buckets));
    } catch (const std::bad_alloc&) {
        return;
    }
    Listing* none = nullptr;
    if (!listing_.compare_exchange_strong(none, mine, std::memory_order_acq_rel)) delete mine;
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
        // Scatter's visitor precedes its claim gate. Merely inspecting a
        // blocked candidate there is expected; a plain install reaching one is not.
        if (!self && !epoch && !decision->aborted.load(std::memory_order_acquire))
            decision->owner->server->note_txn(decision->owner->server->worker_of_shard(shard),
                                              TxnCounter::OrderViolations);
        return;
    }
    if (!self && entry.group && entry.group->group_attempt()) flush_cancel_group_record(entry);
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
// The memory rule of a command inside EXEC (FlatStore::set_task): its own, as outside, and that of
// the EXEC, which is asked once when it begins (multi_exec_oom).
struct MemoryRuleScope {
    FlatStore& store;
    MemoryRuleScope(FlatStore& s, const CommandSpec* spec, bool admitted) : store(s) {
        store.set_task(store.no_touch(), spec && (spec->flags & CmdFlags::NeverOom), admitted);
    }
    ~MemoryRuleScope() { store.set_task(store.no_touch(), false); }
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
    state.refusal.drop();         // a unit that ends without placing every claim
    expiry_instant_close(state);  // a unit whose fragments never all ran
    if (state.server) state.server->atomic_apply_close(state.owner_io, state.apply_open);
    if (!state.admitted) return;
    state.server->atomic_reclaim_room(state.owner_io, state.admission_generation, state.room);
    state.server->atomic_retire_group(state.owner_io, state.admission_generation);
    state.admitted = false;
    state.server->atomic_credit_doorbell(state.owner_io);
}

// Its own versions and those of its children: all name the one word that decides them.
bool multi_owns_record(const MultiExecState& state, const AtomicEntry& entry) {
    return entry.group_epoch == &state.decision.epoch;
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
        server.census_barrier_lower();  // unreachable (one IO thread raises): keep one count
}
#endif

void destroy_multi_state(MultiExecState* state) {
    if (!state) return;
    // Direct owner drivers can destroy a completed attempt without a ROB drain.
    if (state->budget_linked) multi_budget_unlink(*state);
    if (__builtin_expect(atomic_tripwire_enabled(), false)) atomic_tripwire_forget_scope(state);
    if (!multi_records_done(*state)) std::abort();
    // The cut bracket is register-at-dispatch / unregister-at-retire, both on the connection's own
    // IO thread. Reaching destruction still holding it would mean this thread's published cleanup
    // floor is pinned to a dead transaction, so cleanup would stop advancing server-wide. That is
    // an engine invariant, not an input condition; make it loud rather than silently degrading.
    if (state->snapshot_registered) std::abort();
#if TOMO_STRICT_BUILD
    // STRICT11INFO: a reader destroyed before its last claim was placed drops its barrier count.
    if (state->census_barrier.exchange(false, std::memory_order_acq_rel))
        state->server->census_barrier_lower();
#endif
    notify_discard_batch(state->notify.exchange(nullptr, std::memory_order_acq_rel));
    destroy_multi_children(*state);
    release_admission(*state);
    recycle_multi_state(state);
}

bool multi_flush_verb(MultiVerb verb) {
    return verb == MultiVerb::V_flushall || verb == MultiVerb::V_flushdb;
}

bool multi_subscription(MultiVerb verb) {
    return verb == MultiVerb::V_subscribe || verb == MultiVerb::V_unsubscribe ||
           verb == MultiVerb::V_psubscribe || verb == MultiVerb::V_punsubscribe ||
           verb == MultiVerb::V_ssubscribe || verb == MultiVerb::V_sunsubscribe;
}

bool multi_engine_policy_refusal(const Op& op, MultiVerb verb) {
    if ((verb == MultiVerb::V_acl || multi_subscription(verb)) && !clientcompat_post()) return true;
    // These are engine limitations, NOT Redis no_multi flags.
    // FLUSH's range unit still owns a separate placement/decision/collapse
    // lifecycle. Only a malformed FLUSH can queue, as a syntax error. DEBUG
    // loaders replace the whole image at a database boundary of their own. An
    // option does not change that: preparing one inside EXEC would write the
    // dump and swap the libraries before any owner has validated a WATCH.
    return (multi_flush_verb(verb) && command_flush_options_valid(op)) ||
           (verb == MultiVerb::V_debug && op.argc() >= 2 &&
            (op.arg(1).eq_icase("reload") || op.arg(1).eq_icase("loadaof")));
}

// Growth in two steps, so that a command which needs several vectors either gets room in all of
// them or changes none. Capacity doubles, which amortizes the first large transaction too.
template <class T>
std::vector<T> multi_room(const std::vector<T>& current, size_t required) {
    std::vector<T> next;
#ifdef TOMO_EXECSETUP_NO_REUSE
    if (required > current.capacity()) next.reserve(required);
#else
    if (required > current.capacity()) next.reserve(std::max(required, current.capacity() * 2));
#endif
    return next;
}
template <class T>
void multi_move_in(std::vector<T>& current, std::vector<T>& next) noexcept {
    static_assert(std::is_nothrow_move_constructible_v<T>);
    if (!next.capacity()) return;
    next.insert(next.end(), std::make_move_iterator(current.begin()),
                std::make_move_iterator(current.end()));
    current.swap(next);
}

// False leaves the arena as it was, including its capacity.
bool queued_copy(const Op& op, MultiQueuedCommand& out, std::shared_ptr<MultiArgArena> arena = {}) {
    out.spec = op.spec;
    out.verb = multi_verb(op.spec);
    try {
        if (!arena) arena = std::make_shared<MultiArgArena>();
        const size_t first = arena->ranges.size();
        size_t bytes = 0;
        for (uint32_t i = 0; i < op.argc(); ++i) bytes += op.arg(i).n;
        auto more_ranges = multi_room(arena->ranges, first + op.argc());
        auto more_bytes = multi_room(arena->bytes, arena->bytes.size() + bytes);
        multi_move_in(arena->ranges, more_ranges);
        multi_move_in(arena->bytes, more_bytes);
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

MultiBlockingPop multi_blocking_pop(MultiVerb verb) {
    if (verb == MultiVerb::V_blpop) return MultiBlockingPop::Blpop;
    if (verb == MultiVerb::V_brpop) return MultiBlockingPop::Brpop;
    if (verb == MultiVerb::V_blmpop) return MultiBlockingPop::Blmpop;
    if (verb == MultiVerb::V_bzpopmin) return MultiBlockingPop::Bzpopmin;
    if (verb == MultiVerb::V_bzpopmax) return MultiBlockingPop::Bzpopmax;
    if (verb == MultiVerb::V_bzmpop) return MultiBlockingPop::Bzmpop;
    return MultiBlockingPop::None;
}

// The arguments of a frame that is not queued, read like those of a queued command.
struct MultiFrameArgs {
    const Op& op;
    size_t size() const { return op.argc(); }
    std::string_view operator[](size_t i) const { return op.arg(static_cast<uint32_t>(i)).sv(); }
};

// The ordinary dispatch path validates a multi-key command before it may pick
// its one-owner shortcut. EXEC picks a local child itself, so every check whose
// owner handler trusts that validation lives here once, for both paths.
// Use the ordinary parser for both the owner plan and maxmemory's queued
// declaration. A failed parse has no keys. Only EXEC keeps its error bytes.
bool children_stream_keys(Op& op, std::vector<uint32_t>& args) {
    XshardKeyPlan keys;
    const Kind kind = name_is(op, "XREADGROUP") ? Kind::Xreadgroup : Kind::Xread;
    if (!classify_keys(op, kind, keys)) return false;
    for (uint32_t i = 0; i < keys.key_count; ++i) args.push_back(key_arg_for(keys, i));
    return true;
}

template <class Args>
void children_stream_declaration(const CommandSpec& spec, const Args& argv,
                                 std::vector<uint32_t>& args) {
    Op probe;
    probe.spec = &spec;
    for (size_t i = 0; i < argv.size(); ++i)
        if (!probe.push_arg(Slice(argv[i]))) return;
    children_stream_keys(probe, args);
}

// Called after the child ACL check and before routing or claiming any key. A
// refused child names no key. The kinds left out either have a verb of their
// own in prepare_commands or an owner handler that parses its options again.
bool children_validate(Server& server, MultiCommand& cmd) {
    Op& op = *cmd.op;
    const uint32_t flags = op.spec->flags;
    if (flags & CmdFlags::StreamRoute) return children_stream_keys(op, cmd.key_args);
    if (!(flags & CmdFlags::MultiShard) || cmd.queued.verb != MultiVerb::Other) return true;
    Kind kind;
    if (!classify(op, kind)) return true;
    switch (kind) {
        case Kind::Lmove:
        case Kind::Rpoplpush: {
            // A blocking move keeps its pair of keys. Only its wait disappears.
            if (flags & CmdFlags::Blocking) {
                BlockingState block;
                uint32_t first, count, timeout;
                return blocking_classify(op, block.kind) &&
                       blocking_validate(op, block, first, count, timeout);
            }
            bool from_left, to_left;
            return kind == Kind::Rpoplpush || children_lmove(op, from_left, to_left);
        }
        case Kind::Bitop:
            return children_bitop(op);
        case Kind::Copy: {
            bool replace = false;
            return children_copy(server, op, replace);
        }
        case Kind::Sintercard: {
            uint32_t count = 0;
            uint64_t limit = 0;
            return children_sintercard(op, count, limit);
        }
        default:
            return true;
    }
}

// No local handler reads two streams, whatever shard they share.
bool children_need_gather(const MultiCommand& command) {
    return (command.queued.spec->flags & CmdFlags::StreamRoute) && command.key_args.size() > 1;
}

// `argv` is a queued command's arguments or, before it is queued, the frame's.
template <class Args>
void command_key_args(const CommandSpec& spec, MultiVerb verb, const Args& argv,
                      std::vector<uint32_t>& args, Op* child) {
    if (spec.flags & CmdFlags::StreamRoute) {
        // The stream grammar can refuse a command and must say why. An EXEC child
        // therefore takes its keys from children_validate, once its ACL check passed.
        if (!child) children_stream_declaration(spec, argv, args);
        return;
    }
    const MultiBlockingPop blocking = multi_blocking_pop(verb);
    if (blocking == MultiBlockingPop::Blpop || blocking == MultiBlockingPop::Brpop ||
        blocking == MultiBlockingPop::Bzpopmin || blocking == MultiBlockingPop::Bzpopmax) {
        for (uint32_t arg = 1; arg + 1 < argv.size(); arg++) args.push_back(arg);
        return;
    }
    if (blocking == MultiBlockingPop::Blmpop || blocking == MultiBlockingPop::Bzmpop) {
        int64_t parsed = 0;
        const Slice count(argv[2]);
        if (!parse_i64(count, parsed) || parsed < 1 || static_cast<uint64_t>(parsed) > UINT32_MAX ||
            3 + static_cast<uint64_t>(parsed) >= argv.size())
            return;
        for (uint32_t arg = 3; arg < 3 + static_cast<uint32_t>(parsed); arg++) args.push_back(arg);
        return;
    }
    // Use the top-level decoder for both preflight and lowering. A parser
    // may emit an error, so give it private reply storage. EXEC must produce
    // that error just once through its ordinary child execution path. MOVE
    // acquires its second physical key only after namespace translation.
    if ((spec.flags & (CmdFlags::MultiShard | CmdFlags::ScriptRoute)) &&
        verb != MultiVerb::V_move) {
        Op scratch;
        scratch.spec = &spec;
        for (uint32_t i = 0; i < argv.size(); ++i)
            if (!scratch.push_arg(child ? child->arg(i) : Slice(argv[i]))) throw std::bad_alloc();
        Kind kind;
        if (classify(scratch, kind)) {
            XshardKeyPlan plan;
            if (classify_keys(scratch, kind, plan)) {
                for (uint32_t i = 0; i < key_count_for(plan); ++i)
                    args.push_back(key_arg_for(plan, i));
                // Scatter reduces STORE into the destination first. Local
                // dispatch hashes the first key in command argument order.
                if (args.size() == 2 && args[0] > args[1]) std::swap(args[0], args[1]);
            }
            return;
        }
    }
    if (spec.first_key <= 0 || spec.key_step <= 0) return;
    const uint32_t last = spec.last_key < 0
                              ? static_cast<uint32_t>(argv.size() - 1)
                              : std::min<uint32_t>(static_cast<uint32_t>(spec.last_key),
                                                   static_cast<uint32_t>(argv.size() - 1));
    for (uint32_t arg = static_cast<uint32_t>(spec.first_key); arg <= last;
         arg += static_cast<uint32_t>(spec.key_step))
        args.push_back(arg);
}
void command_key_args(const MultiQueuedCommand& queued, std::vector<uint32_t>& args,
                      Op* child = nullptr) {
    command_key_args(*queued.spec, queued.verb, queued.argv, args, child);
}

// True when a queued SORT will READ keys derived from its elements. Such a command touches shards
// that no key of the transaction names, so it cannot be executed as an ordinary one-key Local child:
// see the participation note in prepare_commands().
bool multi_sort_dereferences(const MultiQueuedCommand& queued) {
    if (!(queued.verb == MultiVerb::V_sort) && !(queued.verb == MultiVerb::V_sort_ro)) return false;
    SortLookups lookups;
    const uint32_t argc = static_cast<uint32_t>(queued.argv.size());
    for (uint32_t i = 2; i < argc; i++) {
        const Slice word(queued.argv[i]);
        if (word.eq_icase("limit") && i + 2 < argc) {
            i += 2;
        } else if (word.eq_icase("store") && i + 1 < argc) {
            ++i;
        } else if (word.eq_icase("by") && i + 1 < argc) {
            ++i;
            lookups.add_by(i, Slice(queued.argv[i]));
        } else if (word.eq_icase("get") && i + 1 < argc) {
            lookups.add_get(Slice(queued.argv[++i]));
        }
    }
    return lookups.any();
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

    auto* account = command.op->output_account();
    command.op->reset();
    if (account) command.op->bind_output(*account);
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
    // The library registry belongs to no connection, and FCALL children on any owner call into it.
    // A FUNCTION child therefore runs at its place among the children, as CONFIG does, and not
    // with the connection-local children at retirement: a function deleted, loaded or replaced by
    // an earlier child is that for the FCALL behind it.
    if (command.queued.verb == MultiVerb::V_function) return MultiCommandKind::Admin;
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
        // The ordinary scatter dispatcher deliberately retains multi-stream and HLL gather
        // even on one shard. Its local handlers cannot perform these operations.
        // Reuse that same lowering inside EXEC (including its transaction cut).
        if (children_need_gather(command) || command.queued.verb == MultiVerb::V_pfmerge ||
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
bool state_writes_key(const MultiExecState& state, const WatchRecord& watched, int32_t shard) {
    const auto found = state.write_key_set.find(
        MultiWriteKey{watched.slice().sv(), watched.hash, shard, watched.ns});
    return found != state.write_key_set.end() && found->signals_watch;
}

// Finds a key among the claims of its shard during EXEC or group preparation. The lists themselves
// stay as they are, in the order of the commands.
//
// A claim is larger than a cache line, so a scan reads one line for each. One line of the table
// describes kLine claims. Up to that many a shard is scanned and nothing is allocated. Beyond, a
// lookup reads a line of the table and then only the claim it finds.
class MultiClaimIndex {
    struct Entry {
        uint64_t hash = 0;
        uint32_t slot = 0;
        uint32_t claim = 0;  // one-based, 0 is a free entry
    };
    static constexpr size_t kLine = 64 / sizeof(Entry);
    static_assert(sizeof(TxnClaim) >= 64);

public:
    explicit MultiClaimIndex(MultiExecState& state) : state_(&state) {}
    MultiClaimIndex() = default;
    static constexpr size_t kInline = 64 / sizeof(TxnClaim*);

    TxnClaim* find(uint32_t slot, const TxnKeyName& key) {
        return find(state_->claims[slot], slot, key, kLine);
    }
    TxnClaim* find(std::vector<TxnClaim>& claims, uint32_t slot, const TxnKeyName& key,
                   size_t limit) {
        const auto same = [&](const TxnClaim& claim) {
            TOMO_TXN_REGISTRY_VISIT();
            TOMO_EXECLIN_VISIT(claim);
            return claim.hash == key.hash() && claim.key == key;
        };
        if (!indexed_[slot]) {
            if (claims.size() <= limit) {
                const auto found = std::find_if(claims.begin(), claims.end(), same);
                return found == claims.end() ? nullptr : &*found;
            }
            indexed_.set(slot);
            for (uint32_t i = 0; i < claims.size(); ++i) insert({claims[i].hash, slot, i + 1});
        }
        for (size_t at = home(key.hash(), slot); table_[at].claim; at = next(at)) {
            TOMO_EXECLIN_VISIT(claim);
            if (table_[at].hash == key.hash() && table_[at].slot == slot &&
                same(claims[table_[at].claim - 1]))
                return &claims[table_[at].claim - 1];
        }
        return nullptr;
    }
    // One claim per key, in the strongest mode asked for.
    void add(uint32_t slot, TxnKeyName key, TxnClaimMode mode) {
        add(state_->claims[slot], slot, std::move(key), mode, true, kLine);
    }
    void add(std::vector<TxnClaim>& claims, uint32_t slot, TxnKeyName&& key, TxnClaimMode mode,
             bool borrow, size_t limit = kInline) {
        if (TxnClaim* claim = find(claims, slot, key, limit)) {
            if (mode == TxnClaimMode::Write) claim->mode = mode;
            return;
        }
        const uint64_t hash = key.hash();
        if (!borrow) key = TxnKeyName(database_owned_key(key.slice()));
        claims.push_back({std::move(key), hash, mode, {}});
        if (indexed_[slot]) insert({hash, slot, static_cast<uint32_t>(claims.size())});
    }

private:
    size_t next(size_t at) const { return (at + 1) & (table_.size() - 1); }
    // The router reads the low bits. A whole-shard claim has hash 0 on every shard.
    size_t home(uint64_t hash, uint32_t slot) const {
        return ((hash + slot * 0x9e3779b97f4a7c15ULL) >> 32) & (table_.size() - 1);
    }
    void put(const Entry& entry) {
        size_t at = home(entry.hash, entry.slot);
        while (table_[at].claim) {
            TOMO_EXECLIN_VISIT(claim);
            at = next(at);
        }
        table_[at] = entry;
    }
    void insert(const Entry& entry) {
        if (2 * ++used_ > table_.size()) {
            // The first table has room for every key the commands name.
            size_t keys = 0;
            if (table_.empty() && state_)
                for (const auto& command : state_->commands)
                    keys += command->key_args.size() +
                            (command->scatter ? command->scatter->key_count : 0);
            const auto old =
                std::exchange(table_, std::vector<Entry>(std::bit_ceil(2 * std::max(keys, used_))));
            for (const Entry& earlier : old)
                if (earlier.claim) put(earlier);
        }
        put(entry);
    }

    MultiExecState* state_ = nullptr;
    std::vector<Entry> table_;  // at most half full
    size_t used_ = 0;
    std::bitset<256> indexed_;  // by slot, whose bound is the shard count
};

#if TOMO_STRICT_BUILD
bool strict_command_writes(const MultiCommand& command) {
    if (command.queued.verb == MultiVerb::V_pfcount) return false;
    // command_key_args includes SORT's STORE destination, respecting BY/GET grammar.
    if (command.queued.verb == MultiVerb::V_sort && command.key_args.size() == 1) return false;
    return command.queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite);
}
#endif
#if TOMO_STRICT_BUILD
// strict_command_writes only exempts PFCOUNT and SORT without STORE; a
// loader child (DEBUG RELOAD/LOADAOF) and every atomic group stay writers.
bool strict_multi_command_writes(const MultiCommand& command) {
    const auto* child = command.scatter;
    const bool loader =
        child && (child->kind == Kind::DebugReload || child->kind == Kind::DebugLoadAof);
#ifdef TOMO_STRICT4MK_NC_LOADER_READONLY
    return strict_command_writes(command) &&
           ((command.queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) ||
            (child && child->atomic_group) ||
            loader);  // negative control: loaders and atomic groups taken for readers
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
    MultiWriteKey candidate{key.sv(), FlatStore::hash_key(key), shard, static_cast<uint8_t>(key.ns),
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

void txn_add_claim(std::vector<TxnClaim>& claims, Slice key, TxnClaimMode mode, bool whole = false,
                   bool borrow = false) {
    const auto hash = whole ? 0 : FlatStore::hash_key(key);
    TxnKeyName name = whole ? TxnKeyName{} : TxnKeyName::borrowed(key, hash);
    for (auto& claim : claims) {
        TOMO_EXECLIN_VISIT(claim);
        if (claim.hash == hash && claim.key == name) {
            if (mode == TxnClaimMode::Write) claim.mode = mode;
            return;
        }
    }
    if (!whole && !borrow) name = TxnKeyName(database_owned_key(key));
    claims.push_back({std::move(name), hash, mode});
}
[[maybe_unused]] void txn_add_arena_claim(std::vector<TxnClaim>& claims, Slice key,
                                          TxnClaimMode mode, bool whole = false) {
    txn_add_claim(claims, key, mode, whole, true);
}

void txn_cap_claims(std::vector<TxnClaim>& claims, std::vector<TxnClaim>* exact = nullptr) {
    if (claims.size() <= kTxnClaimsPerShard) return;
    TxnClaimMode mode = TxnClaimMode::Read;
    for (const auto& claim : claims)
        if (claim.mode == TxnClaimMode::Write) mode = claim.mode;
    // The exact list is already unique. Preserve script arena borrows and owned key bytes.
    if (exact)
        *exact = std::move(claims);
    else
        claims.clear();
    claims.push_back({{}, 0, mode});
}

// Compact only the owner preparation list, before publication. A local
// command has one shard throughout. Positions in the table are one-based.
void distinct_local_args(MultiCommand& command) {
    auto& args = command.key_args;
    std::vector<uint32_t> slots(std::bit_ceil(2 * args.size()));
    size_t count = 0;
    for (uint32_t arg : args) {
        const Slice key = command.op->arg(arg);
        size_t at = (FlatStore::hash_key(key) >> 32) & (slots.size() - 1);
        while (slots[at] && !command.op->arg(args[slots[at] - 1]).key_eq(key))
            at = (at + 1) & (slots.size() - 1);
        if (slots[at]) continue;
        args[count++] = arg;
        slots[at] = count;
    }
    args.resize(count);
    command.key_shards.resize(count);
}

// IO-only discovery. A slot is stable once assigned, including at 256 shards:
// 255 is the unused marker until all 256 participants have been discovered.
uint32_t ensure_state_slot(MultiExecState& state, int32_t sid) {
    if (state.shard_slots.empty()) return static_cast<uint32_t>(sid);
    if (state.shard_slots[sid] != 255 || state.claims.size() == 256) return state.shard_slots[sid];
    const auto slot = state.claims.size();
    if (slot < state.spare_claims.size())
        state.claims.push_back(std::move(state.spare_claims[slot]));
    else
        state.claims.emplace_back();
    if (slot < state.spare_shard_commands.size())
        state.shard_commands.push_back(std::move(state.spare_shard_commands[slot]));
    else
        state.shard_commands.emplace_back();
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
void add_watched_shards(MultiExecState& state) {
    for (const auto& list : state.watched)
        for (const WatchGroup& group : list->groups) add_state_shard(state, group.shard);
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
    MultiClaimIndex index(state);
    for (const auto& command : state.commands) {
        if (!command_has_owner_work(*command)) continue;
        const auto* child = command->scatter;
        const bool loader =
            child && (child->kind == Kind::DebugReload || child->kind == Kind::DebugLoadAof);
        // A FUNCTION child changes the registry when it runs and cannot be taken back. An EXEC
        // that only reads may run its children a second time (strict order collects, validates
        // and repeats), so one with a FUNCTION child is no such EXEC.
        const bool registry = command->queued.verb == MultiVerb::V_function;
        const bool writes =
#if TOMO_STRICT_BUILD
            strict_multi_command_writes(*command) || loader || registry
#else
            (command->queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) ||
            (child && child->atomic_group) || loader || registry
#endif
            ;
        state.read_only &= !writes;
        const auto mode = writes ? TxnClaimMode::Write : TxnClaimMode::Read;
        const auto claim = [&](int32_t shard, uint32_t arg) {
            const Slice key = command->op->arg(arg);
            index.add(ensure_state_slot(state, shard),
                      TxnKeyName::borrowed(key, FlatStore::hash_key(key)), mode);
        };
        for (size_t i = 0; i < command->key_args.size(); ++i)
            claim(command->key_shards[i], command->key_args[i]);
        // A local write needs only the first position of each key for private
        // installation. Its handler, journal and observers still use the full Op.
        if (writes && command->kind == MultiCommandKind::Local &&
            command->key_args.size() > MultiClaimIndex::kInline) {
            distinct_local_args(*command);
        }
        if (child)
            for (uint32_t i = 0; i < child->key_count; ++i)
                claim(child->keys[i].shard, child->keys[i].arg);
        const bool whole =
            loader || (command->queued.verb == MultiVerb::V_scan) ||
            (child && ((child->kind == Kind::Sort && child->sort_options.deref) ||
                       child->kind == Kind::AllShards || child->kind == Kind::DatabaseInfo ||
                       child->kind == Kind::DbsizeExact || child->kind == Kind::RandomKey ||
                       child->kind == Kind::Keys));
        if (whole)
            for (int32_t sid : command->participants)
                index.add(state.slot(sid), {},
                          loader || (writes && child && child->kind == Kind::AllShards)
                              ? TxnClaimMode::Write
                              : TxnClaimMode::Read);
    }
    // WATCH keys are part of placement's conflict set even when no queued
    // command accesses them. Inactive namespace aliases are validation-only.
    for (const auto& list : state.watched)
        for (const WatchGroup& group : list->groups)
            for (const WatchRecord& watched : list->on(group.shard)) {
                if ((*state.database_map)[watched.key->db] != watched.ns) continue;
                const auto mode = state_writes_key(state, watched, group.shard)
                                      ? TxnClaimMode::Write
                                      : TxnClaimMode::Read;
                index.add(state.slot(group.shard),
                          TxnKeyName::borrowed(watched.slice(), watched.hash), mode);
            }
    // The vectors already own every deduplicated intent. Keep their spill
    // through retirement. Allocation failure still unwinds in prepare_commands.
    // Keep the cold sweep for genuine whole-shard commands, inactive
    // WATCH aliases and synthetic/unprepared cleanup states.
    if (!state.read_only) {
        for (auto& key : state.write_keys)
            key.claim_finalizes =
                index.find(state.slot(key.shard),
                           TxnKeyName::borrowed(
                               Slice(key.key.data(), static_cast<uint32_t>(key.key.size()), key.ns),
                               key.hash)) != nullptr;
    }
}

// Stable command ids skip the reserved ordinal. Only the variant tables
// are indexed by id. Resolve OFF by name if the queue captured an observing
// spec, and leave an already clean spec alone.
const CommandSpec* multi_child_spec(const CommandSpec* spec, bool observing, bool tls) {
    if (observing)
        spec = command_notify_variant(spec);
    else if (spec->flags & CmdFlags::NotifySelected)
        spec = command_lookup(Slice(spec->name));
    return tls ? command_tls_variant(spec) : spec;
}

bool prepare_commands(Server& server, MultiExecState& state, std::vector<MultiQueuedCommand>& queue,
                      Op* root = nullptr) {
    // One decision for all. The events of the children hang on the root, for it is what retires, so it reports
    // if they do. It can have been read long before, and what is observed can have changed since. A row that
    // reports already stays: it can be a tracking receipt.
    const bool reports = server.configured_notify_events() || server.save_schedule_armed() ||
                         server.climon_armed();
    const bool tls = state.client->is_tls();
    if (reports && root && !(root->spec->flags & CmdFlags::NotifySelected))
        root->spec = multi_child_spec(root->spec, true, tls);
    try {
        // Children are construction storage until EXEC commits. Bound
        // their aggregate separately. The public sink charges wire bytes
        // once, including the array header, at in-order assembly.
        if (const auto hard = state.client->output_account().hard.load(std::memory_order_relaxed)) {
            state.child_output = std::make_unique<output_limit::Account>();
            state.child_output->hard.store(hard, std::memory_order_relaxed);
        }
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
        AclPlan users(state.client->acl_user_idx());
        ScriptExecView scripts;  // what the children so far have done to the script cache
        // Scripts without keys run together where this unit works already, so that they add no
        // participant. Older frames of the connection can hold them to their own shard.
        int32_t keyless = state.client->keyless_shard();
        const auto keyless_shard = [&] {
            if (keyless < 0) {
                keyless = state.shards.empty()
                              ? script_keyless_shard(server, *state.client, state.owner_io)
                              : state.shards.front();
                state.client->set_keyless_shard(keyless);
            }
            return keyless;
        };
        for (MultiQueuedCommand& queued : queue) {
            std::unique_ptr<MultiCommand> command;
            if (!state.spare_commands.empty()) {
                command = std::move(state.spare_commands.back());
                state.spare_commands.pop_back();
            } else
                command = std::make_unique<MultiCommand>();
            if (swaps) command->watch_map = std::make_unique<DatabaseMap::Map>(routing_map);
            command->notify_order_base = state.commands.size();
            queued.spec = multi_child_spec(queued.spec, reports, tls);
            command->queued = std::move(queued);
            command->blocking_pop = multi_blocking_pop(command->queued.verb);
            if (!make_child_op(*command)) return false;
            if (state.child_output) command->op->bind_output(*state.child_output);
            command_key_args(command->queued, command->key_args, command->op.get());
            if constexpr (!kSingleDatabase)
                multidb_stamp(server, *command->op, logical_db, routing_map);
            uint32_t acl_denied_arg = UINT32_MAX;
            const AclDeniedReason acl_denied =
                users.check(*command->queued.spec, *command->op, &acl_denied_arg);
            if (acl_denied != AclDeniedReason::None) {
                command->kind = MultiCommandKind::Prebuilt;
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
                    const std::string object =
                        acl_denied != AclDeniedReason::Command &&
                                acl_denied_arg < command->queued.argv.size()
                            ? std::string(command->queued.argv[acl_denied_arg])
                            : acl_command_full_name(*command->op);
                    const std::string username = users.username();
                    acl_log_denial(server.thread(state.owner_io), *state.client, acl_denied,
                                   Slice(object.data(), static_cast<uint32_t>(object.size())),
                                   Slice(username));
                }
            } else if (multi_flush_verb(command->queued.verb)) {
                // Valid FLUSH is refused at queue time. Never open a range unit in EXEC.
                reply_syntax(command->op->sink());
                command->kind = MultiCommandKind::Prebuilt;
            } else if (!children_validate(server, *command)) {
                command->kind = MultiCommandKind::Prebuilt;
            } else {
                command->key_shards.reserve(command->key_args.size());
                for (uint32_t arg : command->key_args) {
                    const uint64_t hash = FlatStore::hash_key(command->op->arg(arg));
                    command->key_shards.push_back(server.router().shard_of(hash));
                }
                command->kind = classify_multi_command(*command);
            }
            if (command->kind != MultiCommandKind::Prebuilt &&
                command->blocking_pop != MultiBlockingPop::None) {
                if (!validate_multi_blocking_timeout(*command->op, command->blocking_pop)) {
                    command->kind = MultiCommandKind::Prebuilt;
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
            if (command->queued.spec->flags & CmdFlags::ScriptRoute)
                command->op->set_script_user(users.script_user(state.lent_users));
            if (command->kind == MultiCommandKind::Scan &&
                !((command->queued.spec->flags & CmdFlags::ScriptRoute)
                      ? script_exec_prepare(server, *command->op, scripts, command->script,
                                            keyless_shard())
                      : command_prepare_scan_route(
                            server, *command->op, state.client->ifid_thread(), state.client->id())))
                command->kind = MultiCommandKind::Prebuilt;
            if (command->kind == MultiCommandKind::IoLocal &&
                command->queued.verb == MultiVerb::V_script)
                script_exec_note(scripts, *command->op);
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
                    // CONFIG fragments share one apply verdict and one drain,
                    // including when EXEC drives the scatter itself.
                    if (command->scatter->kind == Kind::AllShards &&
                        command->op->cmd_name().eq_icase("config"))
                        command->op->attach_scatter_state(command->scatter);
                    xshard_multi_child_bind(*command->scatter, &state, state.client);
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
                    if (command->scatter->kind == Kind::Sort &&
                        command->scatter->sort_options.deref)
                        for (uint32_t sid = 0; sid < server.nshards(); sid++)
                            add_shard(command->participants, static_cast<int32_t>(sid));
                } else if (prepared == ScatterPrepare::Error) {
                    // Validation errors are execution-time array elements, just as they are when
                    // the same syntactically valid command is run outside MULTI.
                    command->kind = MultiCommandKind::Prebuilt;
                }
            }
            if (__builtin_expect(users.changes(), false) &&
                command->kind != MultiCommandKind::Prebuilt) {
                users.note(*command->op);
                state.config_users |= command->op->cmd_name().eq_icase("config");
            }
            // A child that has its answer already (a refused one too) runs nowhere and names no
            // key. Every shard that a key of this unit names has to be a participant: write keys
            // and claims look up the shard's slot, and a shard without one has none.
            if (command->kind == MultiCommandKind::Prebuilt) {
                command->key_args.clear();
                command->key_shards.clear();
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
            // PUBSUB asks the homes of the channels too, between two commands of the EXEC.
            state.has_subscription |= command->kind == MultiCommandKind::IoLocal &&
                                      (multi_subscription(command->queued.verb) ||
                                       command->op->cmd_name().eq_icase("pubsub"));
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
        state.script_flush = scripts.flushed;
        // Preserve the pre-compaction task order: command participants first,
        // then WATCH-only participants. All slots exist before publication.
        add_watched_shards(state);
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
                               child->kind == Kind::DatabaseInfo ||
                               child->kind == Kind::DbsizeExact || child->kind == Kind::Keys)))
                    state.strict_broad = true;
            }
            // A read that spans owners reads its keys a second time if a write falls
            // between its fragments and it had started without claims. So it starts with them:
            // the last owner to place them draws the one cut and instant that all of them read
            // by. A whole-shard claim holds up every writer of the shard (a SCAN step took 270 ms
            // that way against 1-4 ms), so a reader that needs one does not.
            state.strict_claim_first =
                state.shards.size() > 1 && !state.strict_broad &&
                std::none_of(state.claims.begin(), state.claims.end(), [](const auto& claims) {
                    return std::any_of(claims.begin(), claims.end(),
                                       [](const TxnClaim& claim) { return claim.key.empty(); });
                });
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
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
        pool = session->pool;
    }
#endif
    auto* state = pool ? std::exchange(pool->idle, nullptr) : nullptr;
    if (state) {
        ++pool->reuses;
        server.note_txn_own(owner_io, TxnCounter::SetupStateReuses);
    } else
        state = new (std::nothrow) MultiExecState;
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

// Null leaves the lists with the session, for the next visit of the closing connection.
MultiExecState* prepare_unwatch_state(Server& server, Client& client, uint32_t owner_io,
                                      MultiSession& session, MultiStateKind kind,
                                      MultiFinalReply reply) {
    MultiExecState* state = allocate_state(server, client, owner_io, kind);
    if (!state) return nullptr;
    try {
        state->watched = session.watched.lists;
        add_watched_shards(*state);
    } catch (const std::bad_alloc&) {
        delete state;
        return nullptr;
    }
    session.watched.clear();
    state->final_reply = reply;
    state->reset_watch = true;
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
    if (state.unsaved) {
        state.server->aof().reply_unsaved(public_op);
        return;
    }
#if TOMO_STRICT_BUILD
    if (!state.strict_single_reply)
#endif
        reply_array_header(public_op.sink(), state.commands.size());
    if (state.child_output && state.child_output->refused.load(std::memory_order_acquire)) {
        if (auto* account = public_op.output_account())
            account->refused.fetch_or(state.child_output->refused.load(std::memory_order_relaxed),
                                      std::memory_order_release);
        return public_op.fail_reply();
    }
    for (const auto& command : state.commands) {
        if (command->op->reply.failed()) return public_op.fail_reply();
        public_op.sink().append(command->op->reply.data(), command->op->reply.size());
    }
}

void complete_child_zc(Shard& shard, Op& op) {
    if (!op.zc_ptr || op.zc_shard < 0) return;
    op.sink().append(op.zc_ptr, op.zc_len);
    op.sink().append("\r\n", 2);
    shard.store().unborrow(op.zc_ptr);
    op.zc_ptr = nullptr;
    op.zc_len = 0;
    op.zc_shard = -1;
}

bool load_clone(Shard& shard, Slice key, KvObj* visible, KvObj*& clone) {
    clone = nullptr;
    if (!visible) return true;
    if (visible->is_type(Type::Hash))
        hash_ttl_judged(shard.store(), visible, shard.now_ms());  // the copy is its own
    ObjectImage image;
    if (!serialize_object(visible, image)) return false;
    return load_object_image(key, image, shard.type_limits(), clone, shard.store()) ==
               SnapshotHookStatus::Ok &&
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
// this anonymous namespace, next to multi_task_owns_record().
std::atomic<uint64_t> g_exec_order_late{0};

// A unit with claims waits until every ticket up to that of a version it meets is decided. The
// watermark says so, normally before the next turn. Commits that overlap can keep it from moving,
// so an owner that has waited once asks the committers (Server::atomic_commit_ask). With nothing else
// to do it sleeps until the next of them closes.
bool txn_ticket_decided(Server& server, uint8_t& noted, uint64_t ticket) {
    constexpr uint8_t kWaited = 64;
    if (server.atomic_commit_decided(ticket, noted & kWaited)) return true;
    noted |= kWaited;
    return server.await_commit(ticket);
}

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
    shard.store().atomic_visit_unit_records(
        hash, key, wildcard,
        [&](AtomicEntry& entry) {
            if (multi_owns_record(state, entry)) return;
            uint64_t epoch = entry.group_epoch ? entry.group_epoch->load(std::memory_order_acquire)
                                               : entry.epoch;
            if (auto* decision = multi_record_decision(entry))
                if (decision->aborted.load(std::memory_order_acquire)) return;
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
                !txn_ticket_decided(server, state.execution_noted[state.slot(shard.id())], epoch)) {
                server.note_txn(server.worker_of_shard(shard.id()), TxnCounter::Waits);
                ready = false;
            }
        },
        server.atomic_snapshot());
    return ready;
}

enum class TxnBlind : uint8_t { Clear, Completing, Crossing };
TxnBlind txn_blind_scan(Shard& shard, std::span<const TxnClaim> claims,
                        const void* own = nullptr) {
    if (!shard.store().atomic_may_have_blind_records()) {
        if (auto* server = shard.server())
            ++exec1s_counters[server->worker_of_shard(shard.id())].blind_clear;
        return TxnBlind::Clear;
    }
    TxnBlind result = TxnBlind::Clear;
    for (const auto& claim : claims)
        shard.store().atomic_visit_unit_records(
            claim.hash, txn_claim_slice(claim), claim.key.empty(),
            [&](AtomicEntry& entry) {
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
            },
            UINT64_MAX);
    return result;
}

// An undecided blind group refused this EXEC's arrival or placement on one shard. The claim
// lists of all shards are complete before publication.
[[gnu::cold, gnu::noinline]] void multi_refused(MultiExecState& state) {
    state.refusal.list(*state.server, [&](auto&& key, auto&& whole_shard) {
        for (const auto& claims : state.claims)
            for (const auto& claim : claims) claim.key.empty() ? whole_shard() : key(claim.hash);
    });
}

enum class MultiPrepareWrite : uint8_t { Ready, Retry, Error };

MultiPrepareWrite prepare_write_key(Server& server, MultiExecState& state, Shard& shard, Slice key,
                                    uint64_t hash, uint32_t owner_thread_id,
                                    const void* watch_token = nullptr,
                                    std::atomic<uint32_t>* watch_refs = nullptr,
                                    bool signal_watch = true, const Slice* replacing = nullptr,
                                    bool* replacement_installed = nullptr,
                                    bool* replacement_new = nullptr, KvObj** deferred = nullptr) {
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
            state.origin_conn_id,
            [&state](const AtomicEntry& entry) { return multi_owns_record(state, entry); }))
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
    if (replacing && shard.store().maxmemory_enabled()) {
        // A lone owner finishes this single command and the decision in
        // one uninterrupted pass. Conflicting history, a watched transaction
        // or additional participants keep the normal versioned path.
        int64_t number;
        if (deferred && !parse_i64(*replacing, number) && state.commands.size() == 1 &&
            state.shards.size() == 1 && state.watched.empty() && !state.aof_group &&
            server.atomic_inflight(2) == 1 &&
            server.atomic_snapshot() == server.atomic_commit_drawn()) {
            *deferred = shard.store().exec_overwrite_target(hash, key, *replacing, &state);
            if (*deferred) {
                *replacement_installed = true;
                *replacement_new = false;
                return MultiPrepareWrite::Ready;
            }
        }
        replacing = nullptr;
    }
    FlatStore::SlotPromise promise(shard.store(), 1);
    if (!promise) return MultiPrepareWrite::Error;

    shard.store().atomic_set_read_context(UINT64_MAX, state.origin_conn_id);
    KvObj* visible = shard.store().find(hash, key);
    KvObj* clone = nullptr;
    bool loaded = true;
    if (replacing) {
        int64_t integer = 0;
        clone = parse_i64(*replacing, integer) ? shard.store().make_set_int(key, integer)
                                               : shard.store().make_set_string(key, *replacing);
        loaded = clone != nullptr;
    } else {
        // The last writer owns an isolated row overlay until its
        // decision. A deadline table or another command in the same
        // transaction still requires a fully independent image.
        if (visible && visible->is_type(Type::Hash) && !shard.store().maxmemory_enabled() &&
            state.commands.size() == 1 && state.commands.front()->op) {
            const auto name = state.commands.front()->op->cmd_name();
            if (name.eq_icase("hset") || name.eq_icase("hmset") || name.eq_icase("hsetnx") ||
                name.eq_icase("hincrby") || name.eq_icase("hincrbyfloat"))
                loaded = hash_exec_clone(shard, visible, clone);
        }
        if (loaded && !clone) loaded = load_clone(shard, key, visible, clone);
    }
    if (!loaded) {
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
            &state.shard_aborted[state.slot(shard.id())], owner_refs, entry) ||
        !promise.admit(hash, key, clone)) {
        shard.store().atomic_discard_plain(entry);
        if (clone) kvobj_free(clone);
        shard.store().atomic_clear_read_epoch();
        return MultiPrepareWrite::Error;
    }
    KvObj* installed = clone;
    const KvObj* const over =
        visible ? nullptr : shard.store().atomic_state_before(hash, key);
    shard.store().atomic_install_transaction(hash, key, entry, installed);
    if (over) notify_state_over(shard, shard.notify_source(), hash, key, over);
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

// One owner-private continuation per participant. Do not carry pointers,
// a store read context or capacity promises across a task return. A local
// read without a registered cut cannot be split. Lua cannot suspend inside
// the prepare callback. The cursor also survives migration with the task.
struct MultiKeySlice {
    MultiOwnerRetryNode& progress;
    slices::Kind kind;
    uint32_t begin, end, count;
    uint64_t start;
    MultiKeySlice(MultiOwnerRetryNode& p, slices::Kind k, uint32_t n)
        : progress(p),
          kind(k),
          begin(p.key_cursor),
          end(begin + slices::targets[k].issue(n - begin, slices::grant)),
          count(n),
          start(slices::clock_ns()) {}
    void resume(Shard& shard, Op& op) {
        if (begin && progress.key_hint) {
            if (auto& slot = shard.notify_state_slot()) {
                slot->arg_source = &op;
                slot->arg_hint = progress.key_hint;
            }
        }
    }
    bool more(Shard& shard, Op& op) {
        slices::Measurement{kind, end - begin}.finish(start, slices::clock_ns());
        stop(progress, shard, op, end == count ? 0 : end);
        return end != count;
    }
    // The next visit goes on at this key.
    static void stop(MultiOwnerRetryNode& progress, Shard& shard, const Op& op, uint32_t at) {
        const auto& slot = shard.notify_state_slot();
        progress.key_hint = slot && slot->arg_source == &op ? slot->arg_hint : 0;
        progress.key_cursor = at;
    }
};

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
    // A wide DEL can have only one unique key.
    if (command.op->argc() > MultiClaimIndex::kInline &&
        state.owner_retries[state.slot(shard.id())].key_phase == 2)
        return true;
    // prepare_write_key performs its full preflight before installing.
    if (command.key_args.size() == 1)
        return command.key_shards.front() != shard.id() || prepare(command.key_args.front());
    const uint32_t* unique = command.key_args.data();
    uint32_t count = command.key_args.size();
    uint32_t small[MultiClaimIndex::kInline];
    if (count <= MultiClaimIndex::kInline) {
        // No scratch allocation. Wide local lists were compacted before dispatch.
        uint32_t used = 0;
        for (uint32_t arg : command.key_args) {
            uint32_t j = 0;
            while (j < used && !command.op->arg(small[j]).key_eq(command.op->arg(arg))) ++j;
            if (j == used) small[used++] = arg;
        }
        count = used;
        unique = small;
    }
    auto& progress = state.owner_retries[state.slot(shard.id())];
    const bool sliced = count > MultiClaimIndex::kInline &&
                        !(command.op->spec->flags & CmdFlags::ScriptRoute) &&
                        (slices::threshold || progress.key_phase || progress.key_cursor);
    std::optional<MultiKeySlice> part;
    if (sliced && !progress.key_phase) part.emplace(progress, slices::ExecTouch, count);
    // Multi-key handlers must preflight every key before the first install.
    // For one key, prepare_write_key already performs these checks before its
    // only install, including the ordering falsifiers and snapshot retry.
    if (!progress.key_phase && count > 1) {
        for (uint32_t i = part ? part->begin : 0; i < (part ? part->end : count); ++i) {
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
    }
    if (part && part->more(shard, *command.op)) return false;
    if (sliced) {
        progress.key_phase = 1;
        part.emplace(progress, slices::ExecInstall, count);
        part->resume(shard, *command.op);
    }
    for (uint32_t i = part ? part->begin : 0; i < (part ? part->end : count); ++i)
        if (!prepare(unique[i])) {
            shard.store().atomic_clear_read_epoch();
            return false;
        }
    if (part && part->more(shard, *command.op)) {
        shard.store().atomic_clear_read_epoch();
        return false;
    }
    progress.key_phase = 0;
    return true;
}

// Read-only units borrow MGET's registered cut. Write units read newest committed
// under their claims and enforce the publication watermark through rule P.
uint64_t multi_read_cut(const MultiExecState& state) {
#if TOMO_STRICT_BUILD && !defined(TOMO_STRICT3_READ_PUBLICATION_CUT)
    if (state.read_only)
        return order::read_collect ? order::read_collect->cut : state.server->atomic_snapshot();
#endif
    if (!state.read_only) return UINT64_MAX;
#if TOMO_STRICT_BUILD
    return state.snapshot;
#else
    return state.read_cut;
#endif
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
    const SlowlogArm arm{command.slow_threshold, 0, false, true};
    // EXEC's histogram is retired separately with its accumulated active slices.
    // This direct recorder only emits the slowlog; its start argument is unused.
    slowlog_record(owner, state.origin_conn_id, *command.op,
                   command.slow_ns.load(std::memory_order_relaxed), state.now_cut_ms, arm, true, 0);
}

// multi_runs_in_place lets no unit through with a command that can put itself off. Should one do so
// all the same, what ran before it is visible and stays, and the unit cannot be repeated: that
// child answers an error, the others run, and the unit is decided. Builds for tests stop here.
[[gnu::cold, gnu::noinline]] void multi_refused_in_place(MultiExecState& state,
                                                         MultiCommand& command, Shard& shard) {
    const Slice name = command.op->cmd_name();
    std::fprintf(stderr,
                 "EXEC: %.*s did not run in place and answered an error. "
                 "This is a bug, please report it.\n",
                 static_cast<int>(name.n), name.p);
#if defined(TOMO_ACCOUNTING_ABORT) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    std::abort();
#endif
    state.server->note_txn_own(state.server->worker_of_shard(shard.id()),
                               TxnCounter::ExecInPlaceRefused);
    shard.store().atomic_clear_read_epoch();
    command.op->clear_reply();
    reply_err(command.op->sink(), "ERR internal error, the command did not run");
}

// Whether this owner may run the whole EXEC on the values themselves.
//
// A private version hides what a unit has written until its decision, and takes it back if the
// decision is against it. A unit needs neither when one owner executes all of it in this call and
// nothing can stop or refuse it on the way: no other task sees the shard before the decision, and
// the decision is certain. It is then what a single-owner script is, and takes the same rule: it
// edits in place unless a key it names has versions, or somebody who needs one (a script's pin,
// another unit's intent, a read that is kept). docs/design/versions.md has the argument in full.
//
// Asked before the first command. The answer holds to the end of the call because only this
// owner could change it.
bool multi_runs_in_place([[maybe_unused]] MultiExecState& state, [[maybe_unused]] Shard& shard,
                         [[maybe_unused]] const std::vector<uint32_t>& commands) {
#if TOMO_STRICT_BUILD
    return false;  // strict readers certify a key by its versions
#else
    if (state.read_only || state.shards.size() != 1 || state.aof_group ||
        state.decision.phase.load(std::memory_order_acquire) != TxnPhase::Executing ||
        state.decision.aborted.load(std::memory_order_acquire))
        return false;
    FlatStore& store = shard.store();
    // A foreign reader copies only published values, a memory budget admits whole versions, and a
    // running save may make a write wait.
    if (store.read_local_enabled() || store.maxmemory_enabled() || store.snapshot_active())
        return false;
    // Only children that run once, to their end, on one key. A plain SET alone does not read what
    // it replaces, so its version costs no copy.
    bool copies = false;
    for (const uint32_t index : commands) {
        const MultiCommand& command = *state.commands[index];
        const uint64_t flags = command.op->spec->flags;
        if (command.kind != MultiCommandKind::Local || command.key_args.size() != 1 ||
            (flags & (CmdFlags::ScriptRoute | CmdFlags::Blocking)) ||
            command.finished.load(std::memory_order_acquire))
            return false;
        copies |= (flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) &&
                  !(command.op->argc() == 3 && command.op->cmd_name().eq_icase("set"));
    }
    if (!copies) return false;
    const bool records = store.atomic_has_records();
    const uint64_t floor = records ? state.server->atomic_read_floor() : 0;
    const uint64_t decided = records ? state.server->atomic_snapshot() : 0;
    for (const uint32_t index : commands) {
        const MultiCommand& command = *state.commands[index];
        const Slice key = command.op->arg(command.key_args.front());
        const uint64_t hash = command.op->hash;
        if (records) {
            store.atomic_promote_key(hash, key, floor, decided);
            if (store.atomic_needs_version(hash, key) ||
                !multi_touch_key(state, shard, hash, key, true))
                return false;
            bool foreign = false;
            store.atomic_visit_unit_intents(
                hash, key, false, [&](const AtomicScriptIntent& intent) {
                    foreign |= atomic_intent_unit(intent).unit != &state;
                });
            if (foreign) return false;
        }
        // Placement allows two units to read the same key. Asking for a write here
        // would count the other reader as a breach of the claim order.
        const bool writes = command.op->spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite);
        if ((writes ? !shard.watch_txn_write_ready(key, state, hash)
                    : shard.watch_foreign_writer(key, &state)) ||
            !shard.watch_write_settled(key, hash, &state))
            return false;
    }
    state.server->note_txn_own(state.server->worker_of_shard(shard.id()), TxnCounter::ExecInPlace);
    return true;
#endif
}

__attribute__((always_inline)) inline bool execute_local_command(
    Server& server, MultiExecState& state, MultiCommand& command, Shard& shard,
    uint32_t owner_thread_id, KvObj** deferred_set = nullptr, bool in_place = false) {
    // Preparing a write key can already reap its elapsed value, which is an event of this child.
    if (command.op->spec->flags & CmdFlags::NotifySelected)
        notify_execute_source(shard, *command.op, command.notify_order_base);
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
        const bool completed = script_execute_exec(
            shard, *command.op, &context,
            [](void* raw) {
                auto& c = *static_cast<Context*>(raw);
                if (!prepare_local_write_keys(c.server, c.state, c.command, c.shard, c.owner))
                    return false;
                if (c.command.op->spec->flags & CmdFlags::NotifySelected)
                    multi_notify_source(c.shard, *c.command.op, c.command.notify_order_base);
                c.shard.store().atomic_set_read_context(multi_read_cut(c.state),
                                                        c.state.origin_conn_id);
                return true;
            },
            command.script);
        if (completed) complete_child_zc(shard, *command.op);
        shard.store().atomic_clear_read_epoch();
        return completed;
    }
    // Build the final SET candidate before installing any layer. A failed
    // allocation leaves the predecessor intact; never install a tombstone and
    // hope the ordinary handler can allocate its replacement afterwards.
    bool prepared_set = in_place;  // no layer: the handler has the value itself
    if (!in_place) {  // Plain SET prepares its final candidate without cloning the predecessor.
        bool replacing_set = command.op->argc() == 3 && command.op->cmd_name().eq_icase("set");
#ifdef TOMO_EXECWAVE_BLIND_GET
        // Negative-control build only: incorrectly discard SET GET's old-value reply.
        replacing_set |= command.op->argc() == 4 && command.op->cmd_name().eq_icase("set") &&
                         command.op->arg(3).eq_icase("get");
#endif
        if (replacing_set) {
            const Slice value = command.op->arg(2);
            bool installed = false, new_key = false;
            const auto prepared = prepare_write_key(
                server, state, shard, command.op->key(), command.op->hash, owner_thread_id, nullptr,
                nullptr, true, &value, &installed, &new_key, deferred_set);
            if (prepared == MultiPrepareWrite::Retry) return false;
            if (prepared == MultiPrepareWrite::Error) {
                state.decision.aborted.store(true, std::memory_order_release);
                return true;
            }
            if (installed) {
                if (command.op->spec->flags & CmdFlags::NotifySelected)
                    multi_notify_source(shard, *command.op, command.notify_order_base);
                WatchMutationScope watch_scope(shard, &state, &state.decision.epoch,
                                               &state.decision.aborted, &state.watch_refs,
                                               state.client);
                if (new_key)
                    notify_record(shard, *command.op, NOTIFY_NEW, NotifyEventId::New,
                                  command.op->key());
                notify_record(shard, *command.op, NOTIFY_STRING, NotifyEventId::Set,
                              command.op->key());
                reply_ok(command.op->sink());
                shard.store().atomic_clear_read_epoch();
                return true;
            }
            // A parent-private head or the ordinary finite-budget overlay
            // already passed prepare_write_key. Run its handler only once.
            prepared_set = true;
        }
    }
    if (!prepared_set && !prepare_local_write_keys(server, state, command, shard, owner_thread_id))
        return false;
    // cmd_del has no fallible batch commit after the private layers
    // exist. Keep the count private and publish readiness only once.
    if ((command.queued.verb == MultiVerb::V_del || command.queued.verb == MultiVerb::V_unlink) &&
        command.op->argc() - 1 > MultiClaimIndex::kInline) {
        auto& progress = state.owner_retries[state.slot(shard.id())];
        if (slices::threshold || progress.key_phase) {
            auto& op = *command.op;
            const bool notify = shard.has_watches() || (op.spec->flags & CmdFlags::NotifySelected);
            if (!progress.key_phase && (op.spec->flags & CmdFlags::NotifySelected))
                multi_notify_source(shard, op, command.notify_order_base);
            WatchMutationScope scope(shard, &state, &state.decision.epoch, &state.decision.aborted,
                                     &state.watch_refs, state.client);
            shard.store().atomic_set_read_context(multi_read_cut(state), state.origin_conn_id);
            MultiKeySlice part(progress, slices::ExecErase, op.argc() - 1);
            part.resume(shard, op);
            long long removed = command.integer.load(std::memory_order_relaxed);
            for (uint32_t i = part.begin; i < part.end; ++i) {
                auto key = op.arg(i + 1);
                auto hash = FlatStore::hash_key(key);
                removed += notify ? shard.store_erase<true>(hash, key)
                                  : shard.store_erase<false>(hash, key);
            }
            if (part.more(shard, op)) {
                command.integer.store(removed, std::memory_order_relaxed);
                progress.key_phase = 2;
                shard.store().atomic_clear_read_epoch();
                return false;
            }
            progress.key_phase = 0;
            reply_int(op.sink(), removed);
            if (removed) blocking_publish_deleted(shard, op);
            complete_child_zc(shard, op);
            shard.store().atomic_clear_read_epoch();
            return true;
        }
    }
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
    // FUNCTION runs the same way: the FCALL children before it have run on their owners, and
    // those behind it have not begun.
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
            notify_open_root(shard);  // CONFIG below must not move this root's own byte limit
            Client* previous_client = command_local_client();
            ThreadCtx* previous_thread = command_local_thread();
            command_set_local_context(state.client, &server.thread(owner_thread_id));
            bool ran = true;
            {
                WatchMutationScope watch_scope(shard, &state, &state.decision.epoch,
                                               &state.decision.aborted, &state.watch_refs,
                                               state.client);
                if (command.queued.verb == MultiVerb::V_function)
                    ran = function_exec_child(shard, *command.op);
                else if (command.op->cmd_name().eq_icase("config"))
                    (void)command_config_set_part(shard, *command.op, true);
                else if (shard.has_watches())
                    watch_execute_handler(shard, *command.op);
                else
                    command.op->spec->handler(shard, *command.op);
            }
            command_set_local_context(previous_client, previous_thread);
            return ran;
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
    auto& progress = state.owner_retries[state.slot(shard.id())];
    const uint32_t count = command.key_args.size();
    const bool sliced = progress.key_phase || progress.key_cursor ||
                        (count > MultiClaimIndex::kInline && slices::threshold);
    // A key can refuse after others have been written: the picture of a long value for a save takes
    // several passes. The next visit goes on at that key, however few there are. Begun again from the
    // first one, DEL would find its own work and not count it, and MSET would send its events twice.
    const auto interrupted = [&](uint32_t i) {
        progress.key_phase = 1;
        MultiKeySlice::stop(progress, shard, op, i);
        shard.store().atomic_clear_read_epoch();
        return false;
    };
    if (notify) {
        if (!progress.key_phase && !progress.key_cursor)
            multi_notify_source(shard, op, command.notify_order_base);
        else
            notify_execute_source(shard, op, command.notify_order_base);
    }
    const bool read_kind = command.kind == MultiCommandKind::Mget ||
                           command.kind == MultiCommandKind::Exists ||
                           (command.kind == MultiCommandKind::Msetnx && stage == 0);
    // All touches precede this command's first install on this shard.
    std::optional<MultiKeySlice> part;
    if (!progress.key_phase) {
        if (sliced) part.emplace(progress, slices::ExecTouch, count);
        for (uint32_t i = part ? part->begin : 0; i < (part ? part->end : count); ++i) {
            if (command.key_shards[i] != shard.id()) continue;
            const Slice key = op.arg(command.key_args[i]);
            const uint64_t hash = FlatStore::hash_key(key);
            if (!multi_touch_key(state, shard, hash, key, !read_kind) ||
                (!read_kind && !shard.watch_txn_write_ready(key, state, hash)))
                return false;
        }
        if (part && part->more(shard, op)) return false;
    }
    if (sliced) {
        progress.key_phase = 1;
        part.emplace(progress, slices::ExecInstall, count);
        part->resume(shard, op);
    }
    const uint32_t begin = part ? part->begin : 0, end = part ? part->end : count;
    shard.store().atomic_set_read_context(multi_read_cut(state), state.origin_conn_id);
    if (command.kind == MultiCommandKind::Mget) {
        for (uint32_t i = begin; i < end; ++i) {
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
        for (uint32_t i = begin; i < end; ++i) {
            if (command.key_shards[i] != shard.id()) continue;
            const uint32_t arg = command.key_args[i];
            const Slice key = op.arg(arg);
            const MultiPrepareWrite prepared = prepare_write_key(
                server, state, shard, key, FlatStore::hash_key(key), owner_thread_id);
            if (prepared == MultiPrepareWrite::Retry) return interrupted(i);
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
        for (uint32_t i = begin; i < end; ++i) {
            if (command.key_shards[i] != shard.id()) continue;
            const uint32_t arg = command.key_args[i];
            const Slice key = op.arg(arg);
            if (notify ? shard.store_find<true>(FlatStore::hash_key(key), key)
                       : shard.store().find(FlatStore::hash_key(key), key))
                command.condition_failed.store(true, std::memory_order_release);
        }
    } else if (command.kind == MultiCommandKind::Del) {
        long long removed = 0;
        for (uint32_t i = begin; i < end; ++i) {
            if (command.key_shards[i] != shard.id()) continue;
            const uint32_t arg = command.key_args[i];
            const Slice key = op.arg(arg);
            const MultiPrepareWrite prepared = prepare_write_key(
                server, state, shard, key, FlatStore::hash_key(key), owner_thread_id);
            if (prepared == MultiPrepareWrite::Retry) {
                command.integer.fetch_add(removed, std::memory_order_relaxed);
                return interrupted(i);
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
        for (uint32_t i = begin; i < end; ++i) {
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
    if (part && part->more(shard, op)) return false;
    progress.key_phase = 0;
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

// This only schedules owner-local continuations. The participants' hints remain intact.
void multi_local_runnable(MultiExecState& state, int32_t current,
                          const MultiRetryPromoter* promoter) {
    if (!promoter) return;
    for (int32_t sid : state.shards)
        if (sid != current)
            promoter->promote(promoter->context, state.owner_retries[state.slot(sid)]);
}

// The instant of the unit is drawn, and no command has run. A watched key that was alive when its owner looked at it,
// but has ended by now, has changed.
void multi_check_watched_lifetimes(MultiExecState& state, int64_t instant_ms) {
    if (state.watch_until.load(std::memory_order_acquire) >= instant_ms) return;
    state.watch_failed.store(true, std::memory_order_release);
    state.decision.aborted.store(true, std::memory_order_release);
}

// The instant of the unit, and with it of its commands over several keys.
void multi_judge_at(MultiExecState& state, int64_t instant_ms) {
    state.instant_ms = std::max(state.now_cut_ms, instant_ms);
    for (const auto& command : state.commands)
        if (command->scatter) command->scatter->now_cut_ms = state.instant_ms;
    multi_check_watched_lifetimes(state, state.instant_ms);
}

// An EXEC whose commands only read. A state that only cleans up has no commands.
bool multi_only_reads(const MultiExecState& state) {
    return state.read_only && !state.commands.empty();
}

// One of its keys has ended under it. Does it start over (LiveUntil)? By the last part, when all lists are complete.
bool multi_starts_over(MultiExecState& state) {
    for (const auto& command : state.commands)
        if (command->kind == MultiCommandKind::Admin ||
            command->kind == MultiCommandKind::DebugSleep)
            return false;
    size_t keys = 0;
    for (int32_t sid : state.shards)
        for (const TxnClaim& claim : state.claims[state.slot(static_cast<uint32_t>(sid))]) {
            if (claim.key.empty() || ++keys > kTxnClaimsPerShard) return false;
        }
    return state.lapses++ < keys;
}

// The watched keys of this shard, at the instant that is pinned now. False: ask again later.
bool multi_check_watches(MultiExecState& state, Shard& shard) {
    for (const auto& list : state.watched)
        for (const WatchRecord& watched : list->on(shard.id())) {
            // Inactive namespace aliases detect a later SWAPDB, but do not reserve
            // another logical database or observe its deadline during EXEC.
            if ((*state.database_map)[watched.key->db] != watched.ns) continue;
            // A key that was alive when this client armed the WATCH and whose deadline has
            // since elapsed is a change, even when nothing has reaped it yet: redis aborts
            // EXEC in that case whether the removal came from its active cycle or is still
            // pending. No command wrote the key, so the reservation path never hears about it.
            if (const int64_t at = watched.expire_at_ms; at >= 0) {
                if (at < shard.now_ms()) state.client->set_watch_dirty();
                if (LiveUntil::news(at)) LiveUntil::note(at);
                int64_t until = state.watch_until.load(std::memory_order_relaxed);
                while (at < until && !state.watch_until.compare_exchange_weak(
                                         until, at, std::memory_order_acq_rel)) {}
            }
            if (!shard.watch_validate_and_reserve(
                    watched.slice(), state.client, state.watch_generation, &state,
                    &state.decision.epoch, &state.decision.aborted, &state.watch_refs,
                    state_writes_key(state, watched, shard.id()), &state, !state.read_only))
                return false;
        }
    return true;
}

#if !TOMO_STRICT_BUILD
// The keys that an EXEC only reads, on one of its owners: kept until it has read them there, so
// that a write leaves the old value behind (KeptReads). False: no memory.
bool multi_keep_reads(MultiExecState& state, Shard& shard, bool keep) {
    constexpr uint8_t kKept = 128;
    const uint32_t slot = state.slot(static_cast<uint32_t>(shard.id()));
    uint8_t& noted = state.execution_noted[slot];
    if (((noted & kKept) != 0) == keep) return true;
    const auto& claims = state.claims[slot];
    const bool whole = std::any_of(claims.begin(), claims.end(),
                                   [](const TxnClaim& claim) { return claim.key.empty(); });
    const auto each_hash = [&](auto&& count) {
        for (const TxnClaim& claim : claims) count(claim.hash);
    };
    if (!keep)
        shard.store().atomic_release_reads(whole, each_hash, &state.kept_point);
    else if (!shard.store().atomic_keep_reads(whole, each_hash, &state.kept_point))
        return false;
    noted ^= kKept;
    return true;
}

void multi_read_at(MultiExecState& state, uint64_t cut, int64_t instant_ms) {
    state.read_cut = cut;
    multi_judge_at(state, instant_ms);
    for (const auto& command : state.commands)
        if (command->scatter) command->scatter->snapshot = state.read_cut;
}

// Whether an EXEC that only reads may read on this owner now. All its reads see one cut and one
// instant: whatever was over before the EXEC got here, and no part of anything that ended later.
//
// Several owners: each has kept its keys, then the last of them has drawn the cut. It can lie
// above the watermark. That does not matter to keys that have settled. For any other key the cut
// must be decided first: another owner may already show a part of the same commit.
//
// One owner: its reads are one uninterrupted call, so it keeps its keys only if it has to wait.
// Once everything that was drawn before the wait is decided, the watermark itself will do. It is
// also the newest cut that needs no registration, because no version above it has been freed.
bool multi_read_ready(MultiExecState& state, Shard& shard, uint8_t& noted, int64_t owner_now_ms) {
    if (state.read_cut_sampled || state.watch_failed.load(std::memory_order_acquire)) return true;
    Server& server = *state.server;
    const uint64_t watermark = server.atomic_snapshot();
    const auto settled = [&](uint64_t cut) {
        const auto& claims = state.claims[state.slot(static_cast<uint32_t>(shard.id()))];
        return watermark >= cut ||
               std::none_of(claims.begin(), claims.end(), [&](const TxnClaim& claim) {
                   return shard.store().atomic_unsettled(claim.hash, txn_claim_slice(claim),
                                                         claim.key.empty(), watermark);
               });
    };
    if (state.shards.size() > 1)
        return settled(state.read_cut) || txn_ticket_decided(server, noted, state.read_cut);

    uint64_t cut = server.atomic_commit_drawn();
    if (!settled(cut)) {
        const bool waited = state.read_cut != UINT64_MAX;
        if (!waited || !txn_ticket_decided(server, noted, state.read_cut)) {
            // It will read at the watermark, which can lie below tickets that are drawn already. So
            // each write has to have its own, from now on.
            if (!waited) state.kept_point.store(0);
            if (!waited && multi_keep_reads(state, shard, true)) state.read_cut = cut;
            return false;
        }
        cut = server.atomic_snapshot();
    }
    multi_read_at(state, cut, owner_now_ms);
    state.snapshot = cut;
    state.read_cut_sampled = true;
    return true;
}
#endif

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
        return execute_watch_phase<false>(state, shard, promoter, diagnostic_wait);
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
            if (!state.first_visit && !TOMO_EXECONEWAVE_TEST(5)) {
                if (state.shards.size() != 1 && !(noted & 4u)) {
                    // No shard holds anything until every participant has passed
                    // program order and its blind-candidate arrival scan.
                    if (txn_blind_scan(shard, state.claims[state.slot(shard.id())], &state) !=
                        TxnBlind::Clear) {
                        multi_refused(state);
                        return waiting(ExecPollWait::OlderUnit);
                    }
                    noted |= 4u;
                    const bool arrived =
                        state.watch_arrived.fetch_add(1, std::memory_order_acq_rel) + 1 ==
                        state.shards.size();
                    if (arrived) multi_local_runnable(state, shard.id(), promoter);
                    multi_ring_participants(state, state.server->worker_of_shard(shard.id()),
                                            arrived);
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
        auto blind = TOMO_EXECONEWAVE_TEST(3)
                         ? TxnBlind::Clear
                         : txn_blind_scan(shard, state.claims[state.slot(shard.id())], &state);
        if (TOMO_EXECONEWAVE_TEST(2) && blind == TxnBlind::Crossing) blind = TxnBlind::Completing;
        if (blind != TxnBlind::Clear) multi_refused(state);
        if (blind == TxnBlind::Completing) return waiting(ExecPollWait::OlderUnit);
        if (blind == TxnBlind::Crossing) {
            TxnPhase placing = TxnPhase::Placing;
            if (state.decision.phase.compare_exchange_strong(placing, TxnPhase::Wounded,
                                                             std::memory_order_acq_rel)) {
                if ((!Arrival || state.first_visit) && state.shards.size() > 1)
                    state.server->note_exec_onewave(state.server->worker_of_shard(shard.id()),
                                                    Server::ExecOnewaveCounter::BlindRestarts);
                multi_cancel_decision(state.decision, shard.id(), TxnCounter::BlindRestarts);
            } else if (placing == TxnPhase::Wounded && !TOMO_EXECONEWAVE_TEST(7)) {
                // A sibling, or an older unit, won the wound and may not have published its
                // cancellation yet. Nothing is placed here, so no later step of this phase (WATCH
                // validation, the claimed fallback's touch) may run: finish the observed wound, as
                // the phase close does. The winner counts the restart.
                uint64_t zero = 0;
                state.decision.epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch,
                                                             std::memory_order_acq_rel);
                state.decision.aborted.store(true, std::memory_order_release);
                multi_ring_participants(state, state.server->worker_of_shard(shard.id()), true,
                                        MultiWaveBell::Cancel);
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
            if (!shard.watch_place_unit(state.claims[state.slot(shard.id())], claim, promoter)) {
                // A blind scan or a writer mark alone gives no room back. A strict read
                // borrowing this protocol has no EXEC receipt.
                if (state.admitted && state.place_blockers[state.slot(shard.id())].live())
                    state.server->atomic_return_room(state.owner_io, state.admission_generation,
                                                     state.room, state.server->worker_of_shard(shard.id()));
                return waiting(ExecPollWait::OlderUnit);
            }
#if TOMO_STRICT_BUILD
            if (state.strict_reads && !state.strict_reads[state.slot(shard.id())].expiry_hold) {
                // Pin expiry/eviction for the claimed keys only; a whole-owner
                // claim (broad reader) pins the shard.
                strict_expiry_pin_claims(state, shard, true);
                state.strict_reads[state.slot(shard.id())].expiry_hold = true;
                // Freeze this owner's dependencies before the last placer
                // chooses the common cut. Plain writers may otherwise
                // pass a placed-but-not-started read participant.
                noted |= 8u;
            }
#endif
            noted |= 16u;  // placed, including a subsequent WATCH validation wait
        }
    }
    if (state.kind == MultiStateKind::WatchAdd) {
        for (const auto& list : state.watched)
            if (!shard.watch_add(list)) {
                shard.note_txn_boundary(Shard::TxnWatchNote);
                return waiting(ExecPollWait::Watch);
            }
    } else if (state.kind == MultiStateKind::Execute &&
               !state.decision.aborted.load(std::memory_order_acquire)) {
        if (!multi_check_watches(state, shard)) return waiting(ExecPollWait::Watch);
        if (state.client->watch_dirty()
#if TOMO_STRICT_BUILD
            && !state.strict_single_reply
#endif
        ) {
#if TOMO_STRICT_BUILD && !defined(TOMO_STRICT3_WATCH_NO_X)
            state.client->rob()
                .at(state.exec_op_id)
                .ord_record_x(state.server->atomic_commit_drawn());
#endif
            state.watch_failed.store(true, std::memory_order_release);
            state.decision.aborted.store(true, std::memory_order_release);
            multi_ring_participants(state, state.server->worker_of_shard(shard.id()), true,
                                    MultiWaveBell::Cancel);
        }
    } else if (state.kind != MultiStateKind::Execute) {
        for (const auto& list : state.watched)
            if (!shard.watch_remove(*list, true)) {
                shard.note_txn_boundary(Shard::TxnWatchNote);
                return waiting(ExecPollWait::Watch);
            }
    }
    if (state.kind != MultiStateKind::Execute) shard.clear_txn_boundary_notes(Shard::TxnWatchNote);
#if TOMO_STRICT_BUILD
    if (strict_read_fallback(state) && !state.decision.aborted.load(std::memory_order_acquire))
        for (const auto& claim : state.claims[state.slot(shard.id())])
            if (!multi_touch_key(state, shard, claim.hash, txn_claim_slice(claim), false,
                                 claim.key.empty()))
                return waiting(ExecPollWait::Dependency);
    if (strict_read_fallback(state))
        strict_claims_covered(state.claims[state.slot(shard.id())], shard, *state.server,
                              state.origin_conn_id);
#else
    // Before the last owner draws the cut that an EXEC reads at on all of them.
    if (multi_only_reads(state) && state.shards.size() > 1 && !multi_keep_reads(state, shard, true))
        return waiting(ExecPollWait::Dependency);
#endif
#if TOMO_STRICT_BUILD
    if (strict_read_fallback(state)) CommandClock::settle();
#endif
    state.watch_shard_done[state.slot(static_cast<uint32_t>(shard.id()))] = 1;
    if (state.watch_pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
#if TOMO_STRICT_BUILD
        if (strict_read_fallback(state)) {
            // All claims now exist: this is the fallback read's single instant.
            const auto instant = strict_claim_instant(*state.server, [&] {
                auto now = CommandClock::now();
                for (int32_t sid : state.shards)
                    now = std::max(now, state.server->shard(sid).store().strict_expired_through());
                return now;
            });
            state.strict_claim_cut = instant.first;
            state.now_cut_ms = instant.second;
            multi_check_watched_lifetimes(state, instant.second);
            for (const auto& command : state.commands)
                if (command->scatter) {
                    command->scatter->snapshot = state.strict_claim_cut;
                    command->scatter->now_cut_ms = state.now_cut_ms;
                }
        }
        // STRICT11INFO: every claim is placed; new atomic groups may be admitted again (they meet
        // the claims). This owner thread rings the IOs parked behind the census barrier.
        if (state.census_barrier.exchange(false, std::memory_order_acq_rel))
            state.server->census_barrier_lower();
#else
        if (multi_only_reads(state) && state.shards.size() > 1) {
            state.kept_point.store(
                0);  // before the point is drawn, so that no owner is late to know
            const ReadMoment moment = read_moment_draw(*state.server);
            state.kept_point.store(moment.cut);
            multi_read_at(state, moment.cut, moment.instant_ms);
        }
#endif
        if (state.kind == MultiStateKind::Execute && !state.read_only && state.shards.size() > 1)
            multi_judge_at(state, CommandClock::now());
        if (state.kind == MultiStateKind::Execute &&
            state.final_reply != MultiFinalReply::ExecAbort) {
            // Even a placement error must close the phase: a concurrent wound
            // takes precedence over its terminal abort and requires a retry.
            TxnPhase placing = TxnPhase::Placing;
            if (state.decision.phase.compare_exchange_strong(placing, TxnPhase::Executing,
                                                             std::memory_order_acq_rel)) {
                if (state.room.returned())
                    state.server->atomic_reclaim_room(state.owner_io, state.admission_generation,
                                                      state.room);
                state.refusal.drop();  // held claims now keep blind groups out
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
    // Cancellation discards only an attempt. Keep the registrations and their
    // deadlines so a write between attempts still gives EXEC's legal null.
    if (!state.doomed && state.kind == MultiStateKind::Execute)
        for (const auto& list : state.watched) shard.watch_remove(*list, false);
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

bool multi_abandon_entry(IoLoop& loop, Client& client) {
    MultiSession* session = client.multi_session();
    if (!session) return true;
    multi_close_entry(loop, client);
    // A new generation would drop the lists while their records are still registered.
    if (!session->watched.empty()) return false;
    client.next_watch_generation();
    client.clear_watch_dirty();
    return true;
}

void multi_exec_refused_entry(IoLoop& loop, Client& client, const CommandSpec* spec) {
    if (multi_verb(spec) == MultiVerb::V_exec) (void)multi_abandon_entry(loop, client);
}

// Only transaction work that needs no owner now is done here. WATCH has to reach the owners of
// its keys and stays outside a running activation (answered BUSY). What gives watches up does
// not: EXEC, DISCARD inside MULTI and UNWATCH outside it leave them to the owners for later
// (multi_abandon_entry), as Redis runs or aborts all three while a script is busy.
// Redis processCommand order during a busy script: no-multi refusal, then BUSY for commands
// without ALLOW_BUSY (rejectCommand aborts an EXEC with that reason, execCommandAbort), then
// queueing. So inside MULTI the ALLOW_BUSY commands are QUEUED (SHUTDOWN: "not allowed inside
// a transaction"), WATCH answers its own error, and each such reply keeps the queue contiguous.
MultiBusy multi_busy_local(IoLoop& loop, Server& server, Client& client, Op& op, uint32_t io,
                           bool allow_busy, const char* busy_reason) {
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
    if (verb == MultiVerb::V_multi || verb == MultiVerb::V_discard ||
        verb == MultiVerb::V_unwatch) {
        // MULTI only opens local queue state. UNWATCH inside MULTI is queued, and DISCARD
        // outside it answers its error. The other two give the watches up.
        if (watched && ((verb == MultiVerb::V_discard && queueing) ||
                        (verb == MultiVerb::V_unwatch && !queueing))) {
            if (!multi_abandon_entry(loop, client)) return MultiBusy::Busy;
            reply_ok(op.sink());
            return MultiBusy::Done;
        }
        return local();
    }
    if (verb == MultiVerb::V_exec) {
        // discardTransaction also unwatches.
        if (!multi_abandon_entry(loop, client)) return MultiBusy::Busy;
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
// (execCommandAbort). An EXEC that is let in runs to its end, above the limit if it has to
// (MemoryRuleScope): whether a command in its middle has room must not depend on where its keys lie
// and on what others write meanwhile.
// One budget (store/memory_budget.h), so neither the keys of a command nor their database matter.
// Is the server above its limit, and would it still be when everything that may be evicted is gone?
// `queued`: what the queue takes itself. Redis counts it as used memory. Here it only matters when
// it is more than an empty server could take.
bool multi_dataset_full(Server& server, const LiveConfigSnapshot& config, uint64_t queued) {
    if (queued + FlatStore::kSlotOverheadPerKey > config.maxmemory) return true;
    if (config.policy != MaxmemoryPolicy::NoEviction &&
        !maxmemory_policy_is_volatile(config.policy))
        return false;  // all of it may go
    // Nobody is above his lease, also in a cache that is full: no shard needs to be asked.
    if (server.memory_budget().held() <= config.maxmemory) return false;
    return server.memory_look(UINT32_MAX, true).judge(config.maxmemory, 0, 0) ==
           MemoryVerdict::Refuse;
}

// Function libraries, cached scripts and the names of subscriptions lie outside the stores' budget.
// The whole limit has to hold them, `growth` more bytes of them, and the dataset, unless eviction
// makes room in it.
bool multi_server_full(Server& server, const LiveConfigSnapshot& config, uint64_t queued,
                       uint64_t growth = 0) {
    uint64_t limit = server.physical_memory() ? server.physical_memory() : UINT64_MAX;
    if (config.maxmemory) limit = std::min(limit, config.maxmemory);
    const bool evicts = config.maxmemory && config.policy != MaxmemoryPolicy::NoEviction;
    if (config.maxmemory && multi_dataset_full(server, config, queued)) return true;
    uint64_t used = function_library_bytes() + script_source_bytes() + server.pubsub_name_bytes();
    if (config.maxmemory && !evicts)
        used += server.memory_look(UINT32_MAX, true).used;
    else if (!evicts)
        for (uint32_t sid = 0; sid < server.nshards(); ++sid) {
            const Shard& shard = server.shard(static_cast<int32_t>(sid));
            used += shard.published_obj_bytes() +
                    uint64_t{shard.published_size()} * FlatStore::kSlotOverheadPerKey;
        }
    return used > limit || growth > limit - used;
}

// A command without keys (FUNCTION LOAD, SUBSCRIBE, a zero-key script) needs room beside the
// libraries and scripts, a command with keys room in the dataset.
bool multi_has_keys(const Op& op) {
    std::vector<uint32_t> args;
    command_key_args(*op.spec, multi_verb(op.spec), MultiFrameArgs{op}, args, nullptr);
    return !args.empty();
}

// Queue time, before anything is copied: `op` is the live frame.
[[gnu::cold, gnu::noinline]] bool multi_queue_oom_slow(Server& server, const MultiSession& session,
                                                       Op& op, const LiveConfigSnapshot& config) {
    if (!command_metadata_deny_oom(op)) return false;
    uint64_t queued = session.query_bytes;
    for (uint32_t i = 0; i < op.argc(); ++i) queued += op.arg(i).n + sizeof(void*);
    try {
        return multi_has_keys(op) ? multi_dataset_full(server, config, queued)
                                  : multi_server_full(server, config, queued);
    } catch (const std::bad_alloc&) {
        return false;  // the copy that follows says what is short
    }
}
bool multi_queue_oom(Server& server, const MultiSession& session, Op& op, uint32_t io) {
    if (__builtin_expect(!server.maxmemory_configured(), true)) return false;
    const LiveConfigSnapshot config = server.live_config_snapshot(io);
    return config.maxmemory && multi_queue_oom_slow(server, session, op, config);
}

// EXEC: Redis refuses it when any queued command is deny-oom and memory is still over the limit.
// Any other script asks when it begins (script_memory_admit). `admitted`: there was room for all of
// them, so nobody asks again.
[[gnu::cold, gnu::noinline]] bool multi_exec_oom_slow(Server& server, const MultiSession& session,
                                                      const LiveConfigSnapshot& config,
                                                      bool& admitted) {
    std::optional<bool> dataset, whole;  // one look each, however long the queue is
    for (const MultiQueuedCommand& queued : session.queue) {
        Op probe;
        probe.spec = queued.spec;
        for (const auto& arg : queued.argv)
            if (!probe.push_arg(Slice(arg.data(), static_cast<uint32_t>(arg.size()))))
                throw std::bad_alloc();
        const bool refuses = command_metadata_deny_oom(probe);
        if (!refuses && !(queued.spec->flags & CmdFlags::ScriptRoute)) continue;
        bool full;
        if (multi_has_keys(probe)) {
            if (!dataset) dataset = multi_dataset_full(server, config, session.query_bytes);
            full = *dataset;
        } else {
            if (!whole) whole = multi_server_full(server, config, session.query_bytes);
            full = *whole;
        }
        if (full && refuses) return true;
        admitted &= !full;
    }
    return false;
}
bool multi_exec_oom(Server& server, const MultiSession& session, uint32_t io, bool& admitted) {
    admitted = true;
    if (session.queue.empty() || __builtin_expect(!server.maxmemory_configured(), true))
        return false;
    const LiveConfigSnapshot config = server.live_config_snapshot(io);
    if (!config.maxmemory) return false;
    try {
        return multi_exec_oom_slow(server, session, config, admitted);
    } catch (const std::bad_alloc&) {
        admitted = false;  // each command asks for itself
        return false;
    }
}
}  // namespace

bool multi_library_oom(Server& server, uint32_t reader, uint64_t growth) {
    if (!growth && __builtin_expect(!server.maxmemory_configured(), true)) return false;
    return multi_server_full(server, server.live_config_snapshot(reader), 0, growth);
}

// The producer owns the session through the entire post attempt. On
// refusal put the original argv ranges back without allocating, then release
// setup, child cut registrations and the provisional group. Published retries
// and synthetic strict operations have different owners and are excluded.
struct ExecAttempt {
    MultiSession* session;
    MultiExecState* staged;
    uint64_t op_id;

    ExecAttempt(Client& client, MultiExecState* state, uint64_t id)
        : session(client.multi_session()), staged(state), op_id(id) {
        if (!session || session->pending != staged || !state->reset_watch ||
            state->kind != MultiStateKind::Execute || !state->admitted ||
            client.rob().dispatch_id() != id)
            session = nullptr;
    }
    ~ExecAttempt() {
        // multi_dispatch_started consumes the queue only on successful publication.
        if (!session || session->pending != staged) return;
        static_assert(std::is_nothrow_move_assignable_v<MultiQueuedCommand>);
        if (!session->queue_error) {
            if (session->queue.size() != staged->commands.size()) std::abort();
            for (size_t i = 0; i < session->queue.size(); ++i)
                session->queue[i] = std::move(staged->commands[i]->queued);
        }
        session->next_queue_op_id = op_id;
        session->pending = nullptr;
        if constexpr (!kSingleDatabase)
            if (staged->database_publish)
                staged->server->database_boundary_end(*staged->client, op_id);
        aof_abort_group(staged->aof_group);
        multi_abandon_unpublished(staged);
    }
};

// A failed initial publication must release the IO cut. On a retry the
// old attempt still owns the ROB slot and the caller restores its credit.
static bool multi_open_for_post(Server& server, ThreadCtx& self, ScatterArenaPool& pool,
                                Client& client, MultiExecState& state, uint64_t op_id) {
    const bool stale = TOMO_TEST_BLOCKED(exec_commit, !server.dispatch_current(self.id()));
    if (!stale && (state.apply_open.load(std::memory_order_relaxed) ||
                   try_apply_open(server, self.id(), state.apply_open)))
        return true;
    if (state.snapshot_registered) pool.unregister_snapshot(server, &state, self.id());
    if (!stale && op_id == client.rob().dispatch_id()) client.set_atomic_backpressure(true);
    return false;
}

// The session remains the close path's authority until the IO commits the
// public ROB slot. A staged state holds the same lists, so claims can borrow
// their key bytes immediately and for as long as the state lives.
void Client::release_watch_list() {
    if (multi_session_ && !multi_session_->watched.empty()) multi_session_->watched.clear();
}

// Everything the owners of these keys will need. Throws bad_alloc and leaves nothing behind.
static std::shared_ptr<WatchList> reserve_watch_list(Server& server, Client& client,
                                                     const std::vector<const WatchName*>& names) {
    const uint32_t databases = server.cfg().databases;
    auto list = std::make_shared<WatchList>();
    list->client = &client;
    list->generation = client.watch_generation();
    size_t bytes = 0;
    for (const WatchName* name : names) bytes += name->size;
    list->bytes = std::make_unique<char[]>(bytes);
    list->keys.reserve(names.size());
    // Count each shard's records first, then place them.
    std::vector<uint64_t> hashes;
    hashes.reserve(names.size() * databases);
    std::vector<uint32_t> at(server.nshards());
    char* copy = list->bytes.get();
    for (const WatchName* name : names) {
        if (name->size) std::memcpy(copy, name->data, name->size);
        list->keys.push_back({list.get(), copy, name->size, name->db});
        copy += name->size;
        for (uint32_t ns = 0; ns < databases; ++ns) {
            hashes.push_back(FlatStore::hash_key(Slice(list->keys.back().data, name->size, ns)));
            ++at[server.router().shard_of(hashes.back())];
        }
    }
    list->groups.reserve(at.size() - std::count(at.begin(), at.end(), 0u));
    uint32_t begin = 0;
    for (uint32_t sid = 0; sid < at.size(); ++sid) {
        const uint32_t count = std::exchange(at[sid], begin);
        if (!count) continue;
        list->groups.push_back(
            {.shard = static_cast<int32_t>(sid), .begin = begin, .end = begin + count});
        begin += count;
    }
    list->records.resize(hashes.size());
    for (size_t i = 0; i < hashes.size(); ++i) {
        WatchRecord& record = list->records[at[server.router().shard_of(hashes[i])]++];
        record.hash = hashes[i];
        record.key = &list->keys[i / databases];
        record.ns = static_cast<uint8_t>(i % databases);
    }
    list->memory = sizeof(WatchList) + bytes + list->keys.capacity() * sizeof(WatchKey) +
                   list->groups.capacity() * sizeof(WatchGroup) +
                   list->records.capacity() * sizeof(WatchRecord);
    return list;
}

static MultiExecState* stage_unwatch(Server& server, Client& client, uint32_t io,
                                     const MultiSession& session, MultiFinalReply reply) {
    std::unique_ptr<MultiExecState> state(
        allocate_state(server, client, io, MultiStateKind::Unwatch));
    if (!state) return nullptr;
    try {
        state->watched = session.watched.lists;
        add_watched_shards(*state);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
    state->reset_watch = true;
    state->final_reply = reply;
    const auto count = static_cast<uint32_t>(state->shards.size());
    state->watch_pending.store(count, std::memory_order_relaxed);
    state->lists_pending.store(count, std::memory_order_relaxed);
    state->tasks_pending.store(count, std::memory_order_relaxed);
    return state.release();
}

MultiIoAction multi_handle_io(Server& server, Client& client, Op& op, uint32_t owner_io,
                              MultiExecState*& dispatch) {
    dispatch = nullptr;
    MultiSession* session = client.multi_session();
    if (session && session->pending) {
        dispatch = session->pending;
        return MultiIoAction::Dispatch;
    }

    const MultiVerb verb = multi_verb(op.spec);
    if (verb == MultiVerb::V_multi) {
        session = ensure_multi_session(client);
        if (!session) {
            reply_err(op.sink(), "ERR out of memory");
        } else if (session->active) {
            reply_err(op.sink(), "ERR MULTI calls can not be nested");
        } else {
            session->active = true;
            session->queue_error = false;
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

    if (verb == MultiVerb::V_watch) {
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
        MultiExecState* state = nullptr;
        std::vector<const WatchName*> fresh;  // the keys this connection does not watch yet
        try {
            fresh.reserve(op.argc() - 1);
            for (uint32_t i = 1; i < op.argc(); i++) {
                const Slice key(op.arg(i).p, op.arg(i).n, op.db);
                const auto [name, added] =
                    session->watched.names.insert({key.p, key.n, op.db, FlatStore::hash_key(key)});
                if (added) fresh.push_back(&*name);
            }
            if (fresh.empty()) {
                reply_ok(op.sink());
                return MultiIoAction::LocalDone;
            }
            state = allocate_state(server, client, owner_io, MultiStateKind::WatchAdd);
            if (!state) throw std::bad_alloc();
            const auto list = reserve_watch_list(server, client, fresh);
            state->watched.push_back(list);
            add_watched_shards(*state);
            session->watched.lists.push_back(list);
            session->watched.reserved += list->memory;
            session->watched.allocated += multi_watch_allocation(*list);
            // Nothing below can fail. The names stop borrowing the request's bytes.
            for (size_t i = 0; i < fresh.size(); ++i) fresh[i]->data = list->keys[i].data;
        } catch (const std::bad_alloc&) {
            for (const WatchName* name : fresh) session->watched.names.erase(*name);
            if (state) destroy_multi_state(state);
            reply_err(op.sink(), "ERR out of memory");
            return MultiIoAction::LocalDone;
        }
        state->final_reply = MultiFinalReply::Ok;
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

    if (verb == MultiVerb::V_unwatch && (!session || !session->active)) {
        if (!session || session->watched.empty()) {
            client.next_watch_generation();
            client.clear_watch_dirty();
            reply_ok(op.sink());
            return MultiIoAction::LocalDone;
        }
        MultiExecState* state =
            stage_unwatch(server, client, owner_io, *session, MultiFinalReply::Ok);
        if (!state) {
            reply_err(op.sink(), "ERR out of memory");
            return MultiIoAction::LocalDone;
        }
        session->pending = state;
        dispatch = state;
        return MultiIoAction::Dispatch;
    }

    if (verb == MultiVerb::V_discard) {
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
        MultiExecState* state =
            stage_unwatch(server, client, owner_io, *session, MultiFinalReply::Ok);
        if (!state) {
            reply_err(op.sink(), "ERR out of memory");
            return MultiIoAction::LocalDone;
        }
        session->pending = state;
        dispatch = state;
        return MultiIoAction::Dispatch;
    }

    if (verb == MultiVerb::V_exec) {
#ifdef TOMO_EXEC1S_WB
        if (session && session->active) session->wb_exec_id = client.rob().dispatch_id();
#endif
        if (!session || !session->active) {
            reply_err(op.sink(), "ERR EXEC without MULTI");
            return MultiIoAction::LocalDone;
        }
        // Redis checks maxmemory before the disk error: rejectCommand(EXEC) -> execCommandAbort,
        // whose discardTransaction also unwatches.
        bool memory_admitted;
        if (__builtin_expect(multi_exec_oom(server, *session, owner_io, memory_admitted), false)) {
            MultiExecState* cleanup = nullptr;
            if (!session->watched.empty()) {
                cleanup =
                    stage_unwatch(server, client, owner_io, *session, MultiFinalReply::ExecOom);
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
                    cleanup = stage_unwatch(server, client, owner_io, *session,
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
        if (!server.atomic_can_admit(owner_io, true)) return MultiIoAction::Backpressure;
#endif
        uint64_t generation = 0;
        if (!server.atomic_try_admit(owner_io, generation, session->queue.size(), true))
            return MultiIoAction::Backpressure;
        auto setup_failed = [&](MultiExecState* state) {
            if (state)
                destroy_multi_state(state);
            else
                server.atomic_retire_group(owner_io, generation);
            session->active = session->queue_error = false;
            session->clear_queue();
            if (!session->watched.empty()) {
                // This is a setup error, not a maxmemory rejection. Send the
                // execution error only after every owner removed its WATCH.
                auto* cleanup =
                    stage_unwatch(server, client, owner_io, *session, MultiFinalReply::Exec);
                if (cleanup) {
                    cleanup->decision.aborted.store(true, std::memory_order_relaxed);
                    session->pending = dispatch = cleanup;
                    return MultiIoAction::Dispatch;
                }
                // Sustained OOM leaves the list owned by this session for
                // UNWATCH or close. Never discard the last set of references.
            }
            reply_err(op.sink(), "ERR out of memory");
            return MultiIoAction::LocalDone;
        };
        MultiExecState* state = allocate_state(server, client, owner_io, MultiStateKind::Execute);
        if (!state) return setup_failed(nullptr);
        state->admitted = true;
        state->memory_admitted = memory_admitted;
        // Credit belongs to this attempt only. Publication opens apply.
        // Keep the original queue slots until publication so refusal can
        // return the moved argv without an allocation.
        state->admission_generation = generation;
        state->reset_watch = true;
        try {
            state->watched = session->watched.lists;
        } catch (const std::bad_alloc&) {
            return setup_failed(state);
        }
        state->final_reply =
            session->queue_error ? MultiFinalReply::ExecAbort : MultiFinalReply::Exec;
        bool prepared = true;
        if (!session->queue_error)
            prepared = prepare_commands(server, *state, session->queue, &op);
        else
            try {
                // Queue-time errors skip prepare_commands, but watched EXECABORT
                // still runs the owner WATCH phase before releasing reservations.
                if (!state->watched.empty())
                    state->database_map =
                        std::make_unique<DatabaseMap::Map>(server.databases().capture());
                add_watched_shards(*state);
                allocate_participant_state(*state, state->shards.size());
            } catch (const std::bad_alloc&) {
                prepared = false;
            }
        if (!prepared) {
            return setup_failed(state);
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
                return setup_failed(state);
            }
            if (!participants.empty())
                state->aof_group =
                    aof_create_group(server.aof(), participants, state->origin_conn_id);
            if (!participants.empty() && !state->aof_group) {
                return setup_failed(state);
            }
        }
        if (state->shards.empty()) {
            session->active = false;
            session->queue_error = false;
            session->clear_queue();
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
    // QUIT is not queued: Redis runs it at once, inside MULTI too. The connection closes behind
    // its reply and the transaction goes with it.
    if (__builtin_expect(verb == MultiVerb::V_quit, false)) return MultiIoAction::NotHandled;
    // Redis looks a command up before it queues it, subcommand and number of arguments included:
    // what fails there is refused now, and EXEC aborts. The parser has checked every command
    // but those with subcommands, which it knows by their widest form only.
    if (const CommandMetadata* container = command_metadata_for(*op.spec);
        container && command_metadata_is_container(*container) &&
        auth_arity_reply(op, *op.spec, false)) {
        session->queue_error = true;
        return MultiIoAction::LocalRejected;
    }
    if (command_metadata_no_multi(op) || multi_engine_policy_refusal(op, verb)) {
        session->queue_error = true;
        reply_err(op.sink(), "ERR Command not allowed inside a transaction");
        return MultiIoAction::LocalDone;
    }
    const auto refuse = [&](const char* message, MultiIoAction action) {
        session->queue_error = true;
        reply_err(op.sink(), message);
        return action;
    };
    // Redis processCommand refuses for memory before queueing; rejectCommand flags the
    // transaction. Nothing has been copied yet.
    if (__builtin_expect(multi_queue_oom(server, *session, op, owner_io), false))
        return refuse(kMultiOomError, MultiIoAction::LocalRejected);
    // As Redis queueMultiCommand: EXEC can only abort now, so answer the command and drop it.
    if (__builtin_expect(session->queue_error, false)) {
        reply_simple(op.sink(), "QUEUED");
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
                server.note_txn_own(owner_io, TxnCounter::SetupArenaReuses);
            }
            session->arena->bytes.clear();
            session->arena->ranges.clear();
        }
        // Room for the command and for its arguments, or for neither.
        auto more = multi_room(session->queue, session->queue.size() + 1);
        if (!queued_copy(op, queued, session->arena)) throw std::bad_alloc();
        multi_move_in(session->queue, more);
    } catch (const std::bad_alloc&) {
        return refuse("ERR out of memory", MultiIoAction::LocalDone);
    }
    session->queue.push_back(std::move(queued));
    for (const auto arg : session->queue.back().argv)
        session->query_bytes += arg.size() + sizeof(void*);
    reply_simple(op.sink(), "QUEUED");
    return MultiIoAction::LocalDone;
}

// Arrival keeps a claim on one owner from blocking an older command of this
// connection that a sibling still has to wait for. At publication the IO can
// prove there is no such command. As in txn_first_visit, an unfinished blind
// install across our claims wounds this attempt. The retry keeps the refusal
// listed and takes the full round of arrivals before holding anything.
bool multi_first_visit(const MultiExecState& state, const Client& client) {
    return state.kind == MultiStateKind::Execute && !state.read_only && !state.attempt &&
#if TOMO_STRICT_BUILD
           !state.strict_single_reply &&
#endif
           state.shards.size() > 1 && broad_all_finished(client.rob());
}

// Shared first-dispatch/retry tail. Only begin_dispatch publishes the initial
// ROB slot; a retry supplies an empty callback and preserves that slot/barrier.
template <bool IofusedPrivateQueue, typename Begin>
bool multi_dispatch_attempt(Server& server, ThreadCtx& self, ScatterArenaPool& pool, Client& client,
                            Op& op, MultiExecState* dispatch, uint64_t op_id, bool* touched,
                            uint32_t* touched_list, uint32_t& ntouched, Begin&& begin_dispatch,
                            bool* inbox_full = nullptr) {
    auto admission = ExecAttempt(client, dispatch, op_id);
    // Includes strict XREAD on a blocking wake. Reuse this attempt's route
    // for the actual posts and the notification list.
    static_assert(kMaxThreads <= UINT8_MAX + 1);
    std::array<uint8_t, Server::shard_route_slots()> routes;
    uint32_t needed[kMaxThreads] = {};
    const uint32_t count = multi_dispatch_count(dispatch);
    if (inbox_full) pass_fanout(count);
    for (uint32_t i = 0; i < count; i++) {
        const int32_t sid = multi_dispatch_shard(dispatch, i);
        routes[sid] = server.worker_of_shard(sid);
        needed[routes[sid]]++;
    }
    for (uint32_t tid = 0; tid < server.nthreads(); tid++) {
        if (!needed[tid]) continue;
        ThreadCtx& owner = server.thread(tid);
        const uint32_t free_slots =
            inbox_full ? self.fresh_task_slots(owner) : owner.task_free_slots(self.id());
        if (free_slots < needed[tid]) {
            if (inbox_full) {
                self.task_line().refused.assign(needed, server.nthreads());
                *inbox_full = true;
            } else {
                if (self.retry_task_room(owner, needed)) continue;
                return false;
            }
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
            // without a cut would restore the defect. ExecAttempt rolls back a fresh EXEC.
            // A published attempt stays in its IO's line. The slots are this worker's own: the
            // reply that ends a read brings it back, and the pass frees the slot before it looks.
            client.set_atomic_backpressure(true);
            if (op_id != client.rob().dispatch_id()) self.task_line().retry_blocked = true;
            return false;
        }
        dispatch->snapshot =
            op.has_read_cut() ? op.read_cut(server.atomic_snapshot()) : server.atomic_snapshot();
        if (!pool.register_snapshot(server, dispatch, self.id())) {
            dispatch->snapshot = UINT64_MAX;
            client.set_atomic_backpressure(true);
            return false;
        }
#if !TOMO_STRICT_BUILD
        dispatch->read_cut = dispatch->snapshot;  // until the last owner to arrive draws it
#endif
        // Vacuous-validation guard: one per transaction that really entered the machinery. A gate
        // row for this defect that never moves this counter never armed the window it claims to
        // close. register_snapshot may have adopted a confirmed newer cut, so the children are
        // stamped from dispatch->snapshot afterwards, never from the value asked for.
        server.note_atomic_exec_read_cut();
        for (const auto& command : dispatch->commands)
            if (command->scatter) command->scatter->snapshot = multi_read_cut(*dispatch);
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
    // Same argument as the read cut above, for the other axis a fan-out can straddle. Nobody waits
    // on a deadline, but an owner whose clock has moved on may remove a key this instant still
    // sees, so the unit registers it (core/expiry_cut.h) until its last fragment is done. Nothing
    // below can refuse the publication any more.
    // The cross-shard children inherit it rather than stamping their own, so a transaction is one
    // instant end to end and not one instant per lowered command.
    if (dispatch->kind == MultiStateKind::Execute && dispatch->attempt == 0) {
        const auto delay = server.take_debug_txn_place_defer();
        if (delay) dispatch->debug_place_deadline = now_ns() + uint64_t(delay) * 1000;
    }
    dispatch->now_cut_ms = dispatch->kind == MultiStateKind::Execute
                               ? expiry_instant_open(*dispatch, self.id())
                               : CommandClock::now();
    dispatch->now_cut_mono_ms = now_ns() / 1000000ull;
    for (const auto& command : dispatch->commands) {
        auto* child = command->scatter;
        if (!child) continue;
        child->now_cut_ms = dispatch->now_cut_ms;
        if (child->kind == Kind::RandomKey && child->nsub > 1 && dispatch->read_only) {
            randomkey_choose(*child, *command->op);
            child->pending.store(1, std::memory_order_relaxed);
            xshard_multi_child_capture_groups(*child, (*command->xshard_stage_groups)[0]);
        }
    }

    // A pending EXEC may survive queue or snapshot-window backpressure while shard ownership
    // migrates. Derive owner sentinels only on the final, no-failure path immediately before the
    // first task can become visible, so their slots match the routes used by this publication.
    if (!multi_open_for_post(server, self, pool, client, *dispatch, op_id)) return false;
    dispatch->exec_op_id = op_id;
    dispatch->first_visit = multi_first_visit(*dispatch, client);
    op.attach_multi_state(dispatch);
    begin_dispatch();
    multi_dispatch_started(client, dispatch);
    if (dispatch->kind == MultiStateKind::Execute)
        server.note_txn_own(self.id(), TxnCounter::Attempts);
    LoopSignals& sig = self.sig();
    for (uint32_t i = 0; i < count; i++) {
        const int32_t sid = multi_dispatch_shard(dispatch, i);
        const uint32_t tid = routes[sid];
        ThreadCtx& owner = server.thread(tid);
        wblat::route(client, op, op_id, tid);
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

// An abandoned attempt has physically reaped some keys. Their events and invalidations go now. Only
// without a worker to send them do they join the next attempt's batch. No owner holds either batch.
void multi_carry_notifications(MultiExecState& previous, MultiExecState& next) {
    notify_discard_speculative(previous.notify, previous.origin_conn_id);
    next.notify.store(previous.notify.exchange(nullptr, std::memory_order_acq_rel),
                      std::memory_order_release);
}

// A CONFIG SET of an EXEC runs with the data commands. What of it belongs to the users waits for
// its turn among the ACL, AUTH and HELLO commands, which run in several places behind the decision.
void multi_config_step(const MultiExecState& state, MultiCommand& command) {
    if (__builtin_expect(!state.config_users, true) || command.io_effect_done ||
        command.kind == MultiCommandKind::IoLocal || command.kind == MultiCommandKind::Prebuilt ||
        !command.op->cmd_name().eq_icase("config"))
        return;
    command.io_effect_done = true;
    command_config_set_users(*command.op);
}

void multi_tracking_visit(MultiExecState& state, void* context, MultiTrackingVisitor visit) {
    const bool users = state.config_users && multi_tracking_view(state).committed;
    for (const auto& command : state.commands) {
        if (__builtin_expect(users, false)) multi_config_step(state, *command);
        visit(context, *command->op, command->kind == MultiCommandKind::Prebuilt,
              command->kind == MultiCommandKind::IoLocal, command->queued.verb == MultiVerb::V_acl,
              command->io_effect_done, command->notify_order_base);
    }
}

#if TOMO_STRICT_BUILD
void strict_pending_discard_mismatch(Client& client, uint8_t kind, uint64_t op);
bool strict_key_hold_blocks(Client& client, const Op& frame);
void strict_order_park(Client& client);
#endif
bool multi_swapped_databases(const Op& op) {
    if (const ScatterState* unit = op.scatter_state()) {
        const uint32_t count = unit->server->cfg().databases;
        uint8_t first = 0, second = 0;
        return unit->kind == Kind::Swapdb && unit->swap_succeeded &&
               multidb_parse_index(op.arg(1), count, first) &&
               multidb_parse_index(op.arg(2), count, second) && first != second;
    }
    // prepare_commands records only real exchanges.
    const auto* unit = static_cast<const MultiExecState*>(op.multi_state());
    return unit && !unit->database_swaps.empty() && multi_tracking_view(*unit).committed;
}

template <bool IofusedPrivateQueue>
bool multi_dispatch_entry_impl(IoLoop& loop, Client& client, Op& op, uint32_t consumed) {
#if TOMO_STRICT_BUILD
    // A pending synthetic state is dispatched only for its own frame.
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
        if (!multi_abandon_entry(loop, client)) {
            // No memory to stage the cleanup. Read this frame again.
            client.set_atomic_backpressure(true);
            loop.mark_active(&client);
            return true;
        }
        return false;
    }
    MultiSession* queue_session = client.multi_session();
    const bool was_queueing = queue_session && queue_session->active;
    const uint64_t op_id = client.rob().dispatch_id();
    if (was_queueing && op_id != queue_session->next_queue_op_id) queue_session->queue_error = true;
    if (__builtin_expect(was_queueing && queue_session->tracking_change, false) &&
        multi_verb(op.spec) == MultiVerb::V_exec) {
        if (!loop.tracking_exec_begin(client)) {
            client.set_atomic_backpressure(true);  // parse this frame again on the next pass
            loop.mark_active(&client);
            return true;
        }
        // Children queued before the arming still name the handlers that record nothing.
        for (auto& queued : queue_session->queue) {
            queued.spec = command_notify_variant(queued.spec);
            if (client.is_tls()) queued.spec = command_tls_variant(queued.spec);
        }
    }
    MultiExecState* dispatch = nullptr;
    const uint64_t latency_started =
        __builtin_expect(loop.srv_->latency_tracking(), false) ? latency_tracking_start() : 0;
    const MultiIoAction action =
        multi_handle_io(*loop.srv_, client, op, loop.self_->id(), dispatch);
    if (action == MultiIoAction::NotHandled) return false;
    if (action == MultiIoAction::Backpressure) {
        client.set_atomic_backpressure(true);
        if (!loop.srv_->atomic_can_admit(loop.self_->id(), true)) loop.capacity_wait_join(&client);
        return true;
    }
    // Whether the reads that follow are tracked is asked of the session at each of them
    // (climon_armed_gate): an EXEC that is dispatched below ends the session only when it is
    // published, after this point.
    if ((action == MultiIoAction::LocalDone || action == MultiIoAction::LocalRejected) &&
        was_queueing && !multi_session_active(client)) {
        if (auto* tracking = loop.climon_conn_find(client.id())) {
            tracking->caching_armed = false;
            loop.tracking_exec_end(client);  // an EXEC answered here has no retirement
        }
    }
    if (was_queueing) {
        queue_session->next_queue_op_id = op_id + 1;
        // CLIENT alone keeps the CACHING choice, so this tests one flag for every other command.
        if ((op.spec->flags & CmdFlags::PreserveCaching) && action == MultiIoAction::LocalDone &&
            multi_session_active(client) && op.argc() > 1 && op.arg(1).eq_icase("tracking"))
            queue_session->tracking_change = true;
    }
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
        loop.finish_prebuilt(&client, op);
        return true;
    }

    bool inbox_full = false;
    if (!multi_dispatch_attempt<IofusedPrivateQueue>(
            *loop.srv_, *loop.self_, loop.scatter_pool_, client, op, dispatch, op_id, loop.touched_,
            loop.touched_list_, loop.ntouched_,
            [&] {
                if (loop.climon_local_trackers_) loop.tracking_prepare_multi(client, *dispatch);
                client.atomic_group_started();
#if TOMO_STRICT_BUILD
                order::mark_barrier(op);
#endif
                client.rob().publish();
            },
            &inbox_full)) {
        // Only an unpublished frame joins. A retry of a published attempt
        // already owns its ROB slot and runs on the transaction retry lane.
        // ExecAttempt has already returned any fresh EXEC to the session.
        if (inbox_full) loop.capacity_wait_join(&client);
        return true;
    }
#if TOMO_STRICT_BUILD
    strict_census_barrier_raise(*loop.srv_,
                                *dispatch);  // a write EXEC holding a whole-scope reader
#endif
    LoopSignals& sig = loop.self_->sig();
    loop.self_->note_command(op.spec->id);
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
// An unpublished synthetic state carries the kind (1 parsed reader, 2
// blocking XREAD wake) and op id of the frame that prepared it.
bool strict_pending_reusable(const MultiExecState& state, uint8_t kind, uint64_t op) {
    return state.strict_pending_kind == kind && state.strict_pending_op == op;
}
void strict_pending_discard_mismatch(Client& client, uint8_t kind, uint64_t op) {
    MultiSession* session = client.multi_session();
    if (!session || !session->pending) return;
    MultiExecState* state = session->pending;
    if (state->published || !state->strict_single_reply ||
        strict_pending_reusable(*state, kind, op))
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
    constexpr uint32_t opaque =
        CmdFlags::AllShards | CmdFlags::RandomShard | CmdFlags::CursorShard |
        CmdFlags::ConfigRoute | CmdFlags::ScriptRoute | CmdFlags::Blocking | CmdFlags::Transaction |
        CmdFlags::StreamRoute | CmdFlags::SubcmdRoute | CmdFlags::PubSub | CmdFlags::Admin;
    if (spec->flags & opaque) return false;
    if (spec->first_key <= 0)
        return !(spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite | CmdFlags::MultiShard));
#ifdef TOMO_STRICT4MK_NC_HOLD_IGNORES_KEYS
    if (read_local_command_is_precise_point(frame)) return true;  // negative-control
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
        if (!hold.wide)
            hold.hashes[hold.count++] = hash;
        else if (sorted)
            hold.sorted.push_back(hash);  // reserved: cannot throw
    }
    if (sorted) std::sort(hold.sorted.begin(), hold.sorted.end());
}
bool strict_lean_hold_names(const MultiSession::StrictLeanHold& hold, const Op& reader,
                            uint64_t hash) {
#ifdef TOMO_MKOPT_NC_HOLD_IGNORES_KEYS
    (void)hold;
    (void)reader;
    (void)hash;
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
    constexpr uint32_t opaque =
        CmdFlags::AllShards | CmdFlags::RandomShard | CmdFlags::CursorShard |
        CmdFlags::ConfigRoute | CmdFlags::ScriptRoute | CmdFlags::Blocking | CmdFlags::Transaction |
        CmdFlags::StreamRoute | CmdFlags::SubcmdRoute | CmdFlags::PubSub | CmdFlags::Admin;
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
bool strict_lean_overlaps(const MultiSession::StrictLeanHold& hold, const Op& reader,
                          const Op& frame, const StrictLeanFrameKeys& keys) {
    switch (keys.kind) {
        case StrictLeanFrameKeys::None:
            return false;
        case StrictLeanFrameKeys::Exact:
            for (uint32_t i = 0; i < keys.count; ++i)
                if (strict_lean_hold_names(hold, reader, keys.hashes[i])) return true;
            return false;
        case StrictLeanFrameKeys::Wide: {
            const uint8_t shape = strict_lean_shapes[frame.spec->id];
            for (uint32_t i = 1; i < frame.argc(); i += shape)
                if (strict_lean_hold_names(hold, reader, strict_hold_hash(frame.arg(i))))
                    return true;
            return false;
        }
        case StrictLeanFrameKeys::Opaque:
            break;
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
const StrictLeanFrameKeys* strict_lean_memo_keys(MultiSession& session, uint64_t id,
                                                 const Op& frame) {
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
uint64_t strict_lean_older_overlap_unfinished(Client& client,
                                              const MultiSession::StrictLeanHold& hold,
                                              const Op& reader, MultiSession* memo = nullptr) {
    auto& rob = client.rob();
    for (uint64_t id = rob.flush_id(); id < rob.dispatch_id(); ++id) {
        const Op& older = rob.at(id);
        if (older.state.load(std::memory_order_acquire) == OpState::Done) continue;
        // STRICT10EFF item 1: each older op is hashed once for all the readers that check it.
        if (const StrictLeanFrameKeys* keys =
                memo ? strict_lean_memo_keys(*memo, id, older) : nullptr) {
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
    if (MultiSession* lean = client.multi_session();
        lean && lean->strict_lean_park_op != UINT64_MAX) {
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
    // A refused synthetic publication belongs to its own frame only.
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
    dispatch.by_worker = true;
    order::strict_lean_request = true;
    const ScatterPrepare prepared = xshard_prepare(server, op, loop.scatter_pool_, self_id,
                                                   client.id(), dispatch, false, &client);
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
    pass_fanout(dispatch.nshards);
    uint32_t* const needed = loop.dispatch_needed_;
    uint32_t participants[kMaxThreads];
    uint32_t nparticipants = 0;
    for (uint32_t i = 0; i < dispatch.nshards; i++) {
        const uint32_t tid = server.worker_of_shard(xshard_dispatch_shard(dispatch, i));
        if (needed[tid]++ == 0) participants[nparticipants++] = tid;
    }
    bool room = true;
    for (uint32_t p = 0; p < nparticipants; p++)
        if (loop.self_->fresh_task_slots(server.thread(participants[p])) <
            needed[participants[p]]) {
            loop.self_->task_line().refused.assign(needed, server.nthreads());
            room = false;
            break;
        }
    for (uint32_t p = 0; p < nparticipants; p++) needed[participants[p]] = 0;
    if (!room) {
        xshard_abandon_unpublished(&state, loop.scatter_pool_, self_id);
        loop.capacity_wait_join(&client);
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
// whole pipeline behind the connection's oldest gated write (at c16 depth 32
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
    (void)client;
    (void)reader;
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
    if (client.transport_lost() || client.dead()) {  // see txn_group_redispatch
        op.detach_scatter_state();
        xshard_destroy(&lean, loop.scatter_pool_, self_id);
        reply_err(op.sink(), "ERR connection closing");
        op.state.store(OpState::Done, std::memory_order_release);
        if (!client.dead()) loop.enqueue_serve(&client);
        loop.mark_active(&client);
        return true;
    }
    if (strict_lean_fallback_waits_for(client, op_id) != UINT64_MAX) {
#ifdef TOMO_CORE_CONCURRENCY_TEST
        order::test_strict_lean_fallback_waits.fetch_add(1, std::memory_order_relaxed);
#endif
        loop.self_->task_line().retry_blocked = true;  // the reply of that command brings us back
        return false;
    }
    auto* state = allocate_state(server, client, self_id, MultiStateKind::Execute);
    if (state) {
        state->strict_single_reply = true;
        state->strict_lean_fallback = true;  // MKOPTFIX: no own-undecided park (multi.h)
        MultiQueuedCommand queued;
        std::vector<MultiQueuedCommand> queue;
        bool ok = queued_copy(op, queued);
        try {
            if (ok) queue.push_back(std::move(queued));
        } catch (...) {
            ok = false;
        }
        if (!ok || !prepare_commands(server, *state, queue, &op)) {
            destroy_multi_state(state);
            state = nullptr;
        }
    }
    if (!state) {  // nobody announces memory: it answers like any read that finds none
        op.detach_scatter_state();
        xshard_destroy(&lean, loop.scatter_pool_, self_id);
        op.clear_reply();
        reply_err(op.sink(), "ERR out of memory");
        op.state.store(OpState::Done, std::memory_order_release);
        loop.enqueue_serve(&client);
        loop.mark_active(&client);
        return true;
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
        if (!loop.self_->task_line()
                 .retry_blocked)  // a barrier or a new route: the next pass sees it
            multi_enqueue_node(server, self_id, lean.strict_lean->node);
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
    if (__builtin_expect(client.multi_session() != nullptr, false) &&
        strict_key_hold_blocks(client, op)) {
        strict_order_park(client);
        return true;
    }
    // Item 5: one predictable table test for every non-reader row.
    const auto reader =
        op.spec && op.spec->id < 256 ? strict_reader_classes[op.spec->id] : StrictReaderClass::None;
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
    // A refused publication leaves its state for the SAME frame only.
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
            try {
                if (ok) queue.push_back(std::move(queued));
            } catch (...) {
                ok = false;
            }
#if TOMO_STRICT_BUILD
            // BUGS15: a standalone RANDOMKEY's first attempt probes one owner (randomkey.inc).
            StrictRandomProbeScope random_probe(op.cmd_name().eq_icase("randomkey")
                                                    ? strict_random_probe_pick(*loop.srv_, op)
                                                    : -1);
#endif
            if (!ok || !prepare_commands(*loop.srv_, *state, queue, &op)) {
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
    // its claimed attempt cost 270 ms).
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
    bool inbox_full = false;
    if (!multi_dispatch_attempt<false>(
            *loop.srv_, *loop.self_, loop.scatter_pool_, client, op, state, reader_id,
            loop.touched_, loop.touched_list_, loop.ntouched_,
            [&] {
                if (loop.climon_local_trackers_) loop.tracking_prepare_multi(client, *state);
                client.atomic_group_started();
                order::mark_barrier(op);
                client.rob().publish();
            },
            &inbox_full)) {
        session->pending = nullptr;
        multi_abandon_unpublished(state);
        if (inbox_full) loop.capacity_wait_join(&client);
        return true;
    }
#if TOMO_STRICT_BUILD
    strict_census_barrier_raise(*loop.srv_, *state);
#endif
    loop.self_->note_command(op.spec->id);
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
                                   Op& op, uint64_t id, BlockingState& block,
                                   ScatterArenaPool& pool) {
    auto* session = ensure_multi_session(client);
    if (!session) return false;
    // Reuse only this blocked op's own unpublished state.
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
            if (block.count) {
                args.push_back("COUNT");
                args.push_back(std::to_string(block.count));
            }
            args.push_back("STREAMS");
            for (const auto& key : block.keys) args.push_back(key.key);
            for (const auto& key : block.keys)
                args.push_back(key.cursor_resolved ? std::to_string(key.cursor.ms) + "-" +
                                                         std::to_string(key.cursor.seq)
                               : key.cursor.ms == UINT64_MAX ? "+"
                                                             : "$");
            Op normalized;
            normalized.spec = op.spec;
            for (const auto& arg : args)
                if (!normalized.push_arg(Slice(arg.data(), arg.size()))) throw std::bad_alloc();
            MultiQueuedCommand queued;
            if (!queued_copy(normalized, queued)) throw std::bad_alloc();
            std::vector<MultiQueuedCommand> queue;
            queue.push_back(std::move(queued));
            if (!prepare_commands(server, *state, queue, &op)) throw std::bad_alloc();
        } catch (const std::bad_alloc&) {
            destroy_multi_state(state);
            return false;
        }
        const auto count = state->shards.size();
        state->watch_pending.store(count);
        state->lists_pending.store(count);
        state->tasks_pending.store(count);
        session->pending = state;
    }
    bool touched[kMaxThreads] = {};
    uint32_t list[kMaxThreads], count = 0;
    if (!multi_dispatch_attempt<false>(
            server, self, pool, client, op, state, id, touched, list, count, [&] {
                state->strict_blocking_origin = &block;
                block.phase.store(BlockingPhase::Transferred, std::memory_order_release);
                client.atomic_group_started();
            }))
        return false;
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
                collect_mget(*scatter);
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
#if !TOMO_STRICT_BUILD
        client.saw(unit_ticket(*loop.srv_, cut->decision.epoch));
#endif
        if (__builtin_expect(cut->snapshot_registered, false))
            loop.scatter_pool_.unregister_snapshot(*loop.srv_, cut, loop.self_->id());
    }
    multi_retire(client, op, loop.multi_deferred_);
    loop.climon_refresh_armed();
    snapshot_bind_io(nullptr, nullptr);
    command_set_local_context(nullptr, nullptr);
}

// Does one of them wait only until the versions of its writes are swept? What the watch of a client still
// refers to can stay for hours, and goes with the end of that watch.
bool multi_upkeep_left(const std::vector<MultiExecState*>& deferred) {
    return std::any_of(deferred.begin(), deferred.end(), [](const MultiExecState* state) {
        return state->watch_refs.load(std::memory_order_acquire) == 0;
    });
}

uint32_t multi_owner_reap_entry(IoLoop& loop) {
    const uint32_t reaped = multi_reap_deferred(loop.multi_deferred_);
    // Memory of answered attempts, kept until the last record has gone: nobody waits for it.
    if (__builtin_expect(reaped != 0, false))
        loop.srv_->idle_stats(loop.self_->id()).upkeep += reaped;
    return reaped;
}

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
        // BUGS15: a standalone RANDOMKEY whose probe missed asks for no other probe. This is its
        // claimed attempt, the census (full walk, nil if empty).
#endif
        Op& root = previous.client->rob().at(previous.exec_op_id);
        if (!prepare_commands(server, *next, queue, &root)) throw std::bad_alloc();
        add_watched_shards(*next);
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
    next->lapses = previous.lapses;
    next->memory_admitted = previous.memory_admitted;  // it was asked when EXEC began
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

// SCRIPT children run when the IO gets to them, in their order, but an EVAL child entered its
// script in the cache when the IO prepared it, before any of them. A SCRIPT FLUSH child removes
// it with the rest. An EVAL child behind the flush enters its script again here, at its place,
// so that SCRIPT EXISTS behind it and the cache after the transaction are as Redis has them.
void multi_script_cache_step(MultiExecState& state, MultiCommand& command) {
    if (__builtin_expect(!state.script_flush, true)) return;
    if (command.kind == MultiCommandKind::IoLocal) {
        if (command.queued.verb == MultiVerb::V_script && command.op->argc() > 1 &&
            command.op->arg(1).eq_icase("flush"))
            state.script_flushed = true;
    } else if (state.script_flushed && command.kind == MultiCommandKind::Scan &&
               (command.queued.spec->flags & CmdFlags::ScriptRoute)) {
        script_exec_reenter(*command.op);
    }
}

bool multi_exec_io_commands(IoLoop& loop, MultiExecState& state) {
#if TOMO_STRICT_BUILD
    // STRICTFIX8 3(c): the IO phase reveals the committed unit's writes: a PUBLISH is causally
    // after every write before it in the transaction, and the tracking chains below invalidate its
    // keys. The unit decided at its ticket, but M covers that ticket only later, and until then a
    // reader resolves without the writes: a subscriber that receives the message and then reads
    // would miss them (MP over pub/sub), and a tracker invalidated now could re-read the old value
    // and keep it. Start no IO effect before M covers the ticket. The EXEC stays in the line of this
    // worker, which M wakes when it has passed the ticket.
    if (state.io_cursor < state.commands.size()) {
        const uint64_t ticket = state.decision.epoch.load(std::memory_order_acquire);
        if (ticket && ticket != kAtomicCancelledEpoch && state.server->atomic_snapshot() < ticket &&
            state.server->strict_m_wait(loop.self_->id(), ticket)) {
            loop.self_->task_line().retry_blocked = true;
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
        if (auto chain = notify_multi_before(client, *state.server,
                                             state.notify.load(std::memory_order_acquire),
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
                                               state.notify.load(std::memory_order_acquire),
                                               command.notify_order_base, true);
            std::shared_ptr<PubSubNotificationChain> chain;
            try {
                chain = notify_tracking_multi_stage(state.notify, client.id(),
                                                    command.notify_order_base);
            } catch (const std::bad_alloc&) {
                // No effect has started. The batch still owns the invalidation.
                multi_enqueue_retry(state);
                return false;
            }
            if (chain) {
                chain->completed = multi_io_child_completed;
                chain->completion = &state;
                notify_behind_connection(client, *chain);
                loop.pubsub_notification_enqueue(std::move(chain));
                return false;
            }
        }
        ++state.io_cursor;
        multi_config_step(state, command);
        multi_script_cache_step(state, command);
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
                                                          std::string(command.queued.argv[2]),
                                                          &child, verb == MultiVerb::V_spublish});
            chain->completed = multi_io_child_completed;
            chain->completion = &state;
            notify_behind_connection(client, *chain);
            loop.pubsub_notification_enqueue(chain);
            return false;
        } else if (child.cmd_name().eq_icase("pubsub")) {
            if (loop.pubsub_start_query(&client, child, &state, state.exec_op_id) ==
                IoLoop::PubSubStartResult::Async)
                return false;
        } else {
            command_set_local_context(&client, loop.self_);
            if (verb == MultiVerb::V_acl)
                acl_command_entry(loop, client, child);
            else if (child.cmd_name().eq_icase("client") &&
                     loop.tracking_exec_child(client, child, command.notify_order_base) !=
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
    // An EXEC that this thread finishes waits for the log like one that an owner has finished.
    const auto finish_exec = [&loop](Client& client, Op& op) {
        AofManager::Owners participants;
        multi_participants(*loop.srv_, op, participants.words);
        if (!loop.srv_->aof().defer_completion(loop.self_->id(), op, &client, &participants)) {
            op.state.store(OpState::Done, std::memory_order_release);
            loop.enqueue_serve(&client);  // mark_active alone waits for the backstop
        }
        loop.mark_active(&client);
    };
    // Reset, then always exchange. Every write of head is an RMW, so a producer after this
    // exchange acquires the reset before it sets the signal, and an earlier node is taken here.
    // A plain look at head first could read empty while the reset still waits in this core's
    // store buffer: the reset would then land on top of the producer's signal.
    multi_retry_signal.pending.store(false, std::memory_order_release);
    auto& inbox = loop.srv_->multi_retry_lane(loop.self_->id()).head;
    auto& line = loop.self_->task_line();
    line.retry = {};
    loop.multi_barrier_ = false;
    // Pair every reset with an exchange, including cleanup-only passes.
    // A relaxed empty probe can miss a producer whose pending bit we just reset.
    MultiRetryNode* stack = inbox.exchange(nullptr, std::memory_order_acq_rel);
    if (loop.multi_wait_ || stack) {
        MultiRetryNode* pending = nullptr;
        while (stack) {
            auto* next = stack->next;
            stack->next = pending;
            pending = stack;
            stack = next;
        }
        auto** tail = &loop.multi_wait_;
        while (*tail) tail = &(*tail)->next;
        *tail = pending;
        pending = std::exchange(loop.multi_wait_, nullptr);
        tail = &loop.multi_wait_;
        while (pending) {
            auto* node = pending;
            pending = node->next;
            line.retry_blocked = false;
            // A unit that was refused stays in this line. It takes no time to wait: what ends the
            // wait brings this worker back, and every pass looks at the line. That is the door Room for a
            // full lane, the end of the save for its barrier, a reply for one of this worker's own read
            // cuts or older commands, the prefix of strict order for a ticket.
            auto defer = [&] {
                node->next = nullptr;
                *tail = node;
                tail = &node->next;
            };
            auto held = [&] {
                if (!loop.srv_->txn_retry_held()) return false;
                // Snapshot clear rings all credit waiters. Arm and check
                // its bit independently of credit availability at park.
                loop.multi_barrier_ = true;
                defer();
                return true;
            };
#if TOMO_STRICT_BUILD
            if (node->kind == MultiRetryNode::Kind::StrictLean) {
                if (held()) continue;
                strict_lean_fallback(loop, *static_cast<ScatterState*>(node->unit));
                if (line.retry_blocked)
                    defer();
                else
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
                Client* client = previous.commit_client;
                const bool collapse = previous.kind == Kind::Flush && previous.phase == 2;
                if (!collapse && !client->closing() && !client->dead() && held()) continue;
                if (previous.kind == Kind::Script)
                    script_escalate_redispatch<IofusedPrivateQueue>(
                        *loop.srv_, *loop.self_, loop.ring_, loop.scatter_pool_, previous);
                else
                    txn_group_redispatch<IofusedPrivateQueue>(*loop.srv_, *loop.self_, loop.ring_,
                                                              loop.scatter_pool_, previous);
                if (line.retry_blocked) {
                    defer();
                    continue;
                }
                // A redispatch may finish the command here (an error reply): serve it now, not
                // at the every-64th-pass backstop. An empty serve costs one visit.
                if (!client->dead()) loop.enqueue_serve(client);
                loop.mark_active(client);
                ++work;
                continue;
            }
            auto* previous = static_cast<MultiExecState*>(node->unit);
            // Ready attempts count as work. Waiting alone is never progress.
            Client& client = *previous->client;
            Op& op = client.rob().at(previous->exec_op_id);
            if (!client.closing() && !client.dead() &&
                !(previous->finalized.load(std::memory_order_acquire) && !previous->doomed) &&
#if TOMO_STRICT_BUILD
                !previous->strict_blocking_repark &&
#endif
                held())
                continue;
            ++work;
#if TOMO_STRICT_BUILD
            if (previous->strict_blocking_repark) {
                if (previous->snapshot_registered)
                    loop.scatter_pool_.unregister_snapshot(*loop.srv_, previous, loop.self_->id());
                auto* block = std::exchange(previous->strict_blocking_origin, nullptr);
                if (loop.climon_local_trackers_)
                    loop.tracking_finish_multi(client, *previous, nullptr, false);
                op.clear_reply();
                op.attach_blocking_state(block);
                block->phase.store(BlockingPhase::RemapRequested, std::memory_order_release);
                client.atomic_group_finished();
                release_admission(*previous);
                multi_budget_retire(*previous);
                if (multi_records_done(*previous))
                    destroy_multi_state(previous);
                else
                    try {
                        loop.multi_deferred_.push_back(previous);
                    } catch (const std::bad_alloc&) {
                    }  // it leaks, as in multi_retire
                loop.mark_active(&client);
                continue;
            }
#endif
            if (previous->finalized.load(std::memory_order_acquire) && !previous->doomed) {
                // Its last read is over, and its read point ends with it. The effects that follow
                // can wait for another worker. That one can be in a save, which waits for this
                // read point and delivers no message meanwhile.
                multi_release_cut(loop, *previous);
#if !TOMO_STRICT_BUILD
                // Whoever gets one of its messages finds what it has written. Strict order waits for
                // the same below.
                loop.srv_->atomic_commit_reach(unit_ticket(*loop.srv_, previous->decision.epoch));
#endif
                if (previous->has_subscription || loop.srv_->cfg().strict_order) {
                    if (multi_exec_io_commands(loop, *previous))
                        finish_exec(client, op);
                    else if (line.retry_blocked) {
                        --work;
                        defer();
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
                                std::string(command->queued.argv[1]),
                                std::string(command->queued.argv[2]), command->op.get(),
                                (command->queued.verb == MultiVerb::V_spublish)});
                        }
                        chain->completed = [](void* context) {
                            multi_enqueue_retry(*static_cast<MultiExecState*>(context));
                        };
                        chain->completion = previous;
                        notify_behind_connection(client, *chain);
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
                    finish_exec(client, op);
                }
                ++work;
                continue;
            }
            if (client.transport_lost() || client.dead()) {  // see txn_group_redispatch
                previous->decision.aborted.store(true, std::memory_order_release);
                if (auto* session = ensure_multi_session(client))
                    multi_restore_watches(*session, *previous);
                multi_close_entry(loop, client);
                op.state.store(OpState::Done, std::memory_order_release);
                // The IO finished this EXEC itself. No owner notice will retire the slot.
                if (!client.dead()) loop.enqueue_serve(&client);
                loop.mark_active(&client);
                ++work;
                continue;
            }
            // No owner can still read P. Release its cleanup pin before asking
            // for N's slot, or eight cancelled cut holders deadlock the window.
            if (previous->snapshot_registered)
                loop.scatter_pool_.unregister_snapshot(*loop.srv_, previous, loop.self_->id());
            MultiExecState* next = nullptr;
            try {
                loop.multi_deferred_.reserve(loop.multi_deferred_.size() + 1);
                next = multi_rebuild_attempt(*previous);
            } catch (const std::bad_alloc&) {
            }
            if (!next) {
                // No memory for another attempt, and nobody announces memory. Nothing of the EXEC has
                // run: it answers as a first attempt does, and its watches go.
                previous->final_reply = MultiFinalReply::ExecOom;
                if (MultiSession* session = client.multi_session()) {
                    multi_restore_watches(*session, *previous);
                    if (!multi_abandon_entry(loop, client)) previous->reset_watch = false;
                }
                op.state.store(OpState::Done, std::memory_order_release);
                loop.enqueue_serve(&client);
                loop.mark_active(&client);
                continue;
            }
            next->admitted = previous->admitted;
            next->admission_generation = previous->admission_generation;
            previous->admitted = false;
            next->refusal.take(previous->refusal);
            next->room.take(previous->room);
            if (!multi_dispatch_attempt<IofusedPrivateQueue>(
                    *loop.srv_, *loop.self_, loop.scatter_pool_, client, op, next,
                    previous->exec_op_id, loop.touched_, loop.touched_list_, loop.ntouched_, [&] {
                        // What this attempt physically reaped has left the store for good.
                        multi_carry_notifications(*previous, *next);
                        if (loop.climon_local_trackers_) {
                            loop.tracking_finish_multi(client, *previous, nullptr, false);
                            loop.tracking_prepare_multi(client, *next);
                        }
                    })) {
                previous->admitted = next->admitted;
                next->admitted = false;
                previous->refusal.take(next->refusal);
                previous->room.take(next->room);
                destroy_multi_state(next);
                if (line.retry_blocked) {
                    --work;
                    defer();
                } else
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
            previous->strict_blocking_origin = nullptr;  // ownership moved only after publication
#endif
            multi_budget_retire(*previous);
            loop.multi_deferred_.push_back(previous);
            loop.srv_->note_txn(loop.self_->id(), TxnCounter::Retries);
            loop.flush_ifid_posts();
            loop.mark_active(&client);
            ++work;
        }
    }
    while (!loop.pending_multi_cleanups_.empty()) {
        MultiExecState* state = loop.pending_multi_cleanups_.front();
        // This IO has answered a seal that names one of its shards. The WATCH stays owed here
        // and goes to whoever owns the shard when the epoch ends.
        if (IoLoop::handoff_names(state, loop.srv_->handoff_held(loop.self_->id()))) {
            shard_seal::Stats::note(loop.srv_->handoff_board().stats.debts_held);
            break;
        }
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
                if (loop.self_->retry_task_room(owner, needed)) continue;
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
// A read counts for a FLUSH as long as it can still look at its cut. Usually that is until it
// retires, right after its execution. Who raises the barrier against new groups (a save, or CONFIG SET
// appendonly) waits for the FLUSH in turn, and then a read must not need anything that waits for the
// end of the barrier: a refused attempt sleeps until then, the save's own IO retires nothing, and the
// first log rewrite holds the replies of the writes in front. So every pass under the barrier gives
// these cuts back. It once asked for the phase of a save instead, and a CONFIG waited for good.
[[gnu::cold]] void multi_release_cut(IoLoop& loop, SnapshotCut& unit) {
    if (unit.snapshot_registered)
        loop.scatter_pool_.unregister_snapshot(*loop.srv_, &unit, loop.self_->id());
}

[[gnu::cold]] void multi_release_cut(IoLoop& loop, MultiRetryNode& node) {
    if (node.kind == MultiRetryNode::Kind::Execute)
        multi_release_cut(loop, *static_cast<MultiExecState*>(node.unit));
    else if (node.kind == MultiRetryNode::Kind::Group)
        multi_release_cut(loop, *static_cast<ScatterState*>(node.unit));
}

[[gnu::cold, gnu::noinline]] void multi_release_idle_reads(IoLoop& loop) {
    for (auto* node = loop.multi_wait_; node; node = node->next) multi_release_cut(loop, *node);
    const auto visit = [&](Client& client) {
        auto& rob = client.rob();
        uint64_t id = rob.flush_id();
        const uint64_t end = rob.dispatch_id();
        for (; id != end; ++id) {
            const Op& op = rob.at(id);
            const OpState state = op.state.load(std::memory_order_acquire);
            const bool executed = state == OpState::Done || state == OpState::AofWait;
            if (executed && op.has_multi_state())
                multi_release_cut(loop, *static_cast<MultiExecState*>(op.multi_state()));
            // A unit has registered its own cut, and a write has none.
            if (!executed && op.has_read_cut() && !op.has_multi_state() && !op.has_scatter_state())
                break;
        }
        if (rob.plain_hold().live())
            loop.scatter_pool_.plain_hold_retire(*loop.srv_, rob.plain_hold(), id, id == end,
                                                 loop.self_->id());
    };
    for (Client* client : loop.self_->clients()) visit(*client);
    // A closing client has left the list above, but its commands still run. The save's IO comes here
    // from inside its walk of this list, which can have gaps then. The connection that asked for the
    // save has nothing in flight (OrderedLocal), so no parse pass has a hold open.
    for (size_t i = 0; i < loop.active_.size(); ++i)
        if (Client* client = loop.active_.at(i)) visit(*client);
}

// The part of this worker while a barrier holds back new groups (Server::set_snapshot_atomic_barrier).
[[gnu::always_inline]] inline void multi_barrier_pass(IoLoop& loop) {
    if (__builtin_expect(loop.srv_->txn_retry_held(), false)) multi_release_idle_reads(loop);
}

uint32_t multi_owner_pass_entry(IoLoop& loop) {
    uint32_t work = multi_owner_reap_entry(loop);
    // Keep allocation, posting and their large stack frame off an empty pass.
    if (__builtin_expect(multi_retry_signal.pending.load(std::memory_order_relaxed), false) ||
        loop.multi_wait_ || !loop.pending_multi_cleanups_.empty())
        work += multi_owner_pass_entry_impl<false>(loop);
    multi_barrier_pass(loop);
    return work;
}

void multi_close_entry(IoLoop& loop, Client& client) {
    // After commitment the same pin defers cleanup until Idle. Keep this cold:
    // the ordinary command dispatch and close_client bodies gain no instruction.
    // Leave the per-IO script FIFO here. close_client calls this on EVERY non-dead entry,
    // before mark_dead, and closing_client_ready on every visit of a closing connection, so no
    // member is freed with its pointer still queued.
    // Living in this out-of-line function keeps close_client, which the IO templates inline into
    // parse_and_dispatch, byte-identical to PRE. A no-op for a connection that never queued.
    // Preserve c1’s live ROB counter reads on close. Owner RUN needs no IO cancellation.
    for (uint64_t id = client.rob().flush_id(); id < client.rob().dispatch_id(); ++id) {
    }
    script_window_forget(*loop.srv_, loop.self_->id(), client);
    if (MultiExecState* cleanup = multi_prepare_close(*loop.srv_, client, loop.self_->id())) {
        try {
            loop.pending_multi_cleanups_.push_back(cleanup);
        } catch (const std::bad_alloc&) {
            // The next visit stages it again.
            multi_restore_watches(*client.multi_session(), *cleanup);
            multi_abandon_unpublished(cleanup);
        }
    }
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
    for (const auto& list : state->watched)
        for (const WatchGroup& group : list->groups)
            state->server->shard(group.shard).watch_remove(*list, false);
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
    multi_budget_retire(*state);
    if (multi_records_done(*state))
        destroy_multi_state(state);
    else
        deferred.push_back(state);
}

void multi_shutdown_entry(IoLoop& loop) {
    if (loop.srv_ && loop.self_) {
        // Return private nodes to the ordinary stopped-owner destructor.
        while (auto* node = loop.multi_wait_) {
            loop.multi_wait_ = node->next;
            auto& head = loop.srv_->multi_retry_lane(loop.self_->id()).head;
            node->next = head.exchange(node, std::memory_order_relaxed);
        }
        // Every producer is joined and the store records have drained. Only
        // completed attempts remain in this IO-owned retry inbox.
        auto* pending = loop.srv_->multi_retry_lane(loop.self_->id())
                            .head.exchange(nullptr, std::memory_order_relaxed);
        while (pending) {
            auto* node = pending;
            pending = node->next;
#if TOMO_STRICT_BUILD
            if (node->kind == MultiRetryNode::Kind::StrictLean ||
                node->kind == MultiRetryNode::Kind::StrictLeanRound2  // STRICT14: round 2 owed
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

void multi_participants(const Server& server, const Op& op, uint64_t owners[2]) {
    for (int32_t sid : static_cast<const MultiExecState*>(op.multi_state())->shards) {
        const uint32_t owner = server.worker_of_shard(sid);
        owners[owner >> 6] |= uint64_t{1} << (owner & 63);
    }
}

void multi_mark_unsaved(Op& op) {
    auto& state = *static_cast<MultiExecState*>(op.multi_state());
    state.unsaved = !state.write_keys.empty() || state.database_publish;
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
    if (session) multi_budget_publish(*session, *state);
    if (session && session->pending == state) {
        if (state->kind == MultiStateKind::Execute && session->active) {
            session->active = false;
            session->queue_error = false;
            session->clear_queue();
        }
        session->pending = nullptr;
    }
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
    constexpr uint32_t global =
        CmdFlags::Admin | CmdFlags::AllShards | CmdFlags::ConfigRoute | CmdFlags::PubSub;
    for (const auto& command : state.commands)
        if (!command->queued.spec || (command->queued.spec->flags & global)) return false;
    return true;
}

// A posted task pins this attempt until its owner completes. IO retries build a
// replacement only after all old tasks finish; no claim bytes are read from a child
// ScatterState, whose groups can change while other shard tasks wait at a barrier.
uint32_t multi_weave_keys(const Task& task, int32_t shard, WeaveKey* out, uint32_t cap,
                          bool* keyless) {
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
        if (claim.key.empty()) continue;  // whole-shard dependency has no probe key
        if (out) out[n] = {claim.hash, claim.key.slice(), 0, false, true};
        ++n;
    }
    return n;
}

bool multi_task_owns_record(const Task& task, const AtomicEntry& entry) {
    const uintptr_t tagged = reinterpret_cast<uintptr_t>(task.scatter);
    const auto* state = reinterpret_cast<const MultiExecState*>(tagged & ~kMultiTaskTag);
    return state && multi_owns_record(*state, entry);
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
#if !TOMO_STRICT_BUILD
        // A command of this EXEC over several shards can have written elsewhere what it has read here.
        for (const auto& command : state.commands)
            if (command->kind == MultiCommandKind::Xshard && command->op &&
                (command->op->spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))) {
                state.aof_reads.note(shard.server()->aof(), shard.store().aof());
                break;
            }
#endif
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
bool multi_task_begun(const Task& task) {
    const auto tagged = reinterpret_cast<uintptr_t>(task.scatter);
    const auto& state = *reinterpret_cast<MultiExecState*>(tagged & ~kMultiTaskTag);
    return state.execution_noted[state.slot(task.shard)] & 1u;
}
bool txn_task_markless(const Task& task) {
    if (multi_task_tagged(task)) return multi_task_markless(task);
    if (!task.scatter || (task.client && task.client->rob().at(task.op_id).has_blocking_state()))
        return false;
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

// Asked on the owner after a placement refusal. The other OlderUnit waits have no
// live pin or need another blind scan. Neither may disappear from polling.
bool multi_line_wait(const Task& task) {
    auto& state = *reinterpret_cast<MultiExecState*>(reinterpret_cast<uintptr_t>(task.scatter) &
                                                     ~kMultiTaskTag);
    return state.place_blockers[state.slot(task.shard)].live() &&
           !state.decision.aborted.load(std::memory_order_acquire) &&
           !state.decision.epoch.load(std::memory_order_acquire);
}

// Retry queues retain ownership/lifetime while the owner samples an existing
// release-published barrier word. No remote links or owner-private fields are read.
bool multi_exec_wait_ready(const Task& task, uint32_t owner, bool event) {
    auto& state = *reinterpret_cast<MultiExecState*>(reinterpret_cast<uintptr_t>(task.scatter) &
                                                     ~kMultiTaskTag);
    auto& server = *state.server;
#ifdef TOMO_EXECWAIT_NO_GUARD
    return true;
#endif
    auto& counters = server.exec_poll_counters(owner);
    // Always let the normal dispatch path forward a stale route.
    if (server.worker_of_shard(task.shard) != owner) return true;
    const auto reason =
        static_cast<ExecPollWait>(state.owner_retries[state.slot(task.shard)].wait_reason);
    bool ready;
    switch (reason) {
        case ExecPollWait::OlderUnit:
            // This owner pinned an older claim in watch_place_unit. While it lives
            // another attempt would stop at the very same test. A blind install
            // still needs the scan before placement, and a wound needs cleanup.
            ready = !state.place_blockers || !state.place_blockers[state.slot(task.shard)].live() ||
                    state.decision.aborted.load(std::memory_order_acquire) ||
                    state.decision.epoch.load(std::memory_order_acquire) ||
                    server.shard(task.shard).store().atomic_may_have_blind_records();
            if (!ready) server.note_txn_own(owner, TxnCounter::PollSkips);
            break;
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
                if (!state.decision.aborted.load(std::memory_order_acquire) &&
                    cursor < list.size()) {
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

// Has a fragment that went back to its queue a step of another worker to wait for (core/step_wait.h)?
// Every one of these rings: an EXEC its participants at each stage, a group or script at its decision, a
// wound at once. With the other reasons it depends on what the part has met (wait_rings).
bool multi_waits_for_step(const MultiOwnerRetryNode& node) {
    if (node.wait_rings) return true;
    switch (static_cast<ExecPollWait>(node.wait_reason)) {
        case ExecPollWait::Arrival:
        case ExecPollWait::Placement:
        case ExecPollWait::OlderUnit:
        case ExecPollWait::Stage:
        case ExecPollWait::Decision:
            return true;
        default:
            return false;
    }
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
struct ExecPollOff {
    void record(ExecPollWait) {}
};
struct ExecPollObservation {
    MultiExecState& state;
    uint32_t sid, owner;
    bool resumed;
    ExecPollProgress before;
    ExecPollObservation(MultiExecState& s, uint32_t shard, uint32_t tid)
        : state(s),
          sid(shard),
          owner(tid),
          resumed(s.execution_noted[s.slot(shard)] & 32u),
          before(s, shard) {
        // Existing spare owner-local noted bit. Reset with the participant at admission.
        state.execution_noted[state.slot(sid)] |= 32u;
    }
    void record(ExecPollWait wait) {
#ifdef TOMO_EXECPOLL_DROP_OBSERVATION
        // Negative control: real tasks still finish, but the diagnostic must fail.
        return;
#endif
        const bool advanced =
            wait == ExecPollWait::Complete || !(before == ExecPollProgress(state, sid));
        state.server->exec_poll_counters(owner)
            .values[resumed][advanced][static_cast<unsigned>(wait)]
            .fetch_add(1, std::memory_order_relaxed);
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
[[gnu::cold]] [[gnu::noinline]] MultiTaskResult multi_execute_task_mode(
    Server& server, const Task& task, Shard& shard, uint32_t owner_thread_id, uint32_t owner_domain,
    AofOwnerContext* aof_context, const MultiRetryPromoter* promoter) {
    if (__builtin_expect(server.debug_exec_poll(owner_thread_id), false)) {
        if (server.latency_tracking())
            return multi_execute_task_diagnostic<Arrival, true>(
                server, task, shard, owner_thread_id, owner_domain, aof_context, promoter);
        return multi_execute_task_diagnostic<Arrival, false>(server, task, shard, owner_thread_id,
                                                             owner_domain, aof_context, promoter);
    }
    if (__builtin_expect(server.latency_tracking(), false))
        return multi_execute_task_tracked<Arrival>(server, task, shard, owner_thread_id,
                                                   owner_domain, aof_context, promoter);
    constexpr bool Tracked = false;
    constexpr bool Diagnostic = false;
#include "multi_execute.inc"
}

#define TOMO_MULTI_ENTRY(name, arrival)                                                            \
    MultiTaskResult name(Server& server, const Task& task, Shard& shard, uint32_t owner_thread_id, \
                         uint32_t owner_domain, AofOwnerContext* aof_context,                      \
                         const MultiRetryPromoter* promoter) {                                     \
        return multi_execute_task_mode<arrival>(server, task, shard, owner_thread_id,              \
                                                owner_domain, aof_context, promoter);              \
    }
#ifdef TOMO_EXECONEWAVE_RESTORE_ARRIVAL
TOMO_MULTI_ENTRY(multi_execute_task_fused, true)
#else
TOMO_MULTI_ENTRY(multi_execute_task_fused, false)
#endif
#undef TOMO_MULTI_ENTRY

MultiTaskResult multi_execute_task(Server& server, const Task& task, Shard& shard,
                                   uint32_t owner_thread_id, uint32_t owner_domain,
                                   AofOwnerContext* aof_context,
                                   const MultiRetryPromoter* promoter) {
    return multi_execute_task_fused(server, task, shard, owner_thread_id, owner_domain, aof_context,
                                    promoter);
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
        size_t index = 0;
        for (const auto& command : state->commands) {
            // Unless multi_exec_io_commands has passed this child already.
            multi_config_step(*state, *command);
            if (index++ >= state->io_cursor) multi_script_cache_step(*state, *command);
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
    multi_budget_retire(*state);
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
    // A stopped owner can relinquish the session before its last attempt.
    while (session->inflight) multi_budget_unlink(*session->inflight);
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
            std::strcmp(queued.spec->name, "FCALL_RO"))
            return true;
    }
    return false;
}
#endif

// DISCARD and EXEC retain reusable storage. A detached attempt, an
// unpublished plan and the WATCH registry all still belong to this IO.
bool Client::migration_session_idle() const {
    const auto& session = *multi_session();
    return !session.active && !session.inflight && !session.pending && session.watched.empty() &&
           session.queue.empty();
}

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
    return session ? static_cast<uint32_t>(session->watched.names.size()) : 0;
}

uint64_t multi_session_memory(const Client& client) {
    const MultiSession* session = client.multi_session();
    if (!session) return 0;
    // The arena holds the arguments of the queued commands and nothing else. Like Redis' multi-mem
    // this also counts what the connection watches: names, keys and the owners' records.
    return (session->queue.empty() ? 0 : session->arena->bytes.size()) + session->watched.memory();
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

TxnKeyName watch_key_name(Slice key) { return TxnKeyName::borrowed(key, FlatStore::hash_key(key)); }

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
#if TOMO_STRICT_BUILD
// Is this the claim of a unit that writes something? Nobody can come behind one that only reads. Asked after its decision.
bool txn_unit_has_effect(const Shard::WatchReservation& r) {
    if (r.unit_kind == 1) return !multi_only_reads(*static_cast<const MultiExecState*>(r.token));
    if (r.unit_kind != 2) return false;
    const auto& unit = *static_cast<const ScatterState*>(r.token);
    return unit.kind != Kind::Script || unit.script_has_writes;
}
#endif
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
    // Its other parts can go home now, and whoever waited for its claims can go on.
    const uint32_t worker = server.worker_of_shard(shard.id());
    if (holder.unit_kind == 1)
        multi_ring_participants(*static_cast<MultiExecState*>(const_cast<void*>(holder.token)),
                                worker, true, MultiWaveBell::Cancel);
    else
        step_taken(*static_cast<const ScatterState*>(holder.token), worker);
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
    bool blocked = false, over = false;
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
#if TOMO_STRICT_BUILD
        // The claim ends with the decision. What the unit has read here is safe from others only once it can be seen.
        // Its connection sends nothing on before the reply is out (BarrierOwner::Exec and ::Scatter).
        if (!aborted && server_ && txn_unit_has_effect(reservation))
            read_until_seen(key.empty(), key.hash(), epoch, 0);
#endif
        if (!aborted && reservation.mutates)
            for (unsigned db = 0; db < dirty.size(); ++db)
                dirty[db] |= reservation.dirty_databases[db];
        over |= reservation.blocking;
        if (reservation.handle) reservation.handle->queue = nullptr;
        if (reservation.refs) reservation.refs->fetch_sub(1, std::memory_order_release);
    }
    list.keep(keep);
    // Whoever takes the claim out has come before the unit itself, and before the word of its commit.
    if (over && has_blocking_waiters()) blocking_claim_over(*this, key);
    if (!watchers_.empty() && (dirty[0] || dirty[1] || dirty[2] || dirty[3])) {
        if (server_)
            server_->note_txn_own(server_->worker_of_shard(id()), TxnCounter::SetupKeyProbes);
        // Deciding a reservation must not allocate.
        for (WatchRecord* record = watchers_.find(key.slice(), key.hash()); record;
             record = WatchIndex::next(*record)) {
            const uint8_t db = record->key->db;
            if ((dirty[db / 64] & (uint64_t{1} << (db % 64))) && watch_current(*record))
                record->client()->set_watch_dirty();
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

bool Shard::watch_active(const WatchRecord& record) const {
    return record.ns ==
           (server_ ? DatabaseMap::Read(server_->databases())[record.key->db] : record.key->db);
}

bool Shard::watch_current(const WatchRecord& record) {
    return record.client()->watch_generation() == record.generation();
}

// Callers still have the registry to trim and the gate to refresh.
void Shard::watch_unlink(WatchRecord& record) {
    WatchList& list = *record.key->list;
    WatchGroup& group = list.group(record);
    watchers_.erase(record);
    if (--group.linked) return;
    list.client->watch_unref();
    const auto last = std::move(group.pin);  // may free the list
}

// Drop the registrations of this key that can no longer matter: those of an earlier generation,
// and those of a client that is dirty already. Its EXEC fails whatever happens to the key now, and
// without this every later write would visit it again.
void Shard::watch_prune_stale(const TxnKeyName& key) {
    WatchRecord* record = watchers_.find(key.slice(), key.hash());
    if (!record) return;
    while (record) {
        WatchRecord* const next = WatchIndex::next(*record);
        if (!watch_current(*record) || record->client()->watch_dirty()) watch_unlink(*record);
        record = next;
    }
    watchers_.trim();
    refresh_has_watches();
}

bool Shard::watch_add(const std::shared_ptr<WatchList>& list) {
    WatchGroup* group = list->group(id_);
    // A connection can close while this registration waits below. Its cleanup then finds nothing to
    // remove here, and nobody would remove what is added after it.
    if (!group || group->released || list->client->watch_generation() != list->generation)
        return true;
#if TOMO_STRICT_BUILD
    // STRICTFIX8: a version decided at a ticket above M is not visible yet. A WATCH registered
    // now observes the key at a cut <= M, without that version, while the version takes effect
    // before the transaction's own later ticket; no reservation names this watcher (reservations
    // are placed at install, for the watchers registered then), so EXEC would commit over it (a
    // lost update). Wait, as for an undecided group, until M covers every decided version of the
    // key (group, transaction or plain record); the WATCH then observes the key with it.
    const uint64_t cut = server_ ? server_->atomic_snapshot() : UINT64_MAX;
#endif
    for (WatchRecord& record : list->on(id_)) {
        if (record.link) continue;  // an earlier turn of this task
        const Slice key = record.slice();
        if (!watch_write_ready(key)) {
            step_wait_known = true;  // the decision of the unit that holds the key
            return false;
        }
        bool pending = false;
#if TOMO_STRICT_BUILD
        uint64_t above = 0;
#endif
        store_.atomic_visit_unit_records(
            record.hash, key, false,
            [&](AtomicEntry& e) {
                if (e.group && e.group_epoch && !e.group_epoch->load(std::memory_order_acquire) &&
                    !(e.group_aborted && e.group_aborted->load(std::memory_order_acquire)))
                    pending = true;
#if TOMO_STRICT_BUILD
                // atomic_epoch: 0 while undecided or cancelled; an aborted unit never becomes visible.
                if (atomic_epoch(e) > cut &&
                    !(e.group_aborted && e.group_aborted->load(std::memory_order_acquire)))
                    above = std::max(above, atomic_epoch(e));
            },
            cut);
        if (above && !pending) {
            // Covered while this looked: the next turn reads a newer cut.
            if (server_->await_commit(above)) step_wait_known = false;
            return false;
        }
#else
            },
            UINT64_MAX);
#endif
        if (pending) {               // WATCH cannot miss an installed group's eventual write
            step_wait_known = true;  // the group's decision
            return false;
        }
        watch_prune_stale(TxnKeyName::borrowed(key, record.hash));
        // Of the key as it is decided: what stands in the table can belong to a unit that was called off
        // and is not taken back yet.
        record.expire_at_ms =
            !watch_active(record) ? -1
            : store_.atomic_has_records()
                ? store_.watch_deadline(store_.atomic_resolve(record.hash, key, UINT64_MAX))
                : store_.watch_deadline(record.hash, key);
        if (!group->linked++) {
            list->client->watch_ref();
            group->pin = list;
        }
        watchers_.insert(record);
        arm_watches();
    }
    return true;
}

bool Shard::watch_remove(WatchList& list, bool wait) {
    WatchGroup* group = list.group(id_);
    if (!group) return true;
    group->released = true;
    bool ready = true;
    for (WatchRecord& record : list.on(id_)) {
        const Slice key = record.slice();
        // Finalizes what is decided on the key, which may dirty the client. `wait` stays behind
        // an EXEC that has validated the key and is not decided yet.
        if (!watch_write_ready(key) && wait) {
            step_wait_known = true;  // the decision of the unit that holds the key
            ready = false;
            break;
        }
        if (record.link) watch_unlink(record);
        // A group's reservation only defers the dirty mark for its watchers. With the last of
        // them gone nothing would look at it again, and it would pin the group for good.
        const auto name = TxnKeyName::borrowed(key, record.hash);
        const auto open = watch_reservations_.find(name);
        if (open == watch_reservations_.end() || watchers_.find(key, record.hash)) continue;
        open->second.held.erase_if([](const TxnHeld& held) {
            if (held.blocking || held.unit_kind || held.entry_kind || held.handle) return false;
            if (held.refs) held.refs->fetch_sub(1, std::memory_order_release);
            return true;
        });
        if (open->second.empty()) watch_reservations_.erase(open);
    }
    watchers_.trim();
    refresh_has_watches();
    return ready;
}

namespace {
std::shared_ptr<WatchList> watch_list_one(int32_t shard, Slice key, uint8_t db, Client* client,
                                          uint64_t generation) {
    auto list = std::make_shared<WatchList>();
    list->client = client;
    list->generation = generation;
    list->bytes = std::make_unique<char[]>(key.n);
    if (key.n) std::memcpy(list->bytes.get(), key.p, key.n);
    list->keys.push_back({list.get(), list->bytes.get(), key.n, db});
    list->groups.push_back({.shard = shard, .begin = 0, .end = 1});
    list->records.push_back({.hash = FlatStore::hash_key(key),
                             .key = list->keys.data(),
                             .ns = static_cast<uint8_t>(key.ns)});
    return list;
}
}

bool Shard::watch_add(Slice key, Client* client, uint64_t generation, uint16_t db) {
    if (db == 256) db = server_ ? server_->databases().logical(key.ns) : key.ns;
    for (WatchRecord* record = watchers_.find(key, FlatStore::hash_key(key)); record;
         record = WatchIndex::next(*record))
        if (record->client() == client && record->generation() == generation &&
            record->key->db == db)
            return true;
    try {
        return watch_add(watch_list_one(id_, key, static_cast<uint8_t>(db), client, generation));
    } catch (const std::bad_alloc&) {
        return false;
    }
}

void Shard::watch_remove(Slice key, Client* client, uint64_t generation) {
    WatchRecord* record = watchers_.find(key, FlatStore::hash_key(key));
    while (record) {
        WatchRecord* const next = WatchIndex::next(*record);
        if (record->client() == client && record->generation() == generation) watch_unlink(*record);
        record = next;
    }
    watchers_.trim();
    refresh_has_watches();
}

bool Shard::watch_validate_and_reserve(Slice key, Client* client, uint64_t generation,
                                       const void* token, std::atomic<uint64_t>* epoch,
                                       std::atomic<bool>* aborted, std::atomic<uint32_t>* refs,
                                       bool mutates, MultiExecState* unit, bool reserve) {
    const TxnKeyName owned = watch_key_name(key);
    watch_finalize_reservation(owned);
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
    if (!watch_append_reservation(owned, claim)) {
        aborted->store(true, std::memory_order_release);
        if (unit)
            multi_ring_participants(*unit, server_->worker_of_shard(id()), true, MultiWaveBell::Cancel);
    }
    return true;
}

template <bool Fifo>
bool Shard::watch_key_ready_impl(const TxnKeyName& owned, const void* token, bool all_units,
                                 uint64_t stamp) {
    if (server_) server_->note_txn_own(server_->worker_of_shard(id()), TxnCounter::SetupKeyProbes);
    const auto found = watch_reservations_.find(owned);
    if (found == watch_reservations_.end()) return true;
    auto& queue = found->second;
    if (token && queue.size() == 1 && queue.front().token == token) return true;
look:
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
        if (r.token == token || !r.blocking) continue;
        // Decided since the look above. Nobody passes a claim that is still in the line: whoever
        // takes it out does what its end asks for (watch_finalize_queue).
        if (!txn_reservation_live(r)) goto look;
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
// Does another unit hold this key for writing? Units that only read it do not change it.
bool Shard::watch_foreign_writer(Slice key, const void* token) {
    if (!has_watches()) return false;
    const auto written = [&](const TxnKeyName& name) {
        const auto found = watch_reservations_.find(name);
        if (found == watch_reservations_.end()) return false;
        for (const WatchReservation& r : found->second.held)
            if (r.token != token && r.blocking && txn_reservation_live(r) &&
                !(r.unit_kind && r.unit_mode == static_cast<uint8_t>(TxnClaimMode::Read)))
                return true;
        return false;
    };
    return written("") || written(watch_key_name(key));
}
// Does any unit hold any key here for writing? One that has just decided does until its claims have gone back.
bool Shard::watch_unit_writes() const {
    if (!has_watches()) return false;
    for (const auto& [name, queue] : watch_reservations_)
        for (const WatchReservation& r : queue.held)
            if (r.blocking &&
                !(r.unit_kind && r.unit_mode == static_cast<uint8_t>(TxnClaimMode::Read)))
                return true;
    return false;
}
bool Shard::watch_group_write_ready(Slice key, const void* token) {
    return !has_watches() ||
           (watch_key_ready("", token, true) && watch_key_ready(watch_key_name(key), token, true));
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

// Whether a write of this unit can tell the key's watchers without a new record, which might find
// no memory and would then refuse the unit.
bool Shard::watch_write_settled(Slice key, uint64_t hash, const void* token) {
    if (watchers_.empty() || !watchers_.find(key, hash)) return true;
    const auto existing = watch_reservations_.find(TxnKeyName::borrowed(key, hash));
    if (existing == watch_reservations_.end()) return false;
    for (const WatchReservation& reservation : existing->second.held)
        if (reservation.token == token) return true;
    return false;
}

void Shard::watch_reserve_write(Slice key, Client* writer, uint64_t writer_generation,
                                const void* token, std::atomic<uint64_t>* epoch,
                                std::atomic<bool>* aborted, std::atomic<uint32_t>* refs) {
    if (watchers_.empty()) return;
    // A later WATCH cannot enter while this key has an undecided record. Only
    // existing registrations need a dirty reservation for this decision.
    const TxnKeyName owned = watch_key_name(key);
    if (auto existing = watch_reservations_.find(owned); existing != watch_reservations_.end())
        for (WatchReservation& reservation : existing->second.held)
            if ((TOMO_TXN_REGISTRY_VISIT(), reservation.token == token)) {
                reservation.mutates = true;
                watch_note_database(reservation, server_, key.ns);
                return;
            }
    if (!watchers_.find(key, owned.hash())) return;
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

void Shard::watch_write_committed(Slice key, const void* token) {
    if (!has_watches()) return;
    if (!watch_write_ready(key, token)) return;
    const TxnKeyName owned = watch_key_name(key);
    watch_prune_stale(owned);
    for (WatchRecord* record = watchers_.find(key, owned.hash()); record;
         record = WatchIndex::next(*record))
        if (watch_active(*record)) record->client()->set_watch_dirty();
}

void Shard::watch_physical_delete(Slice key, bool expired) {
    if (!has_watches()) return;
    const TxnKeyName owned = watch_key_name(key);
    watch_prune_stale(owned);
    for (WatchRecord* record = watchers_.find(key, owned.hash()); record;
         record = WatchIndex::next(*record))
        if (watch_active(*record) && (!expired || record->expire_at_ms >= 0))
            record->client()->set_watch_dirty();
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
        watch_visit_changed([&](uint8_t ns) { return physical_db < 0 || ns == physical_db; },
                            [&](WatchRecord& record, bool changed) {
                                if (changed && watch_active(record))
                                    dirty.push_back(record.client());
                            });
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
    try {
        // Both pre-swap physical namespaces have an alias on THEIR owner. A
        // present key in either side changes both logical keys; absent/absent
        // must preserve WATCH. Expired keys are absent at this owner's cut.
        watch_visit_changed(
            [&](uint8_t ns) { return ns == physical_first || ns == physical_second; },
            [&](WatchRecord& record, bool changed) {
                const uint8_t db = record.key->db;
                if (!changed || (db != first && db != second)) return;
                if (deferred) {
                    deferred->emplace_back(record.client(), record.generation());
                    record.client()->watch_ref();
                } else
                    record.client()->set_watch_dirty();
            });
    } catch (const std::bad_alloc&) {
        return false;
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

// The line of a key. In it stand the units that hold a claim on the key or wait for one, and every single
// write that was refused there: it leaves a mark with the time of its first refusal. Nobody passes an
// older one in the line, so whoever stands in lines waits for older ones there, or for a unit that runs.
// Such waits cannot close a circle if everybody in a line goes as soon as the line lets it. So:
//   1. Nothing of its own connection may hold up who stands in a line. A unit starts when everything
//      before it in its connection is over (scatter_dispatch.barrier, broad_order.h). A write asks for parked
//      commands and undecided groups of its connection before it asks the line; nothing older of its
//      connection can come after that, one lane brought them all (xshard_task_should_defer).
//      A blind group (MSET) knows no age. It never has a place in a line, and nobody who has one waits for
//      it, unless it is installed everywhere and only has to be decided (txn_blind_scan).
//   2. Whoever stands in a line gets a look, also behind an older command of its connection that waits for
//      something else (AtomicParkedTasks::younger).
// docs/design/key-claims.md, has the proof and the circles that were possible without them.
//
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
            step_wait_known = true;  // the decision of the unit that holds the key
            return false;
        }
        // A script writes under claims of its own, so nobody can be in its way here. Should it happen
        // all the same, it is counted, nothing is installed, and the script starts again.
        state.server->note_txn(state.server->worker_of_shard(shard.id()),
                               TxnCounter::OrderViolations);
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
        collect_mget(*scatter);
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
    multi_budget_retire(*state);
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
