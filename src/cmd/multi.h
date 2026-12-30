// multi.h -- MULTI/EXEC and WATCH integration at the atomic snapshot seam.
//
// The implementation is textually included by xshard.cc (multi.inc).  This header intentionally
// exposes only opaque state and the narrow IO/executor hooks needed by the single-TU core.
#pragma once

#include "watch_modified.h"
#include "txn_key_queue.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>
#include <memory>

// A mutating multi-shard EXEC keeps the arrival barrier unless its first dispatch
// proves the prefix complete. The 1.1 control omits it unconditionally.
#if !defined(TOMO_EXECONEWAVE_FUSED_ONEWAVE) && !defined(TOMO_EXECONEWAVE_RESTORE_ARRIVAL)
#define TOMO_EXECONEWAVE_RESTORE_ARRIVAL 1
#endif

namespace tomo {

// True only in a build whose fused EXEC places in each participant's first invocation.
#ifdef TOMO_EXECONEWAVE_RESTORE_ARRIVAL
inline constexpr bool kExecFusedOnewave = false;
#else
inline constexpr bool kExecFusedOnewave = true;
#endif

class Client;
struct CommandSpec;
class IoLoop;
class Op;
#if TOMO_STRICT_BUILD
bool strict_read_dispatch_entry(IoLoop&, Client&, Op&, uint32_t);
#endif
class Server;
class Shard;
class ScatterArenaPool;
struct ScriptWindow;
void script_window_forget(Server&, uint32_t, Client&);
void script_window_resume(Server&, ScatterArenaPool&, uint32_t, Client&);
struct MultiExecState;
struct MultiTrackingView {
    uint64_t snapshot;
    bool execute;
    bool committed;
    bool ordered_io;
};
MultiTrackingView multi_tracking_view(const MultiExecState&);
// This finished SWAPDB, or EXEC around one, exchanged two different databases.
bool multi_swapped_databases(const Op&);
void multi_tracking_children(MultiExecState&, void*,
                             void (*)(void*, Op&, bool prebuilt, bool io_local, bool acl,
                                      bool& io_effect_done, uint32_t order));
struct MultiSession;
size_t multi_recycled_bytes(const MultiSession*);
struct Task;
struct MultiOwnerRetryNode;
// The third owner list is split at shard boundaries. A new blind record concerns every
// fragment in that shard and none of the others. Only the owner touches these links.
struct TxnRetryQueues;
struct TxnRetryLine {
    TxnRetryLine *prev = nullptr, *next = nullptr;
    MultiOwnerRetryNode *head = nullptr, *tail = nullptr;
    TxnRetryQueues* lane = nullptr;
    int32_t shard = -1;
};
struct alignas(64) TxnLineEvents {
    std::atomic<uint64_t> cancellations{0};
    uint64_t seen = 0;  // owner only
};
MultiOwnerRetryNode& multi_owner_retry_node(const Task& task);
bool multi_line_wait(const Task&);
bool multi_exec_wait_ready(const Task&, uint32_t owner, bool event = false);
bool multi_waits_for_step(const MultiOwnerRetryNode&);
void multi_exec_poll_dispatch_wait(const Task&, uint32_t owner);
struct AofOwnerContext;
struct AtomicEntry;
struct AtomicScriptIntent;
struct ScatterState;

inline constexpr uint32_t kTxnClaimsPerShard = 256;

enum class TxnClaimMode : uint8_t { Read, Write };
enum class TxnPhase : uint8_t { Placing, Executing, Wounded };
// A blind group carries no age, so a steady flow of them could refuse a claim unit forever.
// From its first refusal until its last claim is placed, a unit lists its keys on the server
// (Server::txn_key_refused). A multi-key write dispatched on a listed key takes claims like the
// unit, and its age puts it behind the unit: only groups dispatched before the listing, a finite
// set, can refuse the unit again. A restart hands the listing to the next attempt; destruction
// ends it.
class TxnRefusal {
public:
    TxnRefusal() = default;
    TxnRefusal(const TxnRefusal&) = delete;
    TxnRefusal& operator=(const TxnRefusal&) = delete;
    ~TxnRefusal() { drop(); }
    bool listed() const { return listing_.load(std::memory_order_acquire) != nullptr; }
    template <typename Keys>
    void list(Server& server, Keys&& keys);
    void take(TxnRefusal& previous) {
        listing_.store(previous.listing_.exchange(nullptr, std::memory_order_acq_rel),
                       std::memory_order_release);
    }
    void drop();

private:
    struct Listing;
    std::atomic<Listing*> listing_{nullptr};
};
struct TxnClaim {
    // Namespace and immutable key bytes; empty() identifies the whole shard.
    // EXEC borrows its retained generation; independent groups own a fallback.
    TxnKeyName key;
    uint64_t hash = 0;
    TxnClaimMode mode = TxnClaimMode::Read;
    mutable TxnWaiter waiter;  // stable once the attempt is published; also caches the queue
};
// A refused unit's owner-local lifetime pin. No Op, Shard or plain-writer state.
// Only older conflicting units may be retained, so these pins cannot form a cycle.
struct TxnPlaceBlocker {
    std::atomic<uint64_t>* epoch = nullptr;
    std::atomic<bool>* aborted = nullptr;
    std::atomic<uint32_t>* refs = nullptr;
    TxnPlaceBlocker() = default;
    TxnPlaceBlocker(const TxnPlaceBlocker&) = delete;
    TxnPlaceBlocker& operator=(const TxnPlaceBlocker&) = delete;
    ~TxnPlaceBlocker() { clear(); }
    void clear() {
        if (refs) refs->fetch_sub(1, std::memory_order_release);
        epoch = nullptr;
        aborted = nullptr;
        refs = nullptr;
    }
    bool live() const {
        return epoch && epoch->load(std::memory_order_acquire) == 0 &&
               !aborted->load(std::memory_order_acquire);
    }
    void pin(std::atomic<uint64_t>* e, std::atomic<bool>* a, std::atomic<uint32_t>* r) {
        r->fetch_add(1, std::memory_order_relaxed);
        clear();
        epoch = e;
        aborted = a;
        refs = r;
    }
    void take(TxnPlaceBlocker& other) {
        clear();
        epoch = other.epoch;
        aborted = other.aborted;
        refs = other.refs;
        other.epoch = nullptr;
        other.aborted = nullptr;
        other.refs = nullptr;
    }
};

enum class TxnCounter : uint8_t {
    Attempts,
    Retries,
    Dooms,
    Wounds,
    Waits,
    Intents,
    IntentsLive,
    GroupDooms,
    GroupRetries,
    GroupBarriers,
    Executed,
    PlaceWaits,
    WriterWaits,
    WriterMarks,
    BlindRestarts,
    Readonly,
    OrderViolations,
    GroupWounds,
    FastPolls,
    PollSkips,
    FifoWaits,
    FifoPasses,
    WriterPromotions,
    SetupArenaReuses,
    SetupStateReuses,
    SetupKeyProbes,
    DeferredTasks,
    DeferredPolls,
    ExecWaveBells,
    ExecWaveBellSkips,
    ExecWaveBlindSets,
    ExecWaveSlots,
    RetainedExecBytes,
    RetainedReplyBytes,
    RetentionExecReleases,
    RetentionReplyReleases,
    // Cold connection lifecycle evidence in the existing per-owner diagnostics storage.
    TlsShutdownDrains,
    TlsForcedCloses,
    TlsEmptyDrainGuards,
    // Multi-key writes that took claims beside a refused unit.
    GroupClaimedWrites,
    ExecInPlace,
    ExecInPlaceRefused,
    Count
};
// Cold DEBUG EXEC-POLL classification. Only a shard's current owner records its
// observations; atomics permit the diagnostic command to read them concurrently.
// Counters distinguish progress-before-wait from a pure no-progress re-execution.
enum class ExecPollWait : uint8_t {
    Arrival,
    Placement,
    OlderUnit,
    Watch,
    Stage,
    Decision,
    Delay,
    Dependency,
    Complete,
    Count
};
inline constexpr const char* exec_poll_wait_names[] = {"arrival", "placement",  "older_unit",
                                                       "watch",   "stage",      "decision",
                                                       "delay",   "dependency", "complete"};
struct alignas(64) ExecPollCounters {
    std::atomic<uint64_t> wait_skips{0}, wait_releases{0}, wait_backstops{0};
    std::atomic<bool> enabled{false};  // diagnostic selector is per owner, never a shared hot word
    std::atomic<uint64_t> values[2][2][static_cast<unsigned>(ExecPollWait::Count)]{};
};
// DEBUG-only witness arming; no per-operation state on ordinary commands.
void txn_barrier_witness(bool armed);

struct alignas(64) TxnOwnerCounters {
    std::atomic<uint64_t> values[static_cast<unsigned>(TxnCounter::Count)]{};
};
struct MultiRetryNode {
#if TOMO_STRICT_BUILD
    // MKOPT: StrictLean hands a lean strict reader's frame to its IO for the claim fallback.
    // STRICT14 R2IO: StrictLeanRound2 hands a completed wave to its coordinator IO for round 2.
    enum class Kind : uint8_t { Execute, Group, StrictLean, StrictLeanRound2 };
#else
    enum class Kind : uint8_t { Execute, Group };
#endif
    MultiRetryNode* next = nullptr;
    void* unit = nullptr;
    Kind kind = Kind::Execute;
    uint32_t owner_io = 0;  // fits the existing tail padding
};
static_assert(sizeof(MultiRetryNode) == 24);
struct alignas(64) MultiRetryLane {
    std::atomic<MultiRetryNode*> head{nullptr};
    uint32_t age_seq = 0;                             // IO-owned, used only at first admission
    std::atomic<std::atomic<bool>*> signal{nullptr};  // worker TLS; bound before serving
    // Tier A retains the measured script ceiling. The high bit belongs
    // to FIFO membership even when the last live slot has been returned.
    static constexpr uint8_t script_capacity = 4;
    static constexpr uint8_t fifo_bit = uint8_t{1} << (std::numeric_limits<uint8_t>::digits - 1);
    static constexpr uint8_t count_mask = fifo_bit - 1;
    static_assert(script_capacity <= count_mask);
    uint8_t script_admission = 0;                 // IO only: count | FIFO-present bit
    std::atomic<uint8_t> script_releases{0};      // last owners publish; IO folds
    bool cut_waiting = false;                     // IO only: plain-cut FIFO is nonempty
    std::shared_ptr<ScriptWindow> script_window;  // allocated only for waiters
    std::shared_ptr<ScriptWindow> cut_window;     // same FIFO pattern, separate admission slots
};
static_assert(sizeof(MultiRetryLane) == 64);

// Cold writer visitors; self is a scatter writer (possibly an EXEC child).
void multi_cancel_record(AtomicEntry&, const ScatterState* self = nullptr);
void multi_cancel_intent(AtomicScriptIntent&, const ScatterState* self = nullptr);

// A transaction record points to epoch. Standard layout and the zero offset
// let the cold conflict visitor recover the enclosing attempt decision safely.
struct MultiDecision {
    std::atomic<uint64_t> epoch{0};
    std::atomic<bool> aborted{false};
    std::atomic<TxnPhase> phase{TxnPhase::Placing};
    // Immutable admission identity is not on the owners' decision line.
    alignas(64) uint64_t age_ns = 0;
    uint32_t age_io = 0;
    uint32_t age_seq = 0;
    MultiExecState* owner = nullptr;
};
static_assert(std::is_standard_layout_v<MultiDecision>);
static_assert(offsetof(MultiDecision, epoch) == 0);

enum class MultiIoAction : uint8_t {
    NotHandled,
    LocalDone,
    Dispatch,
    Backpressure,
    // Answered locally as a Redis rejectCommand (counted as a rejected call, not a call).
    LocalRejected,
};

enum class MultiTaskResult : uint8_t {
    Retry,
    RetrySoon,
    Complete,
    Final,
};
inline bool multi_task_retry(MultiTaskResult result) {
    return result == MultiTaskResult::Retry || result == MultiTaskResult::RetrySoon;
}

// Owner-local, synchronous promotion; no task or state pointer outlives this call.
struct MultiRetryPromoter {
    void* context;
    void (*promote)(void*, MultiOwnerRetryNode&);
    void (*promote_writer)(void*, const void*, int32_t) = nullptr;
};

// Called after lookup/arity validation.  Transaction controls are handled here; while MULTI is
// active every other accepted command is copied into connection-lived storage and answered QUEUED.
MultiIoAction multi_handle_io(Server& server, Client& client, Op& op, uint32_t owner_io,
                              MultiExecState*& dispatch);
bool multi_pause_writes(const Client& client);
bool multi_queueing(const Client& client);
// Whether memory refuses a FUNCTION LOAD or RESTORE sent on its own: the check a queued one gets,
// or, once their size is known, whether the libraries' `growth` fits. `reader` is the calling worker.
bool multi_library_oom(Server& server, uint32_t reader, uint64_t growth = 0);
void multi_mark_queue_error(Client& client);
// Busy-period transaction handling (script_busy_parse). Done: the reply is published. Pass: not a
// transaction matter (the caller runs its local handler or answers BUSY). Busy: answer BUSY.
// allow_busy marks Redis ALLOW_BUSY commands the caller can run locally; busy_reason is the BUSY
// text an EXEC abort names.
enum class MultiBusy : uint8_t { Done, Pass, Busy };
MultiBusy multi_busy_local(IoLoop&, Server&, Client&, Op&, uint32_t, bool allow_busy,
                           const char* busy_reason);
// The connection gives up its transaction and its watches, and nobody waits for the owners: the
// queue is dropped here, the owners take the watches off when they get to it (as after RESET and
// at close), and from this call on no write counts against the connection. False: no memory to
// hand the watches over. They are still the connection's; the caller cannot do what it was
// asked for.
bool multi_abandon_entry(IoLoop& loop, Client& client);
// A command was refused before it reached the transaction: a wrong number of arguments, no
// permission. If it is EXEC, the transaction ends with the refusal, as in Redis
// (execCommandAbort). The parser calls this before the command carries its row, hence `spec`.
void multi_exec_refused_entry(IoLoop& loop, Client& client, const CommandSpec* spec);

// The IO loop deliberately contains only predicted-cold calls into these entries.  Keeping the
// transaction dispatch and lifetime machinery in multi.inc preserves the layout of the ordinary
// parse/dispatch and retirement paths.
bool multi_dispatch_entry(IoLoop& loop, Client& client, Op& op, uint32_t consumed);
void multi_retire_entry(IoLoop& loop, Client& client, Op& op);
bool multi_exec_io_commands(IoLoop& loop, MultiExecState& state);
void multi_io_child_completed(void* state);
void multi_bind_retry_lane(Server& server, uint32_t io);
// The parking IO found its retry lane non-empty: arm its own pass-entry signal, in case the
// producer was pre-empted between its head CAS and its signal store.
void multi_retry_lane_note_pending();
uint32_t multi_owner_pass_entry(IoLoop& loop);
uint32_t multi_owner_reap_entry(IoLoop& loop);
bool multi_upkeep_left(const std::vector<MultiExecState*>& deferred);
// An attempt in the retry lane is over: all its owners have answered, so none looks at its cut again.
void multi_release_cut(IoLoop& loop, MultiRetryNode& node);
void multi_release_idle_reads(IoLoop& loop);
void multi_close_entry(IoLoop& loop, Client& client);
void multi_shutdown_entry(IoLoop& loop);

uint32_t multi_dispatch_count(const MultiExecState* state);
int32_t multi_dispatch_shard(const MultiExecState* state, uint32_t index);
// Adds the threads that took part in this EXEC.
void multi_participants(const Server& server, const Op& op, uint64_t owners[2]);
void multi_dispatch_started(Client& client, MultiExecState* state);
// The log closed before this EXEC's records were proven to be in it. Retirement says so.
void multi_mark_unsaved(Op& op);
void multi_internal_dispatch_started(MultiExecState* state);
void multi_abandon_unpublished(MultiExecState* state);

// Low-bit tagging reuses Task::scatter without changing the 32-byte queue item.
struct WeaveKey;
uint32_t multi_weave_keys(const Task&, int32_t, WeaveKey*, uint32_t, bool* = nullptr);
bool multi_task_tagged(const Task& task);
// Cold armed scheduler query; prepared command metadata is immutable while posted.
bool multi_task_connection_barrier(const Task& task);
bool multi_task_markless(const Task& task);
bool multi_task_continuation(const Task& task);
// Whether this part has had its first visit on its owner. From then on it can stand in the line of a key.
bool multi_task_begun(const Task& task);
bool txn_task_markless(const Task& task);
// Does this record belong to this fragment's OWN logical unit? The transaction's plain per-key
// installs publish through its own epoch word; every cross-shard command lowered inside the same
// EXEC keeps its own ScatterState and publishes through that one. A caller asking "is there an
// undecided record here that is not mine" has to accept both, or a transaction holds against its
// own child.
bool multi_task_owns_record(const Task& task, const AtomicEntry& entry);
// INFO atomic_exec_order_late: times an EXEC write reached its install with an undecided record
// from another logical unit of the same connection still on this owner -- the ordering violation
// the dispatch-time park in ExLoop::execute() exists to make impossible. It is a BUG counter and
// must read zero; it is separate from atomic_exec_order_holds precisely so that "the hold fired"
// and "the hold fired too late" cannot be confused for one another.
uint64_t multi_exec_order_late();
Task multi_make_task(Client* client, uint64_t op_id, int32_t shard, MultiExecState* state);
MultiTaskResult multi_execute_task(Server& server, const Task& task, Shard& shard,
                                   uint32_t owner_thread_id, uint32_t owner_domain,
                                   AofOwnerContext* aof_context,
                                   const MultiRetryPromoter* promoter = nullptr);
MultiTaskResult multi_execute_task_fused(Server& server, const Task& task, Shard& shard,
                                         uint32_t owner_thread_id, uint32_t owner_domain,
                                         AofOwnerContext* aof_context,
                                         const MultiRetryPromoter* promoter = nullptr);

// IO-side retirement owns state destruction.  Pending MVCC records may retain the shared epoch
// after the EXEC reply, so those states are reaped when their owner-local record refs reach zero.
void multi_retire(Client& client, Op& op, std::vector<MultiExecState*>& deferred);
uint32_t multi_reap_deferred(std::vector<MultiExecState*>& deferred);

// Connection teardown.  A watched connection stays alive until owner tasks remove every registry
// entry; the returned state is dispatched exactly like an internal MULTI task (op_id == UINT64_MAX).
MultiExecState* multi_prepare_close(Server& server, Client& client, uint32_t owner_io);
void multi_session_destroy(MultiSession* session);
#if TOMO_STRICT_BUILD
bool multi_session_writes(const Client& client);
#endif
bool multi_session_active(const Client& client);
uint32_t multi_session_queue_size(const Client& client);
uint32_t multi_session_watch_size(const Client& client);
uint64_t multi_session_memory(const Client& client);
uint64_t multi_session_allocation(const Client& client);
uint64_t multi_session_query_bytes(const Client& client);
uint32_t multi_last_attempts(const Client& client);

// Ordinary owner-local write hook.  The false result means an EXEC still holds a WATCH validation
// reservation on one of this command's keys and the task must be retried, not executed early.
bool multi_plain_write_ready(Shard& shard, Op& op);
// Dispatch rechecks retain A' marks until the final owner execution gate.
bool multi_plain_write_probe(Shard& shard, Op& op);

// Post-join shutdown only (IoLoop::shutdown_clients_after_join), for a Done transaction that its
// IO thread never retired. No worker remains, so no command may run and no owner can consume a
// posted release. retirable() is false when ordinary retirement would execute a queued
// connection-local command (BGSAVE, PUBLISH, CLIENT, ...): that EXEC is not an already-issued
// reply. Otherwise it returns a TLS transaction's retained borrows directly, after which
// multi_retire_entry posts nothing. discard() retires the state without running a command or
// producing a reply.
class ScatterArenaPool;
class WbEngine;
bool multi_shutdown_retirable(Server& server, WbEngine& wb, Client& client, Op& op);
void multi_shutdown_discard(Server& server, WbEngine& wb, Client& client, Op& op,
                            ScatterArenaPool& pool, uint32_t owner_io,
                            std::vector<MultiExecState*>& deferred);

// MKOPTFIX: is this tagged fragment part of a lean strict reader's claim fallback (the synthetic
// read-only EXEC that strict_lean_fallback dispatches from the IO retry lane)? ExLoop::execute()
// asks it on the one line of its dispatch-time own-undecided park (TOMO_STRICT_LEAN_OWN_PARK), so
// no line of ex_execute.inc moves and the macro is empty in the default engine.
//
// That park assumes every undecided unit of the fragment's connection on the shard is OLDER than
// the fragment (a transaction is dispatched in its connection's program order) and therefore never
// waits for it. The claim fallback breaks the assumption: it carries its reader's old op id but is
// dispatched after younger frames of the connection (frames on other keys pass a lean reader). A
// younger atomic MSET can then have an undecided record on the shard while one of its own
// fragments waits on the same owner behind the fallback's parked fragment (an older same-connection
// task in atomic_deferred_; the deferred poll serves one oldest op per connection): the fallback
// waits for the MSET's decision, the MSET for the fallback. The park is not needed
// for the fallback: it is read-only (it can clone no withdrawable candidate into an acknowledged
// write), and no undecided unit of its connection can touch its keys -- every older op on them was
// Done before the reader dispatched (the precondition) and every younger frame on them is held
// unparsed until the reader is Done (the key-overlap hold) -- so the connection's own-version
// overlay shows it no undecided value. Its fragments still wait for older parked tasks of their
// connection (has_parked_predecessor) and for claims, as every EXEC fragment does.
#if TOMO_STRICT_BUILD
bool multi_task_strict_lean_fallback(const Task& task);
#define TOMO_STRICT_LEAN_OWN_PARK(task) !multi_task_strict_lean_fallback(task)&&
#else
#define TOMO_STRICT_LEAN_OWN_PARK(task)
#endif

// MKOPTFIX2: a claim fallback fragment that waits before placing its claims (its arrival scan, or
// the other participants' arrival) is re-polled every owner pass (RetrySoon, the fast lane) like a
// mutating EXEC's, not once per rotation of the slow lane. The fallback places read claims that
// every atomic MSET writing one of its keys waits for (watch_group_write_ready, all units); a
// participant left in the slow lane (one rotation entry per pass, behind every other parked
// transaction fragment of the owner) kept its siblings' claims placed for 0.5-2 s per fallback at
// the 32-key pipelined cells (timing of arrival -> placement), the MSETs behind
// them held their undecided records and their connections' later writes, and new fallbacks waited
// for those records in their arrival scans: a convoy that collapsed throughput to ~1k/s. Placed,
// joined and deciding participants already use the fast lane. On multi_execute.inc's own line
// (empty in the default engine), so no line of that shared body moves. A read that starts
// with its claims (strict_claim_first) places the same claims, on every such read.
#if TOMO_STRICT_BUILD
#ifndef TOMO_MKOPTFIX2_NC_SLOW_ARRIVAL
#define TOMO_STRICT_LEAN_ARRIVING(state) \
    || (state).strict_lean_fallback || (state).strict_claim_first
#else
#define TOMO_STRICT_LEAN_ARRIVING(state)  // negative-control: the slow lane, as before
#endif
#else
#define TOMO_STRICT_LEAN_ARRIVING(state)
#endif

}  // namespace tomo
