// Executor scheduling, shard maintenance, local reads, and completion notification.
// Included by the runtime TUs (main.cc, genthread.cc, reorder.cc) and through io_loop.h;
// latency_tracking.cc also supplies cold member definitions. ex_execute.inc supplies task bodies
// and ex_txn_chain.inc supplies transaction retry members at fixed points inside ExLoop.
//
// Each active executor alone mutates its owned shards' data and indexes; read-local readers
// publish accepted key occurrences to their owners. Routing is rechecked before store access,
// and no owner work follows an ExDrain acknowledgement until ownership is installed. Read-local
// captures stay within a QSBR rotation and use copy/validate/demote without reader retries.
// Release Done publishes replies to the connection's IO owner, which retires and sends them.
// Inbound task notify masks are hints: idle sweeps inspect queue state without them before
// the blocked-flag/recheck/wait handshake. ReadyMask (or a claimed client_in post) is the IO
// owner's completion signal; notify_sender fences Done before that publication. The executor
// ring carries wakeups and persistence work, not socket sends.
#pragma once
#if TOMO_STRICT_BUILD
#include <list>
#include <map>
#include <unordered_map>
#include <unordered_set>
#endif
#include "../cmd/t_hash_readlocal.h"
#include "../cmd/command_keys.h"
#include "../cmd/txn_retry_queue.h"
#include "atomic_parked.h"
#include "long_yield_budget.h"
#include "../base/bitcount.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <ctime>
#include <deque>
#include <type_traits>
#include "server.h"
#include "signal.h"
#include "genthread_pipeline.h"
#include "read_local.h"
#include "../net/conn.h"
#include "../net/resp.h"
#include "../net/uring.h"
#include "../net/wb.h"
#include "../cmd/command.h"
#include "../cmd/cmdmeta.h"
#include "../cmd/long_yield.h"
#include "../cmd/blocking.h"
#include "../cmd/multi.h"
#include "../cmd/notify.h"
#include "../cmd/scripting.h"
#include "../cmd/slowlog.h"
#include "../cmd/xshard.h"
#include "../persist/aof.h"

namespace tomo {

// Bound empty polling before the mask-independent sweep and blocked-flag handshake.

// How many ops are gathered before executing, so their storage prefetches can overlap. Large enough
// that the prefetches have time to land, small enough that the batch stays in L1.
inline constexpr uint32_t kExecBatch = kGenthreadExBatchOps;
inline constexpr uint32_t kReadLocalPrefetchKeys = kExecBatch;
// The armed coarse rotation alternates these two equal quanta. One owner quantum per captured
// producer bounds the stretch before WB by active producers rather than by queued depth, while the
// local quantum matches the most one parse invocation can append for a connection.
inline constexpr uint32_t kReadLocalDrainChunkOps = kGenthreadIfidBatchOps;
inline constexpr uint32_t kReadLocalOwnerTaskChunkOps = kGenthreadExBatchOps;
// Local admission is exactly one entry. Demotions are independent holder waves.
static_assert(kExecBatch <= UINT8_MAX);
static_assert(kExecBatch <= 32);
static_assert(kGenthreadIfidBatchOps <= kExecBatch);
static_assert(kReadLocalDrainChunkOps == kExecBatch);
static_assert(kReadLocalOwnerTaskChunkOps == kExecBatch);
static_assert((kExecBatch & (kExecBatch - 1)) == 0);

// init on the worker creates Impl only when read-local is enabled; disabled operation allocates
// nothing. After join, the boot thread runs read_local_shutdown_drain on graceful paths and
// destroys the executor vector, freeing Impl. Join orders those accesses. Server, ThreadCtx
// and demotion context are borrowed; the wrapper provides no other cross-thread synchronization.
struct ReadLocalExState {
    // Owns the bounded lane, fallback array and deferred reclamation queue. The local parser
    // enqueues ROB handles and the same thread drains them. Demotion credits bound worst-case
    // owner fanout; raw callbacks/Client handles stay live until completion or demotion. Shard
    // retire sinks must follow ownership before this thread accesses a moved store.
    struct Impl {
        using DemoteFn = bool (*)(void*, Client*, const uint64_t*, const ReadLocalFallbackReason*,
                                  uint32_t, uint32_t&);

        // Borrowed ROB handle, valid until local completion/demotion removes it. A 16-byte
        // entry needs no shard/scatter fields; demotion builds owner Tasks from the op id.
        struct LaneEntry {
            Client* client;
            uint64_t op_id;
        };
        static_assert(sizeof(LaneEntry) == 16);

        std::unique_ptr<LaneEntry[]> lane;
        // A failed probe can sit behind an earlier bounded demotion wave. Preserve its original
        // reason until that exact ROB op is lowered instead of reclassifying the suffix as Context.
        std::unique_ptr<ReadLocalFallbackReason[]> lane_fallbacks;
        uint32_t lane_head = 0;
        uint32_t lane_tail = 0;
        uint32_t lane_count = 0;
        // Keys still to copy, also an upper bound on owner tasks on demotion.
        // Two keys on the same shard still cost two local lookups.
        uint32_t lane_demotion_demand = 0;
        bool lane_has_tombstones = false;
        uint8_t reserved_policy = 0;  // keep the remaining lane offsets
        bool keymiss_notify_armed = false;
        uint16_t lane_mask = kInboxSlots - 1;
        // A DEBUG cap may lower admission, never change the physical mask.
        uint16_t lane_admit_cap = static_cast<uint16_t>(kInboxSlots);
        void* demote_context = nullptr;
        DemoteFn demote = nullptr;
        ReadLocalDeferredQueue deferred;

        void rebind_owned_shards(ThreadCtx& owner) {
            ReadLocalRetireSink* sink = deferred.sink();
            if (!sink) std::abort();
            for (Shard* shard : owner.shards()) shard->store().rebind_read_local_retire_sink(*sink);
        }
    };

    std::unique_ptr<Impl> impl;
};

using ReadLocalExImpl = ReadLocalExState::Impl;
static_assert(offsetof(ReadLocalExImpl, lane_mask) == 36);
static_assert(offsetof(ReadLocalExImpl, lane_admit_cap) == 38);

// Stack-only captures borrow immutable objects and table words within the current QSBR
// rotation. Consumers validate before completing; no captured pointer may escape the rotation.
template <uint32_t Capacity>
struct ReadLocalCaptureBuffer {
    FlatStore::ReadLocalPrefetchCapture entries[Capacity];
};

// Contract: one physical thread owns the ring, retry queues, caches and optional local-read
// lane. Server/ThreadCtx and queued Client/ROB handles are borrowed; their lifetimes must cover
// all pending work.
// Init precedes activation;
// placement acknowledgements delimit every shard/vector access. Task queues publish across
// threads; reply completion uses release Done and a fenced notification. Refused posts retain
// work for later passes, never spin in place or drop it. Init reports resource failure; invalid
// ownership/accounting aborts, and allocation failures are handled only where explicitly caught.
// Path-bound/generated methods and their definition order are part of the source-tool interface.
class /* TOMO_TOOL_BIND ExLoop */ ExLoop {
public:
    using FusedCompletionFn = void (*)(void*, Client*);
#if TOMO_STRICT_BUILD
    // Joined cleanup: IO owns the abandoned Ops/scatter states; this list owns
    // only borrowed Task references, which must disappear before Client teardown.
    void strict_reap_held() {
        if (!strict_state_) return;
        strict_reap_index();
        strict_wake_.store(false, std::memory_order_relaxed);
        if (srv_ && self_) srv_->strict_iop().parked(self_->id(), 0);
    }
#endif

    // Bind the pinned physical thread's executor before entering its loop. Optional local-read
    // allocation, ring initialization or database-wake registration can return false. Earlier
    // bindings may already exist on failure; this is not a transactional initializer. A dormant
    // executor waits for explicit activation before publishing its ring as the thread endpoint.
    bool init(Server* srv, ThreadCtx* self) {
        srv_ = srv;
        self_ = self;
#if TOMO_STRICT_BUILD
        srv_->strict_iop().bind(self_->id(), &strict_wake_);
        strict_bind_sleeper();
#endif
        srv_->bind_owner_notify_pending(self_->id(), &notify_keyless_pending_);
        aof_manager_ = srv->aof().configured() ? &srv->aof() : nullptr;
        cfgfix_register_executor(srv, self->id(), this, [](void* opaque, int action) {
            auto& loop = *static_cast<ExLoop*>(opaque);
            if (action == 2) {
                loop.aof_flush_pass();
                for (Shard* shard : loop.self_->shards())
                    if (shard->store().aof().has_pending()) return false;
                return !loop.srv_->aof().completions_pending(loop.self_->id());
            }
            loop.set_storage_holds(0);  // it was the other log's, or nobody's. A save says it again
            loop.aof_manager_ = action == 1 ? &loop.srv_->aof() : nullptr;
            return true;
        });
        // Multiplication by an odd word is injective modulo 2^64. Every thread
        // therefore starts at a distinct nonzero xorshift state, including 0.
        foreign_touch_random_ = (static_cast<uint64_t>(self->id()) + 1) * 0x9e3779b97f4a7c15ULL;
        lb_controller_armed_ = srv->key_lb_signals_enabled();
        {
            if (srv->read_local_enabled()) {
                std::unique_ptr<ReadLocalExImpl> impl(new (std::nothrow) ReadLocalExImpl);
                if (!impl) return false;
                const uint32_t slots = self->task_capacity(self->id());
                if (!std::has_single_bit(slots) || slots > UINT16_MAX) return false;
                impl->lane_mask = slots - 1;
                impl->lane_admit_cap = slots;
                impl->lane.reset(new (std::nothrow) ReadLocalExImpl::LaneEntry[slots]);
                impl->lane_fallbacks.reset(new (std::nothrow) ReadLocalFallbackReason[slots]);
                if (!impl->lane || !impl->lane_fallbacks || !impl->deferred.init(srv, self))
                    return false;
                read_local_.impl = std::move(impl);
            }
        }
        ring_.track_owned_completions();
        const auto entries = g_boot_rings.owner_entries;
        if (!ring_.init(entries ? entries : owner_ring_entries(srv_->nthreads()))) return false;
        ring_.bind_entry_counters(self_->id(), true);
        if (!srv_->databases().watch_wake(self_->id(), ring_)) return false;
        initialized_ = true;
        return true;
    }

    // Fused tenure shares the physical thread with IoLoop. IoLoop remains the published wake
    // endpoint because it owns the only blocking wait; this ring still carries persistence CQEs.
    void activate_fused() {
        if (!initialized_) std::abort();
        blocking_bind_executor(srv_, self_, &ring_);
        if (read_local_enabled())
            self_->bind_read_local_retire_sink(*read_local_impl().deferred.sink());
        for (Shard* shard : self_->shards()) {
            shard->bind_notify_pending(&notify_keyless_pending_);
            if (read_local_enabled())
                shard->store().configure_read_local(true, *read_local_impl().deferred.sink());
        }
    }

    void bind_fused_completion(void* context, FusedCompletionFn completion) {
        fused_io_context_ = context;
        fused_completion_ = completion;
    }

    void bind_read_local_demotion(void* context, ReadLocalExImpl::DemoteFn demote) {
        if (!read_local_enabled() || !context || !demote) std::abort();
        read_local_impl().demote_context = context;
        read_local_impl().demote = demote;
    }

    // The armed parser is the only producer and calls this immediately after its own
    // local_read_lane_has_room() verdict on the same op, with nothing that can consume lane
    // room in between (only demand releases can run there). It already holds the Op, its MGET
    // classification and its demotion demand, so this is the four lane stores and nothing else.
    __attribute__((always_inline)) void enqueue_local_read(Client* client, uint64_t op_id,
                                                           uint32_t demand) {
        auto& state = *read_local_.impl;
        state.lane[state.lane_tail] = {client, op_id};
        state.lane_fallbacks[state.lane_tail] = ReadLocalFallbackReason::None;
        state.lane_tail = (state.lane_tail + 1) & state.lane_mask;
        state.lane_count++;
        state.lane_demotion_demand += demand;
    }

    [[gnu::always_inline]] bool local_read_lane_has_room(uint32_t keys = 1) const {
        if (!read_local_enabled()) return false;
        const auto& lane = read_local_impl();
        // A legal MGET fits an empty lane (task_lane_slots covers one
        // gather per worker). The debug cap continues to count handles.
        return lane.lane_count < lane.lane_admit_cap &&
               (kStrictBuild || lane.lane_demotion_demand + keys <= lane.lane_mask + 1u);
    }

    // Called at the existing EX turn boundary, including the priority image. Lane entries
    // contain handles, never captures: captures still die inside each bounded drain.
    void note_rl_drain_turn() {
        auto& lane = read_local_impl();
        auto& c = srv_->rl_drain_counters(self_->id());
        c.turns.fetch_add(1, std::memory_order_relaxed);
        c.carry.fetch_add(lane.lane_count, std::memory_order_relaxed);
        if (lane.lane_count > c.carry_max.load(std::memory_order_relaxed))
            c.carry_max.store(lane.lane_count, std::memory_order_relaxed);
    }

    [[gnu::noinline]] void strict_local_read_begin();
    [[gnu::noinline]] ReadLocalFallbackReason strict_local_read(Op& op);

    // One full or final partial owner chunk has retired and published its commits.
    uint32_t drain_local_read_owner_boundary() {
        auto& lane = read_local_impl();
        const uint32_t before = lane.lane_count;
        const uint32_t work = drain_local_reads_bounded(kReadLocalDrainChunkOps);
        const uint32_t entries = before - lane.lane_count;
        auto& c = srv_->rl_drain_counters(self_->id());
        c.boundaries.fetch_add(1, std::memory_order_relaxed);
        c.boundary_entries.fetch_add(entries, std::memory_order_relaxed);
        if (entries > c.boundary_max.load(std::memory_order_relaxed))
            c.boundary_max.store(entries, std::memory_order_relaxed);
        return work;
    }

    void note_local_read_demoted(const Op& op) {
        if (!read_local_enabled()) std::abort();
        release_local_read_demotion_demand(op);
        read_local_impl().lane_has_tombstones = true;
    }

    void preserve_local_read_fallback(Client* client, uint64_t op_id,
                                      ReadLocalFallbackReason reason) {
        if (!read_local_enabled() || !client || reason == ReadLocalFallbackReason::None)
            std::abort();
        auto& lane = read_local_impl();
        for (uint32_t offset = 0; offset < lane.lane_count; offset++) {
            const uint32_t index = (lane.lane_head + offset) & lane.lane_mask;
            const auto& task = lane.lane[index];
            if (task.client != client || task.op_id != op_id) continue;
            if (!client->rob().pending_read_local(op_id)) std::abort();
            if (lane.lane_fallbacks[index] == ReadLocalFallbackReason::None)
                lane.lane_fallbacks[index] = reason;
            return;
        }
        std::abort();
    }

    void set_read_local_keymiss_notify(bool armed) {
        if (!read_local_enabled()) std::abort();
        read_local_impl().keymiss_notify_armed = armed;
    }

    bool read_local_keymiss_notify_armed() const {
        return read_local_enabled() && read_local_impl().keymiss_notify_armed;
    }

    void read_local_shutdown_drain() {
        if (read_local_enabled()) (void)read_local_impl().deferred.drain_shutdown();
    }

    // The balancer's span of an owner pass. A pass ends with its maintenance turn, which reads the
    // clock as it leaves. If nothing ran after that reading, it is the end of the span as well.
    struct PassSpan {
        ExLoop& loop;
        pull::OwnerSpan span;
        explicit PassSpan(ExLoop& owner) : loop(owner) { loop.pass_end_ns_ = 0; }
        ~PassSpan() { span.end_at(std::exchange(loop.pass_end_ns_, 0)); }
    };

    /* TOMO_TOOL_FUNCTION fused_baseline_pass */
    uint32_t /* TOMO_TOOL_BIND fused_baseline_pass */ fused_baseline_pass() {
        PassSpan account_owner(*this);
        if (read_local_enabled()) return fused_pass_impl<kGenthreadExBatchOps, true, false, true>();
        return fused_pass_impl<kGenthreadExBatchOps, true>();
    }

#include "fused_owner_turn.inc"

    // Contract: run one owner turn on the fused physical thread. ConsumeTasks selects inbox
    // service; IofusedPrivateQueue selects fixed fused lanes; InterleaveLocalReads alternates
    // bounded local/owner chunks. Require initialized callbacks and stable ownership until the
    // control tail. Captures die before the seq_cst QSBR tick at scope exit. Retry/forward/AOF
    // queues retain blocked work; return value is work/needed polling, not completed replies.
    // ExDrain skips shard work after acknowledgement, and this turn never blocks on the ring.
    /* TOMO_TOOL_FUNCTION fused_pass_impl */
    template <uint32_t BatchOps, bool ConsumeTasks, bool IofusedPrivateQueue = false,
              bool InterleaveLocalReads = false>
    uint32_t /* TOMO_TOOL_BIND fused_pass_impl */ fused_pass_impl() {
#if TOMO_STRICT_BUILD
        order::ExecutionScope ord_pass_scope(self_->id(), nullptr);
        srv_->ord_poll(self_->id());
#endif
        seed_round_cost();
        // Phase 1: bind the rotation lifetime and check ownership barriers.
        ++exec1s_counters[self_->id()].owner_passes;
        Server::ClientWorkScope client_work(*srv_, self_->id());
        if (read_local_enabled()) self_->require_read_local_quiescent();
        cached_now_ms_ = kClockPending;
        // LB can change this owner's shard vector. Retirement sinks must follow that ownership
        // before any work. Server::adopt_read_local_retire_sink binds at the ownership edge;
        // this pass reaffirms the binding. lb_control_pass also rebinds notification sinks.
        if (lb_rebind_pending_ && srv_->lb_stage() != LbStage::ExDrain)
            read_local_rebind_owned_shards_after_lb();
#ifdef TOMO_RL_CACHE_DEBUG
        if (read_local_enabled()) srv_->debug_assert_read_local_sinks_follow_ownership(self_->id());
#endif
        const bool lb_frozen = lb_controller_armed_ && srv_->lb_stage() == LbStage::ExDrain;
        if (read_local_enabled() && (!lb_frozen || !srv_->lb_acked(self_->id())))
            srv_->drain_local_access(self_->id());
        if (!lb_frozen) refresh_live_config();
        MaintenanceTurn turn(*this, false, lb_frozen);
        if (maxmemory_enabled_ && std::exchange(turn.state.slept, false)) hear_of_loans();

        if constexpr (InterleaveLocalReads) {
            static_assert(ConsumeTasks && BatchOps == kReadLocalOwnerTaskChunkOps);
            if (!read_local_enabled()) std::abort();
        }
        // Retry and snapshot obligations always precede local and fresh owner work.
        uint32_t did = 0;
        if (lb_frozen) {
            pass_now_ms();
            if (!srv_->lb_acked(self_->id())) {
                did += service_stale_forwards<BatchOps, IofusedPrivateQueue>();
                did += drain_releases(true);
                if (__builtin_expect(notify_retries_pending(), false))
                    did += service_notify_retries();
                did += service_multi_retries<IofusedPrivateQueue>();
                did += service_atomic_deferred<IofusedPrivateQueue>();
                did += service_xshard_retries<IofusedPrivateQueue>();
                if (xshard_retries_.empty())
                    did += service_ordered_deferred<BatchOps, IofusedPrivateQueue>();
                if constexpr (ConsumeTasks)
                    if (xshard_retries_.empty() && ordered_deferred_.empty()) {
                        did +=
                            /* TOMO_TOOL_BIND drain_tasks */ drain_tasks<BatchOps,
                                                                         IofusedPrivateQueue>(true);
                    }
                flush_xshard_commits();
                did += aof_flush_pass();
                did += drain_notify_keyless(self_->sig());
                // A waiting SYNC task must be able to finish before ExDrain
                // acknowledges. Spend only this turn's destruction/grace
                // debit. Once acknowledged the old owner touches no shard.
                did += spend_maintenance(true);
            }
#if TOMO_STRICT_BUILD
            if (srv_->lb_acked(self_->id())) strict_suspend_wake();
#endif
            did += ring_.for_each_cqe([&](io_uring_cqe* cqe) { on_cqe(cqe); });
            did += lb_control_pass();
            pass_end_ns_ = 0;  // completions and the acknowledgement came after the turn
        } else {
            did += snapshot_control_pass<BatchOps, IofusedPrivateQueue>();
            did += service_stale_forwards<BatchOps, IofusedPrivateQueue>();
            did += drain_releases();
            if (__builtin_expect(notify_retries_pending(), false)) did += service_notify_retries();
            if (!snapshot_blocks_tasks()) {
                did += service_multi_retries<IofusedPrivateQueue>();
                did += service_atomic_deferred<IofusedPrivateQueue>();
                did += service_xshard_retries<IofusedPrivateQueue>();
                if (xshard_retries_.empty())
                    did += service_ordered_deferred<BatchOps, IofusedPrivateQueue>();
                if constexpr (ConsumeTasks)
                    if (xshard_retries_.empty() && ordered_deferred_.empty()) {
                        if (intake_clear()) {
                            if constexpr (InterleaveLocalReads)
                                did += /* TOMO_TOOL_BIND drain_tasks_read_local_interleaved */
                                    drain_tasks_read_local_interleaved<IofusedPrivateQueue,
                                                                       BatchOps>();
                            else
                                did += drain_tasks<BatchOps, IofusedPrivateQueue>();
                        } else if (!storage_holds_intake()) {
                            did += snapshot_owner_state_ == SnapshotOwnerState::None
                                       ? drain_tasks<BatchOps, IofusedPrivateQueue>()
                                       : drain_snapshot_round<IofusedPrivateQueue>();
                        }
                    }
            }
#if TOMO_STRICT_BUILD
            if (snapshot_blocks_tasks()) strict_suspend_wake();
#endif
            flush_xshard_commits();
            did += aof_flush_pass();
            did += ring_.for_each_cqe([&](io_uring_cqe* cqe) { on_cqe(cqe); });
        }
        // Phase 3: finish local tails and reclamation, then run the control tail outside an
        // LB freeze. An LB-frozen pass may already have acknowledged above and touches no shard here.
        if (read_local_enabled()) {
            compact_round_tombstones();
            note_rl_drain_turn();
            // Adopt the debug cap with one relaxed load per rotation, storing only on change.
            // Admission reads the thread-local uint16. Zero derives the physical lane capacity.
            const uint32_t cap = srv_->debug_read_local_lane_cap();
            const uint32_t slots = read_local_impl().lane_mask + 1u;
            const uint16_t want = cap ? std::min(cap, slots) : slots;
            if (__builtin_expect(read_local_impl().lane_admit_cap != want, false))
                read_local_impl().lane_admit_cap = want;
        }
        if (!lb_frozen) did += owner_control_tail();
        // Incoming deferred task work and outstanding IO do not require any
        // owner task to have progressed first. Keep the fused loop active until
        // those CQEs can be reaped on its next pass.
        if (ring_.completion_service_needed()) {
            did += ring_.serve_completions();
            pass_end_ns_ = 0;  // the pass went on after its turn
        }
        // The enclosing IO pass performs the mask-independent sweep
        // exactly once before arming both halves of this fused worker.
        return did;
    }

    /* TOMO_TOOL_FUNCTION fused_baseline_sweep */
    uint32_t /* TOMO_TOOL_BIND fused_baseline_sweep */ fused_baseline_sweep() {
        PassSpan account_owner(*this);
        if (read_local_enabled())
            return fused_sweep_impl<kGenthreadExBatchOps, true, false, true>();
        return fused_sweep_impl<kGenthreadExBatchOps, true>();
    }

    // Fused-thread idle audit: drain captures and queue state under one QSBR rotation. A paused
    // LB stage delegates to the ordinary pass, which respects ExDrain. Interleaving is legal only
    // with an armed lane; pending persistence work keeps the caller active. Does not wait.
    /* TOMO_TOOL_FUNCTION fused_sweep_impl */
    template <uint32_t BatchOps, bool ConsumeTasks, bool IofusedPrivateQueue = false,
              bool InterleaveLocalReads = false>
    uint32_t /* TOMO_TOOL_BIND fused_sweep_impl */ fused_sweep_impl() {
#if TOMO_STRICT_BUILD
        order::ExecutionScope ord_pass_scope(self_->id(), nullptr);
        srv_->ord_poll(self_->id());
#endif
        seed_round_cost();
        ++exec1s_counters[self_->id()].owner_passes;
        if (lb_controller_armed_ && srv_->lb_dispatch_paused())
            return fused_pass_impl<BatchOps, ConsumeTasks, IofusedPrivateQueue>();
        // Borrows this thread/server until scope exit and seq_cst-publishes quiescence only
        // after nested drains have consumed every foreign capture; no Client lifetime is owned.
        if (read_local_enabled()) self_->require_read_local_quiescent();
        cached_now_ms_ = kClockPending;
        if (lb_rebind_pending_) read_local_rebind_owned_shards_after_lb();
        uint32_t did = sweep<BatchOps, ConsumeTasks, IofusedPrivateQueue, InterleaveLocalReads>();
        if (read_local_enabled()) {
            compact_round_tombstones();
            note_rl_drain_turn();
            pass_end_ns_ = 0;
        }
        if (ring_.completion_service_needed()) {
            did += ring_.serve_completions();
            pass_end_ns_ = 0;
        }
        return did;
    }

    void fused_snapshot_start(SnapshotManager* manager) { begin_snapshot(manager); }

    Ring& ring() { return ring_; }

private:
    friend class IoLoop;
    friend struct CoreConcurrencyTest;
    friend struct TxnChainTest;
    friend struct FusedDrainTest;
#ifdef TOMO_CORE_CONCURRENCY_TEST
    inline static void (*test_after_done_)(Client*) = nullptr;
    inline static void (*test_after_drain_ack_)() = nullptr;
    // Test seam between sampling the control stage and testing its first action.
    inline static bool test_live_epoch_ack_test_ = false;
    inline static void (*test_local_read_copied_)() = nullptr;
    inline static uint32_t test_local_get_reply_attempts_ = 0;
#endif

    bool read_local_enabled() const { return read_local_.impl != nullptr; }

    // The same without held reads. They are in nobody's way: whoever depends on one runs alone.
    bool owner_debt_pending() const {
        return srv_->boundary_dispatch_paused() ||
               (lb_controller_armed_ && srv_->lb_dispatch_paused()) ||
               snapshot_owner_state_ != SnapshotOwnerState::None || !stale_tasks_.empty() ||
               !stale_releases_.empty() || !multi_retries_.empty() || !atomic_deferred_.empty() ||
               !xshard_retries_.empty() || !ordered_deferred_.empty();
    }

    ReadLocalExImpl& read_local_impl() {
        if (!read_local_.impl) std::abort();
        return *read_local_.impl;
    }

    const ReadLocalExImpl& read_local_impl() const {
        if (!read_local_.impl) std::abort();
        return *read_local_.impl;
    }

    void read_local_rebind_owned_shards_after_lb() {
        {
            if (read_local_.impl) read_local_.impl->rebind_owned_shards(*self_);
        }
    }

    Ring& handoff_ring() { return ring_; }
    // Messages leave with the stage that wrote them. This ring enters the kernel at the end of an owner's
    // pass, so a stage that runs commands behind it, as a turn of long work does, calls this at its end. A
    // worker that sleeps would hear of its reply only when the next pass here is over.
    void announce() {
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ == 20) return;
#endif
        if (ring_.unsent()) ring_.submit_and_reap();
    }

    void read_local_clear_reply(Op& op) {
        op.clear_reply();  // bytes AND the reply code
        op.zc_ptr = nullptr;
        op.zc_len = 0;
        op.zc_shard = -1;
    }

    void compact_local_read_tombstones() {
        auto& state = read_local_impl();
        if (!state.lane_has_tombstones) return;
        uint32_t kept = 0;
        const uint32_t old_count = state.lane_count;
        for (uint32_t offset = 0; offset < old_count; offset++) {
            const uint32_t from = (state.lane_head + offset) & state.lane_mask;
            const ReadLocalExImpl::LaneEntry task = state.lane[from];
            // Test the full generation before touching its Op slot. The fused pass sweeps any
            // parser-created tombstone before WB's corpse-grace reaper can free its Client.
            if (!task.client || !task.client->rob().pending_read_local(task.op_id)) {
                if (!offset) self_->task_line().demotion = {};
                continue;
            }
            const uint32_t to = (state.lane_head + kept) & state.lane_mask;
            state.lane[to] = task;
            state.lane_fallbacks[to] = state.lane_fallbacks[from];
            kept++;
        }
        state.lane_count = kept;
        state.lane_tail = (state.lane_head + kept) & state.lane_mask;
        state.lane_has_tombstones = false;
    }

    bool demote_local_read_batch(Client* client, const uint64_t* probed,
                                 const ReadLocalFallbackReason* fallbacks, uint32_t probed_count,
                                 uint32_t& demoted) {
        auto& lane = read_local_impl();
        if (!lane.demote || !lane.demote_context) std::abort();
        return lane.demote(lane.demote_context, client, probed, fallbacks, probed_count, demoted);
    }

    // Value-only result of one local attempt. Reply bytes remain private in Op until the caller
    // commits a successful prefix; fallback carries no borrowed object/table pointer.
    struct PreparedLocalRead {
        ReadLocalFallbackReason fallback = ReadLocalFallbackReason::None;
        uint32_t keyspace_hits = 0;
        uint32_t keyspace_misses = 0;
    };

    static bool read_local_mget(const Op& op) {
        return op.spec && command_is_read_local_mget(*op.spec);
    }

    // A value that the owner would lend instead of copying (cmd_get, the MGET gather) is not copied
    // here either: the read goes to the owner. A copy costs time and holds reply memory outside the
    // memory limit for every unread reply; a loan holds the value once. The minimum is the
    // server's own zc-min, and zero, "nothing is lent", for a TLS connection as at the owner.
    bool owner_lends(const KvObj* object, uint8_t stable_flags) const {
        return lane_lend_min_ && object->read_local_str_value(stable_flags).n >= lane_lend_min_;
    }

    static void read_local_reply_string(Op& op, const KvObj* object, uint8_t stable_flags) {
        reply_bulk(op.sink(), object->read_local_str_value(stable_flags));
    }

    uint32_t read_local_task_demotion_demand(const Op& op) const {
        if (!op.read_local()) std::abort();
        return read_local_mget(op) ? op.argc() - 1 : 1;
    }

    void release_local_read_demotion_demand(const Op& op) {
        auto& lane = read_local_impl();
        const uint32_t demand = read_local_task_demotion_demand(op);
        if (demand > lane.lane_demotion_demand) std::abort();
        lane.lane_demotion_demand -= demand;
    }

    using CaptureCheck = FlatStore::ReadLocalCheck;
    using CaptureReason = ReadLocalFallbackReason;

    // A lane chunk accounts its successful prefix together. Standalone
    // and immediate captures publish their own receipt here.
    [[gnu::always_inline]] PreparedLocalRead accept_capture(Op& op, uint32_t hits, uint32_t misses,
                                                            bool prefix) {
        // A changed destination or policy invalidates the private report
        // before either a capture receipt or a prefix can count the reply.
        if (staging_ && staging_->staged &&
            (srv_->local_access_generation() != staging_->generation ||
             srv_->placement_transition_active()))
            return decline_capture(op, CaptureReason::ContextRoute);
        if (!prefix)
            ReadLocalCaptureStats::note(self_->read_local_capture_stats().accepted,
                                        op.reply.size() + op.direct_len);
        return {CaptureReason::None, hits, misses};
    }

    [[gnu::noinline]] PreparedLocalRead decline_capture(Op& op, CaptureReason reason) {
        ReadLocalCaptureStats::note(self_->read_local_capture_stats().declined(reason),
                                    op.reply.size() + op.direct_len);
        read_local_clear_reply(op);
        return {reason};
    }

    static CaptureReason capture_failure(CaptureCheck check, CaptureReason changed) {
        return check == CaptureCheck::Pending ? CaptureReason::AtomicPending : changed;
    }

    CaptureCheck validate_point(FlatStore& store, uint64_t hash,
                                const FlatStore::ReadLocalPrefetchCapture& capture) const {
        self_->require_read_local_capture();
        return store.read_local_validate(hash, capture.state, capture.epoch);
    }

    // What the reader reports for a lane-served read. Not the MaxmemoryPolicy enum: every policy that
    // keys on nothing a read changes collapses to None here. The owner takes a report only if its own
    // policy is still of the same kind.
    static constexpr uint8_t kForeignTouchNone = 0;
    static constexpr uint8_t kForeignTouchLru = 1;
    static constexpr uint8_t kForeignTouchLfu = 2;

    struct AccessPrefix {
        LocalAccessLog* log = nullptr;
        uint64_t first = 0, cursor = 0, generation = 0;
        uint32_t staged = 0;  // of the command that is being read now, not yet part of the prefix
        uint32_t untouched = 0;  // keys the same command read under CLIENT NO-TOUCH
        size_t limit = SIZE_MAX;
    };

    inline static thread_local AccessPrefix* staging_ = nullptr;

    void begin_access(AccessPrefix& p) {
        if (staging_) std::abort();
        p.staged = p.untouched = 0;
        staging_ = &p;
    }
    // Would the owner change anything that matters if it heard of this read? It publishes for which keys
    // it would not, by the date in their headers (UseSteps::silent); the reader has both in hand. LFU
    // counts every access.
    bool access_matters(const FlatStore& store, const KvObj* object) const {
        return !store.silent_use(object->read_local_flags() >> 3, cached_now_ms_);
    }
    // Contract: called with the object still protected by the reader's window, after the copy and
    // before the command is accepted. False means that the report is due but has no room; the
    // caller then leaves the read to the owner, who counts it himself.
    bool stage_access(const Op& op, const FlatStore& store, uint64_t hash, Slice key,
                      const KvObj* object) {
        // Capture-only unit probes have no publication context.
        auto* p = staging_;
        if (!p) return true;
        if (op.no_touch()) {  // leaves nothing to do for the owner, only a count
            ++p->untouched;
            return true;
        }
        if (!access_matters(store, object)) return true;
        return stage_due_access(*p, hash, key, object);
    }
    [[gnu::noinline]] bool stage_due_access(AccessPrefix& p, uint64_t hash, Slice key,
                                            const KvObj* object) {
        if (srv_->placement_transition_active()) return false;
        if (!p.log) {
            const auto cfg = srv_->live_config_snapshot(self_->id());
            if (cfg.maxmemory) p.limit = cfg.maxmemory / srv_->nthreads();
            p.generation = cfg.version;
            if (live_config_version_ != UINT64_MAX && live_config_version_ != p.generation)
                return false;
            auto* log = srv_->local_access_log(self_->id(), p.limit);
            if (!log) return false;
            p.log = log;
            p.first = p.cursor = p.log->committed.next.load(std::memory_order_relaxed);
        }
        const uint64_t index = p.cursor + p.staged;
        if (index - p.first >= kInboxSlots) return false;
        if (!p.log->reserve(index, key, p.limit)) {
            hurry_access(*p.log);
            return false;
        }
        auto& r = p.log->ring[index % kInboxSlots];
        r.hash = hash;
        r.shard = srv_->router().shard_of(hash);
        r.destination = srv_->worker_of_shard(r.shard);
        r.instant = cached_now_ms_;
        r.policy = foreign_touch_policy_;
        r.identity = reinterpret_cast<uintptr_t>(object);
        ++p.staged;
        return true;
    }
    void finish_access(AccessPrefix& p, const PreparedLocalRead& prepared) {
        if (staging_ != &p) std::abort();
        staging_ = nullptr;
        if (prepared.fallback == ReadLocalFallbackReason::None) {
            p.cursor += p.staged;
            if (p.untouched) srv_->climon_note_no_touch(p.untouched);
        }
    }
    // The log is full of reports that some owner has not taken yet. Only now does a sleeping owner
    // have to get up for them.
    [[gnu::noinline, gnu::cold]] void hurry_access(const LocalAccessLog& log) {
        for (uint32_t owner = 0; owner < srv_->nthreads(); ++owner)
            if (log.pending(owner)) (void)srv_->thread(owner).raise<Door::Owner>(*self_);
    }
    // Nobody is woken here. An owner takes the reports at the start of every pass and before every
    // command it runs, so before anything that looks at them: a choice of victims, OBJECT, a move
    // of the shard. An owner that sleeps does none of these.
    [[gnu::noinline]] void publish_access(const AccessPrefix& p) {
        for (auto i = p.first; i < p.cursor; ++i) {
            auto& r = p.log->ring[i % kInboxSlots];
            r.tag.store(LocalAccessLog::tag(i, r.destination), std::memory_order_release);
        }
        p.log->committed.next.store(p.cursor, std::memory_order_seq_cst);
    }

    // DEBUG ATOMIC-FANOUT-DEFER holds a local MGET after its command clock is pinned but before
    // any value load. This synchronous lane has no fragment to park, so the test stalls here.
    // Keys can then cross a wall-clock deadline while the pinned cut remains fixed, exposing a
    // torn expiry decision if per-key clocks are used. A per-pass thread-local flag gates this
    // cold helper; unarmed reads perform no debug atomic load (see LiveConfigSnapshot).
    __attribute__((noinline, cold)) void debug_fanout_stall_local() {
        Server::debug_stall_us(debug_fanout_defer_us_);
    }

    // One key sample per argument (including duplicates) keeps all widths
    // on the same protocol. No shard bitmap, fixed route limit or fallback
    // to shard-only validation. The stack covers one existing prefetch batch.
    struct LocalMgetWindow {
        struct Key {
            FlatStore* store;
            uint64_t hash, state, epoch;
        };
        Key batch[kReadLocalPrefetchKeys];
        Key* keys = batch;
        ReadLocalCaptureStats* charge = nullptr;
        size_t bytes = 0;

        LocalMgetWindow() = default;
        LocalMgetWindow(const LocalMgetWindow&) = delete;
        LocalMgetWindow& operator=(const LocalMgetWindow&) = delete;

        bool reserve(ExLoop& loop, uint32_t count) {
            if (count <= kReadLocalPrefetchKeys) return true;
            bytes = good_size(size_t(count) * sizeof(Key));
            if (!loop.read_local_impl().deferred.can_fit_capture(bytes)) return false;
            charge = &loop.self_->read_local_capture_stats();
            charge->live_bytes.store(bytes, std::memory_order_relaxed);
            void* allocation = alloc_raw(bytes);
            keys = allocation ? new (allocation) Key[count] : nullptr;
            if (!keys) return false;
            if (bytes > charge->peak_bytes.load(std::memory_order_relaxed))
                charge->peak_bytes.store(bytes, std::memory_order_relaxed);
            return true;
        }
        ~LocalMgetWindow() {
            if (charge) {
                free_sized(keys, bytes);
                charge->live_bytes.store(0, std::memory_order_relaxed);
            }
        }
    };

    CaptureReason local_mget_window_open(LocalMgetWindow& window, const Op& op,
                                         uint32_t count) const {
        for (uint32_t i = 0; i < count; ++i) {
            auto& k = window.keys[i];
            k.hash = FlatStore::hash_key(op.arg(i + 1));
            k.store = &srv_->shard(srv_->router().shard_of(k.hash)).store();
            self_->require_read_local_capture();
            const auto check = k.store->read_local_sample(k.hash, k.state, k.epoch);
            if (check != CaptureCheck::Safe)
                return capture_failure(check, CaptureReason::Generation);
        }
        std::atomic_signal_fence(std::memory_order_acq_rel);
        return CaptureReason::None;
    }

    CaptureReason local_mget_window_close(const LocalMgetWindow& window, uint32_t count) const {
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if (test_local_read_copied_) test_local_read_copied_();
#endif
        for (uint32_t i = 0; i < count; ++i) {
            const auto& k = window.keys[i];
            self_->require_read_local_capture();
            const auto check = k.store->read_local_validate(k.hash, k.state, k.epoch);
            if (check != CaptureCheck::Safe)
                return capture_failure(check, CaptureReason::Generation);
        }
        return CaptureReason::None;
    }

    // No store pointer escapes this scope. The command clock, both
    // collections and all private reply bytes belong to a single attempt.
    template <bool Prefix = false>
    PreparedLocalRead prepare_captured_local_mget(Op& op) {
        const uint32_t key_count = op.argc() - 1;
        if (!key_count) std::abort();
        const int64_t command_now_ms = cached_now_ms_;
        int64_t first_deadline = INT64_MAX;  // of the values in the reply
        if (__builtin_expect(debug_fanout_defer_us_ != 0, false)) debug_fanout_stall_local();
        read_local_clear_reply(op);
        LocalMgetWindow window;
        if (!window.reserve(*this, key_count))
            return decline_capture(op, CaptureReason::ContextRoute);
        const auto opened = local_mget_window_open(window, op, key_count);
        if (opened != CaptureReason::None) return decline_capture(op, opened);

        PreparedLocalRead prepared;
        reply_array_header(op.sink(), key_count);
        for (uint32_t first = 0; first < key_count;) {
            const uint32_t count = std::min(key_count - first, kReadLocalPrefetchKeys);
            ReadLocalCaptureBuffer<kReadLocalPrefetchKeys> captures;
            for (uint32_t offset = 0; offset < count; ++offset) {
                const auto& k = window.keys[first + offset];
                self_->require_read_local_capture();
                k.store->read_local_prefetch(k.hash);
            }
            for (uint32_t offset = 0; offset < count; ++offset) {
                const auto& k = window.keys[first + offset];
                self_->require_read_local_capture();
                captures.entries[offset] = k.store->read_local_capture_slot(
                    k.hash, op.arg(first + offset + 1), k.state, k.epoch);
            }
            for (uint32_t offset = 0; offset < count; ++offset) {
                const auto& capture = captures.entries[offset];
                if (capture.result == FlatStore::ReadLocalProbeResult::AtomicPending)
                    return decline_capture(op, CaptureReason::AtomicPending);
                if (capture.result == FlatStore::ReadLocalProbeResult::Churn)
                    return decline_capture(op, CaptureReason::SeqChurn);
                if (capture.result == FlatStore::ReadLocalProbeResult::Missing) {
                    reply_null(op.sink(), op.resp3());
                    prepared.keyspace_misses++;
                    continue;
                }
                const KvObj* object = capture.object;
                if (!capture.slot || !object) std::abort();
                const uint8_t flags = object->read_local_flags();
                if (static_cast<Type>(object->type) != Type::String)
                    return decline_capture(op, CaptureReason::Typed);
                if (flags & KvObjFlags::HasTtl) {
                    const int64_t deadline = object->read_local_expire_at_ms(flags);
                    if (deadline >= 0 && deadline < command_now_ms)
                        return decline_capture(op, CaptureReason::Expired);
                    if (deadline >= 0) first_deadline = std::min(first_deadline, deadline);
                }

                const Enc encoding = object->encoding();
                if (encoding == Enc::Int) {
                    char text[24];
                    const uint32_t length = i64_to_dec(text, object->read_local_int_value(flags));
                    reply_bulk(op.sink(), Slice(text, length));
                } else if (encoding == Enc::Raw || encoding == Enc::Extern) {
                    if (__builtin_expect(owner_lends(object, flags), false))
                        return decline_capture(op, CaptureReason::ContextRoute);
                    read_local_reply_string(op, object, flags);
                } else {
                    return decline_capture(op, CaptureReason::Typed);
                }
                if (__builtin_expect(maxmemory_enabled_, false) &&
                    !stage_access(op, *window.keys[first + offset].store,
                                  window.keys[first + offset].hash, op.arg(first + offset + 1),
                                  object))
                    return decline_capture(op, CaptureReason::ContextRoute);
                prepared.keyspace_hits++;
            }
            first += count;
        }

        const auto closed = local_mget_window_close(window, key_count);
        if (closed != CaptureReason::None) return decline_capture(op, closed);
        // A nil can be a key that lapsed, and was removed, after the command read its clock.
        // Then a value that has lapsed by now would show an earlier instant beside it.
        if (prepared.keyspace_misses && first_deadline != INT64_MAX &&
            now_realtime_ms() > first_deadline)
            return decline_capture(op, CaptureReason::Expired);
        return accept_capture(op, prepared.keyspace_hits, prepared.keyspace_misses, Prefix);
    }

// Contract: the local-read thread builds one private reply in the current QSBR rotation;
// it publishes no Done. A point read requires its home store and optionally one capture;
// MGET requires no capture and uses its own window. None means complete copied bytes with
// no retained FlatStore pointer. Failure clears bytes and returns an owner-demotion reason,
// never retries locally. The caller's ordered prefix commit preserves same-key dependencies.
// SmallBuf::grow does not check malloc's result; reply allocation failure is not handled.
// Caller-owned captures die before the rotation tick.
#include "read_local_hash.inc"

    template <bool Prefix = false>
    PreparedLocalRead prepare_local_read(
        Op& op, FlatStore* home, bool special,
        const FlatStore::ReadLocalPrefetchCapture* captured = nullptr) {
        if (special) {
            if (captured) std::abort();
            return prepare_captured_local_special<Prefix>(op);
        }
        FlatStore& store = *home;
        ReadLocalCaptureBuffer<1> local_capture;
        // A mixed GET/MGET chunk executes in program order. Its point reads capture here so a
        // later GET can never retain a version older than the preceding MGET returned.
        if (!captured) {
            self_->require_read_local_capture();
            store.read_local_prefetch(op.hash);
            local_capture.entries[0] = store.read_local_prefetch_capture(op.hash, op.key());
            captured = &local_capture.entries[0];
        }

        const FlatStore::ReadLocalProbeResult result = captured->result;
        const KvObj* object = captured->object;
        read_local_clear_reply(op);
        if (result == FlatStore::ReadLocalProbeResult::AtomicPending)
            return decline_capture(op, CaptureReason::AtomicPending);
        if (result == FlatStore::ReadLocalProbeResult::Missing) {
            if (read_local_keymiss_notify_armed())
                return decline_capture(op, CaptureReason::ContextKeymissNotify);
            reply_null(op.sink(), op.resp3());
            const auto check = validate_point(store, op.hash, *captured);
            if (check == CaptureCheck::Safe) return accept_capture(op, 0, 1, Prefix);
            return decline_capture(op, capture_failure(check, CaptureReason::SeqChurn));
        } else if (result != FlatStore::ReadLocalProbeResult::Churn) {
            if (!object) std::abort();
            // Keep the observed word's address as part of the snapshot, but consume only the
            // decoded immutable object. Loading through slot here would chase a newer version.
            if (!captured->slot) std::abort();
            const uint8_t flags = object->read_local_flags();
            if (static_cast<Type>(object->type) != Type::String)
                return decline_capture(op, CaptureReason::Typed);
            if (flags & KvObjFlags::HasTtl) {
                const int64_t deadline = object->read_local_expire_at_ms(flags);
                if (deadline >= 0 && deadline < cached_now_ms_) {  // Redis: now > at
                    return decline_capture(op, CaptureReason::Expired);
                }
            }

#ifdef TOMO_CORE_CONCURRENCY_TEST
            ++test_local_get_reply_attempts_;
#endif
            const Enc encoding = object->encoding();
            if (encoding == Enc::Int) {
                char text[24];
                const uint32_t length = i64_to_dec(text, object->read_local_int_value(flags));
                reply_bulk(op.sink(), Slice(text, length));
            } else if (encoding == Enc::Raw || encoding == Enc::Extern) {
                if (__builtin_expect(owner_lends(object, flags), false))
                    return decline_capture(op, CaptureReason::ContextRoute);
                read_local_reply_string(op, object, flags);
            } else {
                return decline_capture(op, CaptureReason::Typed);
            }

#ifdef TOMO_CORE_CONCURRENCY_TEST
            if (test_local_read_copied_) test_local_read_copied_();
#endif
            const auto check = validate_point(store, op.hash, *captured);
            if (check != CaptureCheck::Safe)
                return decline_capture(op, capture_failure(check, CaptureReason::SeqChurn));
            if (__builtin_expect(maxmemory_enabled_, false) &&
                !stage_access(op, store, op.hash, op.key(), object))
                return decline_capture(op, CaptureReason::ContextRoute);
            return accept_capture(op, 1, 0, Prefix);
        }
        return decline_capture(op, CaptureReason::SeqChurn);
    }

    // The slow log, the latency monitor and the latency histograms see a local read as they see one
    // that an owner ran, by the same rules (exec_batch_timed). A drain is a batch: two readings of
    // the clock for all of its GETs, whichever connections they came from, and one after each command
    // when it is alone, when it is an MGET or a hash read, while latency-tracking is on, or after a
    // batch whose average was over the bar.
    static uint64_t slow_bar(const SlowlogArm& arm) {
        return std::min(
            arm.slowlog_us >= 0 ? static_cast<uint64_t>(arm.slowlog_us) * 1000 : UINT64_MAX,
            arm.latency_ms ? static_cast<uint64_t>(arm.latency_ms) * 1000000 : UINT64_MAX);
    }
    // `count` reads began at `started` and are over. Returns the present.
    [[gnu::noinline]] uint64_t time_local_batch(uint32_t count, uint64_t started) {
        const uint64_t bar = slow_bar(slowlog_arm_), ended = now_ns();
        if (bar != UINT64_MAX && (ended - started) / count >= bar) {
            slowlog_state_.escalate_batches = kSlowlogEscalateBatches;
            slowlog_note_escalation();
        }
        return ended;
    }
    // Each read ended where the next one began. Contract: called before Done is published, while the
    // arguments and the client are still held. Returns where the next read begins.
    [[gnu::noinline]] uint64_t time_local_reads(Client& client, Op* const* ops, uint32_t count,
                                                const uint64_t* ends, uint64_t started) {
        const SlowlogArm& arm = slowlog_arm_;
        const uint64_t bar = slow_bar(arm);
        bool recorded = false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t taken = ends[i] - started;
            if (arm.latency_tracking || taken >= bar) {
                slowlog_recorder(self_->id(), client.id(), *ops[i], taken, cached_now_ms_, arm,
                                 true, started);
                recorded = true;
            }
            started = ends[i];
        }
        return recorded ? now_ns() : started;
    }

    // Charge the local gather by keys. A whole command can overrun its remaining
    // allowance once. The scheduler compacts tombstones around the complete
    // rotation so each gather need not scan the lane.
    uint32_t drain_local_reads_bounded(uint32_t op_budget) {
        {
            if (!read_local_enabled() || !op_budget) return 0;
            return drain_local_reads_bounded_impl(op_budget);
        }
    }

    // Require live ROB handles, a bound demotion callback, and a current QSBR rotation.
    // Captures are stack-only. Completed prefixes clear pending bits and credits
    // before releasing Done. Owner transfers use a separate budget in tasks.
    // Demotion refusal leaves the suffix queued. Tombstone removal does not release a Client and must precede writeback corpse reclamation.
    uint32_t drain_local_reads_bounded_impl(uint32_t op_budget) {
        // Phase 1: allocate stack scratch and establish bounded drain/yield accounting.
        auto& lane = read_local_impl();
        if (!lane.lane_count) return 0;
        pass_now_ms();  // a local-only turn can precede the first inbox batch
        // One record per chunk entry. Gather resolves the Op, its home store and its MGET class
        // exactly once; every later pass reads them from here instead of walking the ROB again.
        // Stack-local to this bounded drain: Op/store pointers and captures die before the
        // rotation's QSBR tick. Lane entries may persist across rotations; their Client
        // lifetime is protected by tombstone compaction before the WB corpse-grace reaper,
        // not by QSBR.
        struct LocalReadChunk {
            Op* ops[kReadLocalDrainChunkOps];
            FlatStore* stores[kReadLocalDrainChunkOps];  // null for an MGET (multi-store)
            uint64_t op_ids[kReadLocalDrainChunkOps];
            ReadLocalFallbackReason fallbacks[kReadLocalDrainChunkOps];
        } chunk;
        static_assert(kReadLocalDrainChunkOps <= 32, "special_mask is one 32-bit word");
        ReadLocalCaptureBuffer<kReadLocalDrainChunkOps> captures;
        ReadLocalStats& stats = self_->read_local_stats();
        uint32_t work = 0;
        uint32_t consumed = 0;
        auto discard_tombstone_heads = [&] {
            while (lane.lane_count) {
                const auto& head = lane.lane[lane.lane_head];
                if (head.client && head.client->rob().pending_read_local(head.op_id)) break;
                self_->task_line().demotion = {};
                lane.lane_head = (lane.lane_head + 1) & lane.lane_mask;
                lane.lane_count--;
            }
        };
        // A successful same-client chunk can commit immediately. The planner
        // transfers a failed read and its dependents in ROB order.
        discard_tombstone_heads();
        // One window for the reads of many connections: a chunk belongs to one connection and holds a
        // single read at pipeline depth 1. It closes before anything that needs a quiescent reader,
        // and once it has covered as many keys as one full chunk of point reads: an owner never waits
        // longer for its memory than one deep connection makes it wait anyway.
        ReadLocalWindow foreign_window(*self_, *srv_);
        uint32_t covered = 0;
        const bool timed = slowlog_armed_;
        const bool time_all = timed && (slowlog_arm_.latency_tracking ||
                                        slowlog_state_.escalate_batches || lane.lane_count == 1);
        if (timed && slowlog_state_.escalate_batches) slowlog_state_.escalate_batches--;
        uint64_t run_started = timed ? now_ns() : 0;
        uint32_t run_reads = 0;  // since run_started, not yet looked at
        while (lane.lane_count && consumed < op_budget) {
            const auto& head = lane.lane[lane.lane_head];
            Client* client = head.client;
            auto& rob = client->rob();
            uint32_t count = 0;
            uint32_t capacity = std::min<uint32_t>(kReadLocalDrainChunkOps, op_budget - consumed);
            // Phase 2: gather one same-client chunk without crossing a ROB generation.
            // Gather: one ROB frontier snapshot for the whole same-client run (see
            // Rob::pending_read_local(id, dispatch, flush)), and each entry's Op, home store and
            // Special class resolved here once. bit i of special_mask marks MGET or hash.
            const uint64_t dispatch = rob.dispatch_id();
            const uint64_t flush = rob.flush_id();
            uint32_t special_mask = 0;
            while (count < lane.lane_count && count < capacity) {
                const uint32_t index = (lane.lane_head + count) & lane.lane_mask;
                const auto& task = lane.lane[index];
                if (task.client != client || !rob.pending_read_local(task.op_id, dispatch, flush))
                    break;
                Op& op = rob.at(task.op_id);
                const bool special = command_is_read_local_special(*op.spec);
                // One gather of keys per reader window. A wider command
                // runs by itself and still gets one indivisible attempt.
                if (!kStrictBuild && special && read_local_mget(op)) {
                    const uint32_t extra = op.argc() - 2;
                    if (count && extra >= capacity - count) break;
                    capacity -= std::min(extra, capacity - 1);
                    consumed += extra;
                }
                if (!special && op.shard < 0) std::abort();
                chunk.ops[count] = &op;
                chunk.stores[count] = special ? nullptr : &srv_->shard(op.shard).store();
                chunk.op_ids[count] = task.op_id;
                chunk.fallbacks[count] = lane.lane_fallbacks[index];
                special_mask |= uint32_t{special} << count;
                count++;
            }
            if (!count) std::abort();
            consumed += count;
            lane_lend_min_ = client->is_tls() ? 0 : lend_min_;

            // Pure point chunks overlap prefetch, capture and execution as widely as possible. A mixed chunk captures and
            // consumes each command in program order below: MGET captures its own window, so
            // pre-capturing a following GET could otherwise let that later command regress.
            AccessPrefix accepted;
            const bool tracking = srv_->climon_armed() & Server::kClimonTracking;
            const uint64_t stamp = tracking ? tracking_clock_observe() : 0;
            const bool each_timed = timed && (time_all || special_mask);
            if (__builtin_expect(each_timed && run_reads, false)) {
                run_started = time_local_batch(run_reads, run_started);
                run_reads = 0;
            }
            foreign_window.open();
            const bool point_capture_batch = special_mask == 0;
            if (point_capture_batch) {
                // Prefetch the chunk's home slots, then capture decoded immutable objects
                // and prefetch their value bytes before reply construction.
                self_->require_read_local_capture();
                for (uint32_t i = 0; i < count; i++)
                    chunk.stores[i]->read_local_prefetch(chunk.ops[i]->hash);
                for (uint32_t i = 0; i < count; i++) {
                    const Op& op = *chunk.ops[i];
                    captures.entries[i] =
                        chunk.stores[i]->read_local_prefetch_capture(op.hash, op.key());
                }
            }

            // Phase 3: build private replies and find the first dependent/failing command.
            // The owner-map recheck is decided once per chunk: only this thread's parser and
            // demotion add owner slots, and neither runs inside a chunk, so an empty map stays
            // empty for every entry. Prefix keyspace counters accumulate only while no fallback
            // has been seen, which is exactly the prefix complete_local_prefix publishes.
            const bool owner_fence = rob.has_read_local_owner();
            uint32_t first_fallback = count;
            uint32_t prefix_keyspace_hits = 0;
            uint32_t prefix_keyspace_misses = 0;
            uint32_t prefix_mget_hits = 0, prefix_hash_hits = 0;
            uint64_t prefix_bytes = 0;
            uint32_t prefix_demand = 0;
            uint64_t prefix_bits = 0;
            uint64_t ends[kReadLocalDrainChunkOps];
            for (uint32_t i = 0; i < count; i++) {
                Op& op = *chunk.ops[i];
                const bool special = ((special_mask >> i) & 1u) != 0;
                if (owner_fence && chunk.fallbacks[i] == ReadLocalFallbackReason::None) {
                    // Recheck same-key predecessors that were demoted after parsing.
                    bool nonoverlap_owner = false;
                    bool broad_owner = false;
                    const bool owner_conflict = rob.read_local_owner_conflicts_before(
                        chunk.op_ids[i], [&](const Op& owner) {
                            const bool overlap_now = read_local_commands_overlap(op, owner);
                            if (overlap_now) {
                                broad_owner |= !read_local_owner_command_is_precise(owner);
                            } else {
                                nonoverlap_owner = true;
                            }
#ifdef TOMO_RLKEY_NC_DRAIN
                            return false;
#else
                            return overlap_now;
#endif
                        });
                    if (nonoverlap_owner && !owner_conflict)
                        srv_->rl_drain_counters(self_->id()).note_key_drain_admit();
                    if (owner_conflict) {
                        chunk.fallbacks[i] = broad_owner ? ReadLocalFallbackReason::ContextRoute
                                                         : ReadLocalFallbackReason::ContextOwnerKey;
                    }
                }
                if (chunk.fallbacks[i] == ReadLocalFallbackReason::None) {
                    PreparedLocalRead prepared;
                    // Owners count reads for the victim selection, which takes a memory limit.
                    const bool account = maxmemory_enabled_;
                    if (account) begin_access(accepted);
                    if (point_capture_batch) {
                        self_->require_read_local_capture();
                        prepared = prepare_local_read<true>(op, chunk.stores[i], false,
                                                            &captures.entries[i]);
                    } else {
                        self_->require_read_local_capture();
                        prepared = prepare_local_read<true>(op, chunk.stores[i], special);
                    }
                    if (account) finish_access(accepted, prepared);
                    chunk.fallbacks[i] = prepared.fallback;
                    if (first_fallback == count &&
                        prepared.fallback == ReadLocalFallbackReason::None) {
                        prefix_keyspace_hits += prepared.keyspace_hits;
                        prefix_keyspace_misses += prepared.keyspace_misses;
                        prefix_bytes += op.reply.size() + op.direct_len;
                        if (!special)
                            ++prefix_demand;
                        else if (read_local_mget(op)) {
                            ++prefix_mget_hits;
                            prefix_demand += op.argc() - 1;
                        } else {
                            ++prefix_hash_hits;
                            ++prefix_demand;
                        }
                        prefix_bits |= Rob<kRobWindow>::read_local_slot_bit(chunk.op_ids[i]);
                        if (each_timed) ends[i] = now_ns();
                    }
                }
                if (chunk.fallbacks[i] != ReadLocalFallbackReason::None) {
                    first_fallback = i;
                    break;  // A later command cannot commit in this prefix.
                }
            }

            // No pointer in captures is consumed beyond this point.
            if (first_fallback) {
                auto& receipt = self_->read_local_capture_stats().accepted;
                constexpr auto relaxed = std::memory_order_relaxed;
                receipt.commands.store(receipt.commands.load(relaxed) + first_fallback, relaxed);
                receipt.bytes.store(receipt.bytes.load(relaxed) + prefix_bytes, relaxed);
                if (prefix_hash_hits)
                    self_->read_local_hash_stats().hits.fetch_add(prefix_hash_hits, relaxed);
            }
            if (accepted.cursor != accepted.first) publish_access(accepted);
            if (tracking)
                for (uint32_t i = 0; i < first_fallback; ++i)
                    tracking_observe_local(*srv_, *chunk.ops[i], stamp);
            covered += prefix_keyspace_hits + prefix_keyspace_misses;
            if (first_fallback != count || covered >= kReadLocalDrainChunkOps) {
                foreign_window.close();
                covered = 0;
            }
            if (!each_timed)
                run_reads += first_fallback;
            else if (first_fallback)
                run_started =
                    time_local_reads(*client, chunk.ops, first_fallback, ends, run_started);

            // Completion is chunk-aggregated: one pending-mask clear, one demand release and one
            // add per statistic instead of six read-modify-writes per op; the prefix accumulators
            // above describe exactly the entries `completed` names. The pending bits are cleared
            // before any release Done publication. note_command and Done remain per operation.
            auto complete_local_prefix = [&](uint32_t completed) {
                if (!completed) return;
                rob.complete_pending_read_local_mask(prefix_bits);
                if (prefix_demand > lane.lane_demotion_demand) std::abort();
                lane.lane_demotion_demand -= prefix_demand;
                stats.hits += completed;
                stats.keyspace_hits += prefix_keyspace_hits;
                stats.keyspace_misses += prefix_keyspace_misses;
                stats.mget_local_hits += prefix_mget_hits;
                for (uint32_t i = 0; i < completed; i++) {
                    Op& op = *chunk.ops[i];
                    self_->note_command(op.spec->id);
                    op.state.store(OpState::Done, std::memory_order_release);
                }
                notify_sender(client);
                lane.lane_head = (lane.lane_head + completed) & lane.lane_mask;
                lane.lane_count -= completed;
                work += completed;
            };

            // Phase 4: publish the independent prefix and demote or retain the suffix.
            if (first_fallback != count) {
                // Commit the copied prefix first. If an MGET remains, the
                // whole suffix follows in order. Otherwise the planner can
                // leave nonoverlapping reads local.
                complete_local_prefix(first_fallback);
                for (uint32_t i = first_fallback; i < count; i++)
                    read_local_clear_reply(*chunk.ops[i]);
                lane.lane_fallbacks[lane.lane_head] = chunk.fallbacks[first_fallback];
                uint32_t demoted = 0;
                if (!demote_local_read_batch(client, chunk.op_ids + first_fallback,
                                             chunk.fallbacks + first_fallback, 1, demoted))
                    break;
                work += demoted;
                discard_tombstone_heads();
                if (each_timed)
                    run_started = now_ns();  // the failed attempt belongs to no local read
                continue;
            }

            complete_local_prefix(count);
            discard_tombstone_heads();
        }
        if (timed && run_reads) time_local_batch(run_reads, run_started);
        self_->sig().ops += work;
        return work;
    }

    uint32_t drain_local_reads() {
        if (!read_local_enabled()) return 0;
        compact_local_read_tombstones();
        const uint32_t work = drain_local_reads_bounded(UINT32_MAX);
        compact_local_read_tombstones();
        return work;
    }

    // Keep the off-path debt probe local even when GCC marks this edge unlikely.
    [[gnu::always_inline]] bool held_pending() const {
        auto* held = srv_->held_owner(self_->id());
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ == 4) return false;
#endif
        return held && held->size;
    }

    bool owner_quiesced() const {
#if TOMO_STRICT_BUILD
        if (strict_has_gated()) return false;
#endif
        if (held_pending() || self_->task_line().waves) return false;
        if (aof_manager_ && !aof_manager_->consumed(self_->id())) return false;
        if (long_yield_pending_ && !long_yield_pending_->empty()) return false;
        if (aof_manager_ && aof_manager_->completions_pending(self_->id())) return false;
        {
            if (read_local_enabled() &&
                (read_local_impl().lane_count != 0 || !read_local_impl().deferred.empty() ||
                 srv_->local_access_pending(self_->id())))
                return false;
        }
        if (snapshot_owner_state_ != SnapshotOwnerState::None || !self_->ex_inbound_quiesced() ||
            !stale_tasks_.empty() || !stale_releases_.empty() || !atomic_deferred_.empty() ||
            !multi_retries_.empty() || !xshard_retries_.empty() || !ordered_deferred_.empty() ||
            xshard_commit_pending_ || notify_keyless_pending_ ||
            !srv_->notify_retries(self_->id()).empty() || srv_->atomic_inflight(1) != 0 ||
            srv_->atomic_apply_inflight() != 0)
            return false;
        for (const auto& queue : snapshot_backlogs_)
            if (!queue.empty()) return false;
        for (Shard* shard : self_->shards()) {
            if (shard->notify_output_pending()) return false;
            if (aof_manager_ && aof_manager_->recording() && shard->store().aof().has_pending())
                return false;
        }
        return true;
    }

    uint32_t owner_control_tail() {
        // A stage may start after the loop's initial freeze sample. Finish EVERY
        // owner access before a control pass can acknowledge ExDrain: the coordinator
        // may transfer shards and rewrite this vector immediately after that store.
        uint32_t work = 0;
        work += spend_maintenance();
        if (const uint32_t control = lb_control_pass()) {
            work += control;
            pass_end_ns_ = 0;  // an acknowledgement or a wake followed the turn
        }
        return work;
    }

    // Included from ex_loop.h. The owner's half of a shard handoff (core/handoff.h).
    // Every method runs on this owner, at the IO tail, outside any owner pass.

    // Does anything parked here still name the shard? Every operation that could reach it has
    // finished by the time the giver asks, so what is left is ownerless: a WATCH to remove or a
    // borrow to give back. A shard whose held or suspended work is not done is never given away,
    // whoever waits for it.
    bool handoff_residue(int32_t sid) const {
        auto names = [&](const auto& tasks) {
            for (const Task& task : tasks)
                if (task_shard(task) == sid || xshard_task_names(task, sid)) return true;
            return false;
        };
        auto parked = [&](const MultiOwnerRetryNode* node) {
            for (; node; node = node->next)
                if (task_shard(node->task) == sid) return true;
            return false;
        };
        for (auto* line = multi_retries_.lines; line; line = line->next)
            if (line->shard == sid) return true;
        if (xshard_commit_pending_ || names(stale_tasks_) || names(atomic_deferred_) ||
            names(xshard_retries_) || names(ordered_deferred_) ||
            parked(multi_retries_.fast_head) || parked(multi_retries_.rotation_head) ||
            stale_releases_.names(sid))
            return true;
        for (const auto& backlog : snapshot_backlogs_)
            if (names(backlog)) return true;
        if (long_yield_pending_)
            for (const LongYieldPending& pending : *long_yield_pending_)
                if (task_shard(pending.task) == sid) return true;
        return handoff_held_work(sid);
    }
    bool handoff_held_work(int32_t sid) const {
        const auto* held = srv_->held_owner(self_->id());
        if (held)
            for (unsigned at = held->head; at != r7::kHeldNil; at = held->queue[at].next)
                if (task_shard(held->queue[at].task) == sid) return true;
        return false;
    }

    // Forwarded work for a shard that another worker owns. It is this worker's debt until it is
    // posted there, like the borrows and WATCHes of its own connections.
    bool handoff_forwards(int32_t sid) const {
        if (srv_->worker_of_shard(sid) == self_->id()) return false;  // the giver's own residue
        for (const Task& task : stale_tasks_)
            if (task_shard(task) == sid || xshard_task_names(task, sid)) return true;
        return stale_releases_.names(sid);
    }

    // Move out what the shard has produced: notices, log records and the reads that others
    // reported. False: the way is blocked, and the next pass tries again.
    bool handoff_effects(Shard& shard) {
        if (shard.notify_output_pending()) {
            notify_keyless_pending_ = true;
            return false;
        }
        AofProducer& log = shard.store().aof();
        if (aof_manager_ && aof_manager_->recording() && log.has_pending()) {
            AofOwnerContext context{self_->id(), &ring_, &self_->sig()};
            if (!log.flush(context) || log.has_pending()) return false;
        }
        if (read_local_enabled()) srv_->drain_local_access(self_->id());
        return true;
    }

    uint64_t handoff_retired_total() {
        return read_local_enabled() ? read_local_impl().deferred.retired_total() : 0;
    }
    uint32_t handoff_retired_waiting() {
        return read_local_enabled() ? read_local_impl().deferred.size() : 0;
    }
    // One batch per pass: a long backlog must not hold up the giver's other clients. The round has
    // waited for a position of its own in the same way, so the allowance knows what it takes.
    bool handoff_reclaimed(uint64_t position) {
        return !read_local_enabled() ||
               read_local_impl().deferred.reclaimed_through(position, rounds::width);
    }
    bool handoff_reclaim_ready() {
        return !read_local_enabled() || read_local_impl().deferred.reclaim_ready();
    }

    // This serves the shard's held chains first, inside its usual budget. -1 ends that.
    void handoff_prefer(int32_t sid) {
        if (auto* held = srv_->held_owner(self_->id())) held->held_first(sid);
    }

    // Owner-thread load-balancing barrier. Acknowledge only after every local lifetime is
    // quiescent, then tell the coordinator. On adoption,
    // bind notification pointers to this owner and force a state walk. Retirement sinks follow
    // the ownership edge and are checked before owner work; the caller must not touch shards
    // from this function's ExDrain acknowledgement until the stage ends. The first control
    // pass after that rebinds notification pointers.
    uint32_t lb_control_pass() {
        if (!lb_controller_armed_) return 0;
        if (srv_->lb_stage() != LbStage::ExDrain) {
            // Each owned shard's keyless-notify pointer must target this loop after migration.
            // Pointing at the previous owner strands expiry notifications because that owner's
            // drain no longer visits the shard. Rebind once on the first pass after adoption;
            // the forced drain below also observes events produced before this rebind.
            if (lb_rebind_pending_) {
                lb_rebind_pending_ = false;
                for (Shard* shard : self_->shards())
                    shard->bind_notify_pending(&notify_keyless_pending_);
                notify_keyless_pending_ = true;  // force one state-checked drain after adoption
            }
            return 0;
        }
        const auto observed = srv_->lb_observe_executor(self_->id());
        if (observed.stage != LbStage::ExDrain || observed.ack == observed.tag()) return 0;
        if (!owner_quiesced()) return 0;
        if (!srv_->lb_ack_observed(self_->id(), observed)) return 0;
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if (test_after_drain_ack_) test_after_drain_ack_();
#endif
        lb_rebind_pending_ = true;  // membership may change before the stage ends; rebind after
        srv_->thread(srv_->lb_coordinator()).knock(*self_, ring_);
        return 1;
    }

    template <bool OwnsShards = true>
    void refresh_live_config() {
        LiveConfigSnapshot snapshot;
        if (!srv_->live_config_snapshot_if_changed(self_->id(), live_config_version_, snapshot))
            return;
        const bool enabled = snapshot.maxmemory != 0;
        if constexpr (OwnsShards) {
            if (enabled) pass_now_ms();
            for (Shard* sh : self_->shards()) {
                if (enabled) sh->set_cached_now_ms(cached_now_ms_);
                sh->configure_maxmemory(enabled, srv_->memory_budget(), snapshot.policy,
                                        snapshot.samples);
                // CLIENT TRACKING and periodic SAVE need the same per-write observation points as
                // keyspace notifications, so they ride the shard mask as synthetic observer bits.
                // notify_record expands those observers over NOTIFY_ALL without adding those class
                // bits here: the operator's configured pub/sub classes therefore remain independent.
                // NOTIFY_NEW and NOTIFY_KEY_MISS stay outside the observer surface: `new` would count
                // or invalidate a mutation twice, and a key miss is not a value change.
                sh->set_notify_mask(snapshot.notify_events |
                                    (snapshot.tracking_armed ? NOTIFY_TRACKING : 0u) |
                                    (snapshot.save_armed ? NOTIFY_SAVE : 0u));
            }
        }
        maxmemory_enabled_ = enabled;
        // Objects that wait for their readers stay charged to their store under a limit, so the
        // store's lease bounds them. The queue only learns what its reusable blocks may keep:
        // nothing is bounded without a limit, and the maintenance turn samples the budget.
        if (read_local_enabled()) {
            if (!enabled) read_local_impl().deferred.set_spare_room(SIZE_MAX);
            lend_min_ = srv_->client_limits_snapshot(self_->id()).zc_min;
        }
        foreign_touch_policy_ = !enabled                                   ? kForeignTouchNone
                                : maxmemory_policy_is_lru(snapshot.policy) ? kForeignTouchLru
                                : maxmemory_policy_is_lfu(snapshot.policy) ? kForeignTouchLfu
                                                                           : kForeignTouchNone;
        slowlog_arm_.slowlog_us = snapshot.slowlog_log_slower_than;
        slowlog_arm_.latency_ms = snapshot.latency_monitor_threshold;
        slowlog_arm_.latency_tracking = snapshot.latency_tracking;
        latency_tracking_bind(snapshot.latency_tracking);
        timed_batch_ = snapshot.latency_tracking ? exec_batch_latency : exec_batch_timed<false>;
        slowlog_armed_ = slowlog_arm_.armed();
        debug_fanout_defer_us_ = snapshot.debug_fanout_defer_us;
        live_config_version_ = snapshot.version;
        script_cleanup_due = true;  // a script or library may have been removed
        if constexpr (OwnsShards) srv_->tracking_config_applied(self_->id(), snapshot.version);
    }

    // CONFIG SET maxmemory/-policy/-samples: called by this owner's own CONFIG fragment, after the
    // CONFIG's single publication (see cmd_config). refresh_live_config() alone would apply the new
    // limit only at this owner's next pass entry, and the barrier could reply +OK while this pass
    // still admitted, refused or evicted under the old one. Applies exactly the maxmemory part of
    // that refresh, from the latest committed copy, to every store this owner holds and to its
    // owner-local caches, so later fragments of any order converge on the last publication.
    // live_config_version_ is untouched: the next pass entry still performs its full refresh.
    [[gnu::cold, gnu::noinline]] void apply_memory_config() {
        if (read_local_enabled()) srv_->drain_local_access(self_->id());
        const LiveConfigSnapshot snapshot = srv_->live_config_snapshot(self_->id());
        const bool enabled = snapshot.maxmemory != 0;
        for (Shard* sh : self_->shards()) {
            if (enabled) sh->set_cached_now_ms(cached_now_ms_);
            sh->configure_maxmemory(enabled, srv_->memory_budget(), snapshot.policy,
                                    snapshot.samples);
        }
        maxmemory_enabled_ = enabled;
        foreign_touch_policy_ = !enabled                                   ? kForeignTouchNone
                                : maxmemory_policy_is_lru(snapshot.policy) ? kForeignTouchLru
                                : maxmemory_policy_is_lfu(snapshot.policy) ? kForeignTouchLfu
                                                                           : kForeignTouchNone;
    }

    // A store of this owner is `need` bytes short and the server's budget could not cover it
    // (OwnerMemoryHook::release). Everything else this owner holds without using it goes back to
    // the budget: the headroom and the garbage of its other stores, and with local readers the
    // objects that have passed them. True when something came back, so that the store asks again. Cold: it runs
    // only when the budget is empty, and once a turn for shortfalls that this could not cover.
    [[gnu::cold, gnu::noinline]] bool release_memory(const void* store, uint64_t need, bool wait) {
        auto& turn = memory_answers();
        if (read_local_enabled()) {
            auto& queue = read_local_impl().deferred;
            if (wait ? queue.drain_waiting() : queue.drain_ready()) {
                // Before anybody uses the room: MemoryLease::published.
                for (Shard* sh : self_->shards()) sh->store().memory_freed();
                return true;
            }
        }
        if (wait || need >= turn.short_by) return false;
        // The budget is empty. The others hear of it once: what they keep for reuse and what they
        // leave unused of their leases goes back.
        if (!std::exchange(turn.full_told, true)) turn.memory_wake = true;
        uint64_t returned = 0;
        for (Shard* sh : self_->shards()) {
            auto& other = sh->store();
            if (&other == store) continue;
            returned += other.lease_surrender();
            if (returned < need && other.reclaim_due() && other.reclaim_bytes(need - returned))
                returned += other.lease_surrender();
        }
        if (returned) srv_->memory_budget().give(returned);
        if (returned < need) turn.short_by = need;
        return returned != 0;
    }
    // What this owner found out about the server's memory since its last turn. A "no" holds until
    // the next turn, or until its own stores hold less data than then: refused writes at the limit
    // cost one look per turn, and a delete is noticed at once.
    rounds::Maintenance& memory_answers() {
        auto& turn = srv_->fused_drain_budget(self_->id()).sweep->maintenance;
        uint64_t data = 0;
        for (Shard* sh : self_->shards()) data += sh->store().object_bytes();
        if (data < std::exchange(turn.full_data, data))
            turn.full_write = turn.short_by = UINT64_MAX;
        return turn;
    }
    // May this write be lent room (OwnerMemoryHook::lend)?
    [[gnu::cold, gnu::noinline]] MemoryVerdict lend_memory(MemoryLease& lease, const MemoryAsk& ask,
                                                           MemoryVerdict most) {
        auto& turn = memory_answers();
        if (ask.more >= turn.full_write) return MemoryVerdict::Refuse;
        // Its own figures before its request: who sees the bytes that it asks for has to see as well
        // what its stores leave unused.
        for (Shard* sh : self_->shards()) sh->store().lease_published();
        const auto verdict = lease.lend(ask.need, ask.use, ask.more, most, [&] {
            MemoryLook look = srv_->memory_look(
                self_->id(), srv_->maxmemory_policy() != MaxmemoryPolicy::NoEviction);
            look.used -= std::min(look.used, ask.need);  // under the budget already
            look.evictable -= std::min(look.evictable, ask.keep);
            return look.judge(srv_->memory_budget().limit.load(std::memory_order_relaxed), ask.more,
                              ask.rest);
        });
        if (verdict == MemoryVerdict::Refuse)
            turn.full_write = ask.more;
        else if (verdict <= most)
            turn.memory_wake = true;
        return verdict;
    }
    // While this owner slept, others may have been lent what its stores held unused. It hears of
    // it in its first pass after that, before any command can use the room: the fence puts the end
    // of the sleep before this look at the budget, as the lender charges the budget before it
    // looks whether this owner sleeps.
    void note_sleep() { srv_->fused_drain_budget(self_->id()).sweep->maintenance.slept = true; }
    void hear_of_loans() {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        MemoryBudget& budget = srv_->memory_budget();
        if (__builtin_expect(!budget.debt(), true)) return;
        uint64_t returned = 0;
        for (Shard* sh : self_->shards()) sh->store().lease_hear(returned);
        if (returned) budget.give(returned);
    }
    // Other owners have to give back headroom or to evict at their next turn. A sleeping owner has
    // no turn, so wake them. At this owner's own turn, behind the pass that made the debt: then the
    // turn that they take sees all of it.
    [[gnu::cold, gnu::noinline]] void wake_for_memory() {
        auto& seen = srv_->fused_drain_budget(self_->id()).sweep->maintenance.memory_asks;
        seen += srv_->ask_for_memory(self_->id(), seen);
    }
    // Somebody has asked since this owner's last turn. Read before a sleep, behind the word that says
    // "asleep": who asked before that has not woken this owner.
    bool memory_turn_owed() const {
        return maxmemory_enabled_ &&
               srv_->memory_asks() !=
                   srv_->fused_drain_budget(self_->id()).sweep->maintenance.memory_asks;
    }
    // The memory budget at this owner's maintenance turn, once a turn and only under a limit
    // (docs/design/memory-and-eviction.md): each store settles its lease. What the stores give back goes to the
    // shared line in one update, and in none when nothing changed.
    struct MemoryDue {
        bool evict = false;
        bool spares = false;  // a store has more spare blocks to give back: no time to sleep
        bool scores = false;  // a store walks its keys for new scores
    };
    [[gnu::noinline]] MemoryDue settle_memory(rounds::Maintenance& state, const Shard* leaving) {
        MemoryBudget& budget = srv_->memory_budget();
        state.memory_asks = srv_->memory_asks();  // before the look at the budget
        MemoryTurn found;
        found.free = budget.free_bytes();
        found.full = budget.full.load(std::memory_order_relaxed);
        found.debt = budget.debt() != 0;
        found.evicts = srv_->maxmemory_policy() != MaxmemoryPolicy::NoEviction;
        state.full_write = state.short_by = UINT64_MAX;
        state.full_told &= found.full;
        // What the server uses, for a store that may have to pay for a debt: once a turn.
        std::optional<uint64_t> in_use;
        const auto server_uses = [&] {
            if (!in_use) {
                for (Shard* sh : self_->shards()) sh->store().lease_published();
                in_use = srv_->memory_look(self_->id(), true).used;
            }
            return *in_use;
        };
        MemoryDue due;
        // Spare blocks take part in what is free, not in what is used.
        const size_t room = found.full ? 0 : found.free / budget.holders;
        for (Shard* sh : self_->shards()) {
            auto& store = sh->store();
            if (sh == leaving || store.memory_at_rest(found, room)) continue;
            due.evict |= store.lease_settle(found, server_uses);
            due.scores |= store.score_walk_due();
            due.spares |= store.limit_spares(room);
        }
        if (found.returned) budget.give(found.returned);
        if (std::exchange(state.memory_wake, false) || found.passed_on) wake_for_memory();
        // The blocks kept for reuse may take what nobody needs, and give way at the limit.
        if (read_local_enabled()) read_local_impl().deferred.set_spare_room(budget.free_bytes());
        return due;
    }

    // Contract: this physical thread borrows the executor for one loop tenure and installs its
    // CONFIG maxmemory callback in TLS. Destruction restores the previous hook, including nested
    // scopes. The executor outlives the binding; no allocation or cross-thread publication occurs.
    class MemoryConfigBinding {
    public:
        explicit MemoryConfigBinding(ExLoop* loop)
            : previous_(owner_memory_config_hook), previous_memory_(owner_memory_hook) {
            owner_memory_config_hook = OwnerMemoryConfigHook{
                loop, [](void* owner) { static_cast<ExLoop*>(owner)->apply_memory_config(); }};
            owner_memory_hook = OwnerMemoryHook{
                loop,
                [](void* owner, const void* store, uint64_t need, bool wait) {
                    return static_cast<ExLoop*>(owner)->release_memory(store, need, wait);
                },
                [](void* owner, MemoryLease& lease, const MemoryAsk& ask, MemoryVerdict most) {
                    return static_cast<ExLoop*>(owner)->lend_memory(lease, ask, most);
                }};
        }
        ~MemoryConfigBinding() {
            owner_memory_config_hook = previous_;
            owner_memory_hook = previous_memory_;
        }
        MemoryConfigBinding(const MemoryConfigBinding&) = delete;
        MemoryConfigBinding& operator=(const MemoryConfigBinding&) = delete;

    private:
        OwnerMemoryConfigHook previous_;
        OwnerMemoryHook previous_memory_;
    };

    // The pending flag is a HINT, and a hint must never be the only looker: a shard whose binding
    // went stale (any ownership move a future path forgets to rebind) would strand its events
    // behind a flag it can no longer set. The busy path keeps the cheap flag gate; sweep() forces
    // the state walk, so stranded events survive at most until the owner's next idle pass.
    uint32_t drain_notify_keyless(LoopSignals& signals, bool force = false) {
        if (__builtin_expect(!notify_keyless_pending_, true) && !force) return 0;
        notify_keyless_pending_ = false;
        uint32_t work = 0;
        for (Shard* shard : self_->shards()) {
            work += notify_ex_pass_entry(*srv_, *shard, self_->id(), *self_, ring_, signals);
            notify_keyless_pending_ |= shard->notify_output_pending();
        }
        return work;
    }

    // Contract: idle owner-thread audit, called only while placement permits shard access.
    // Inspect inbox state without the notify mask, after older retry/forward/release work.
    // Drain helpers retire queue entries after callbacks, independently of the pop frontier.
    // Maintenance and forced notification walks provide liveness when a hint is absent.
    // Returns work/needed polling; retained commits or queues must keep the caller active.
    /* TOMO_TOOL_FUNCTION sweep */
    template <uint32_t BatchOps = kGenthreadExBatchOps, bool ConsumeTasks = true,
              bool IofusedPrivateQueue = false, bool InterleaveLocalReads = false>
    uint32_t /* TOMO_TOOL_BIND sweep */ sweep() {
        Server::ClientWorkScope client_work(*srv_, self_->id());
        if (read_local_enabled()) srv_->drain_local_access(self_->id());
        MaintenanceTurn turn(*this, true, false);
        uint32_t n = snapshot_control_pass<BatchOps, IofusedPrivateQueue>();
        n += service_stale_forwards<BatchOps, IofusedPrivateQueue>();
        n += drain_releases(true);
        if (__builtin_expect(notify_retries_pending(), false)) n += service_notify_retries();
        if (!snapshot_blocks_tasks()) {
            {
                LastLook last;
                n += service_multi_retries<IofusedPrivateQueue>(true);
                n += service_atomic_deferred<IofusedPrivateQueue>(true);
            }
            n += service_xshard_retries<IofusedPrivateQueue>();
            if (xshard_retries_.empty())
                n += service_ordered_deferred<BatchOps, IofusedPrivateQueue>();
            if constexpr (ConsumeTasks)
                if (xshard_retries_.empty() && ordered_deferred_.empty()) {
                    if (intake_clear()) {
                        n += drain_tasks<BatchOps, IofusedPrivateQueue>(true);
                    } else if (!storage_holds_intake()) {
                        n += snapshot_owner_state_ == SnapshotOwnerState::None
                                 ? drain_tasks<BatchOps, IofusedPrivateQueue>(true)
                                 : drain_snapshot_round<IofusedPrivateQueue>(true);
                    }
                }
        }
        flush_xshard_commits();
        n += spend_maintenance(false, ConsumeTasks);
        if (const uint32_t flushed = aof_flush_pass()) {
            n += flushed;
            pass_end_ns_ = 0;  // the log was written after the turn
        }
        // Normally flush_xshard_commits empties the queue synchronously. The DEBUG hold can
        // retain it across passes; both split and fused idle paths consult this sweep before
        // parking, so keep polling until the control connection releases the latch.
        if (__builtin_expect(xshard_commit_pending_, false)) n++;
        // A deferred group may have installed the first blind record after the retry
        // pass. It may also have decided. Group anchors are normally swept on a budget:
        // close decided ones here so a head never needs the maintenance timer. The
        // remote decision and StepSleep fence each other. Neither look visits waiters.
        if (!n && multi_retries_.lines && !snapshot_blocks_tasks()) {
            for (auto* line = multi_retries_.lines; line; line = line->next) {
                if (srv_->worker_of_shard(line->shard) != self_->id()) return 1;
                auto& shard = srv_->shard(line->shard);
                // Closing an anchor can unlink this line. Return before reading next.
                if (shard.store().atomic_may_have_blind_records() || xshard_close_decided(shard))
                    return 1;
            }
        }
        return n;
    }
    bool aof_unposted() {
        for (Shard* shard : self_->shards())
            if (shard->store().aof().has_pending()) return true;
        return false;
    }
    // Nothing stands between this owner and its inbox: no capture is under way, and the log has
    // room. One compare, as when the capture state was asked alone.
    [[gnu::always_inline]] bool intake_clear() const {
        static_assert(static_cast<uint8_t>(SnapshotOwnerState::None) == 0);
        return intake_gate_ == 0;
    }
    // A storage stream has no room for what this owner's commands would stage: storage_io.h, rule 3. But
    // as far as the last part of a group in its inbox it goes on (rule 4).
    bool storage_holds_intake() const {
        return storage_holds_ && !(srv_->atomic_apply_inflight() && self_->inbound_part());
    }
    // Nobody rings when a hold for the pace of the log ends because its writer is away (staged_for_long).
    bool held_by_log() const { return storage_holds_ & kLogHolds; }
    void set_storage_holds(uint8_t holds) {
        const bool before = std::exchange(storage_holds_, holds);
        if (before != bool(holds) && aof_manager_ && aof_manager_->count_holder(holds))
            srv_->atomic_credit_doorbell(self_->id(), &ring_);
    }
    // The owner's part of rules 2 and 3, for either stream. Frames have stayed behind (`left`), or
    // not. True: come back for them. False: the writer wakes this thread, or nothing is left.
    bool storage_room(uint8_t stream, bool left, storage::Room room) {
        const bool hold = (left && room.hold) || room.late;
        set_storage_holds(hold ? storage_holds_ | stream : storage_holds_ & ~stream);
        return left && !room.owed;
    }

    // Without a log this is one test at every call: the pass itself stays out of line.
    [[gnu::always_inline]] uint32_t aof_flush_pass() {
        if (__builtin_expect(aof_manager_ == nullptr, true)) return 0;
        return aof_flush_logged();
    }
    // The writer is behind, or groups have become ready across shards. Room goes to the oldest frame.
    // In the order of the shards the last ones would wait for as long as the first ones log.
    [[gnu::noinline]] uint32_t aof_post_oldest(AofOwnerContext& context) {
        const auto& shards = self_->shards();
        // Among frames ready in the same pass, post groups by ticket. Only the
        // head of each line is eligible. A previous refusal goes before a new batch.
#if TOMO_STRICT_BUILD
        constexpr uint64_t pass = 0;
#else
        const uint64_t pass = now_ns();
#endif
        for (Shard* shard : shards) shard->store().aof().line_up(pass);
#if !TOMO_STRICT_BUILD
        // A ticket is in a decision shared with the other owners. Read it only
        // once when its frame reaches the front, even if other frames go first.
        struct Head {
            AofProducer* log;
            uint64_t since, ticket;
            bool operator<(const Head& other) const {
                return since != other.since ? since < other.since : ticket < other.ticket;
            }
        };
        std::vector<Head> heads;
        try {
            heads.reserve(shards.size());
        } catch (const std::bad_alloc&) {
            // The scan below needs no memory.
        }
        if (heads.capacity() >= shards.size()) {
            for (Shard* shard : shards) {
                AofProducer& log = shard->store().aof();
                if (const uint64_t since = log.waiting_since())
                    heads.push_back({&log, since, log.waiting_ticket()});
            }
            uint32_t posted = 0;
            while (!heads.empty()) {
                Head& head = *std::min_element(heads.begin(), heads.end());
                if (!head.log->post_front(context)) break;
                ++posted;
                head.since = head.log->waiting_since();
                if (head.since)
                    head.ticket = head.log->waiting_ticket();
                else {
                    head = heads.back();
                    heads.pop_back();
                }
            }
            return posted;
        }
#endif
        for (uint32_t posted = 0;; ++posted) {
            AofProducer* oldest = nullptr;
            uint64_t since = UINT64_MAX;
            for (Shard* shard : shards) {
                AofProducer& producer = shard->store().aof();
                if (const uint64_t at = producer.waiting_since(); at && at < since) {
                    since = at;
                    oldest = &producer;
                }
            }
            if (!oldest || !oldest->post_front(context)) return posted;
        }
    }
    [[gnu::noinline]] uint32_t aof_flush_logged() {
        aof_manager_->debug_ack_window(self_->id(), ring_);
        AofOwnerContext context{self_->id(), &ring_, &self_->sig()};
        const uint64_t posted = aof_manager_->posted_place(self_->id());
        uint32_t work = 0;
        bool all_posted = true, left = false;
        uint64_t line = 0;  // since when the oldest refused frame waits
        bool behind = aof_lines_wait_;
        if (__builtin_expect(behind, false)) work += aof_post_oldest(context);
        for (Shard* shard : self_->shards()) {
            AofProducer& producer = shard->store().aof();
            if (!producer.has_pending()) continue;
#if !TOMO_STRICT_BUILD
            if (!behind && !left && producer.has_window()) {
                work += aof_post_oldest(context);
                behind = true;
            }
#endif
            // A full channel is retryable. Retain completion ownership until *all* records
            // have posted, including plain records staged behind an undecided atomic group.
            const bool flushed = behind ? !producer.waiting_since() : producer.flush(context);
            all_posted &= flushed && !producer.has_pending();
            if (flushed) {
                work++;
                continue;
            }
            left = true;
            if (const uint64_t since = producer.waiting_since())
                line = line ? std::min(line, since) : since;
        }
        aof_lines_wait_ = line != 0;
        // Frames that wait for a decision, and not for room, are looked at again in the next pass.
        if (__builtin_expect(left || (storage_holds_ & kLogHolds) ||
                                 aof_manager_->may_be_late(self_->id(), posted),
                             false) &&
            storage_room(kLogHolds, left,
                         aof_manager_->room_wait(self_->id(), line, !all_posted)) &&
            aof_manager_->recording())
            work++;
        work += aof_manager_->finish_completions(
            self_->id(), all_posted, this,
            [](void* p, Client* client) { static_cast<ExLoop*>(p)->notify_sender(client); });
        return work;
    }

    // A producer can post until the gather takes its last task. Each batch samples after
    // that point and lends its time to the rest of the pass. On an empty pass maintenance
    // takes the sample. Work that needs time before the gather (e.g. a timeout front or a
    // retry) can sample first, but its time can never serve a later batch.
    static constexpr int64_t kClockPending = INT64_MIN;
    [[gnu::always_inline]] void refresh_command_clock() {
        cached_now_ms_ = CommandClock::enter(CommandClock::now());
    }
    int64_t pass_now_ms() {
        if (cached_now_ms_ == kClockPending) refresh_command_clock();
        return cached_now_ms_;
    }

    uint32_t atomic_cleanup_cycle(uint32_t budget, uint32_t* left = nullptr) {
        auto& shards = self_->shards();
        if (shards.empty() || !budget) return 0;
        // Preserve the cutoff-before-floor handshake once for this owner pass, then reuse the exact
        // pair for every owned shard. A stale-low floor is safe; reversing these loads is not.
        uint64_t cleanup_cutoff = 0, floor = 0;
        bool sampled = false;
        uint32_t work = 0;
        const Shard* const leaving = srv_->handoff_frozen(self_->id());
        for (size_t visited = 0; visited < shards.size(); visited++) {
            if (atomic_cleanup_cursor_ >= shards.size()) atomic_cleanup_cursor_ = 0;
            Shard* shard = shards[atomic_cleanup_cursor_++];
            if (!shard->store().atomic_has_records() || shard == leaving) continue;
            // No atomic records means no floor consumer. Avoid the all-thread
            // publication scan on ordinary GET/SET idle passes. Shard ownership
            // is fixed for this scope; the cutoff-before-floor order is unchanged.
            if (!sampled) {
#if !TOMO_STRICT_BUILD
                look_after_commits();
#endif
                cleanup_cutoff = srv_->atomic_snapshot();
                floor = srv_->owner_cleanup_floor(self_->id(), cleanup_cutoff);
                sampled = true;
            }
#if TOMO_STRICT_BUILD
            shard->strict_cleanup_now_ms(cached_now_ms_);
#else
            shard->set_cached_now_ms(cached_now_ms_);
#endif
            const uint32_t swept =
                xshard_cleanup_shard_at(*shard, floor, cleanup_cutoff, budget, &budget);
            // What the sweep freed or undid are bytes and keys that INFO, DBSIZE and the memory
            // limit read from the shard's published numbers. The next batch publishes them with
            // its own shards; when no batch comes, the turn does (spend_maintenance).
            if (swept) note_moved(shard->id());
            work += swept;
            if (!budget) break;
        }
        if (left) *left = budget;
        return work;
    }

    uint32_t drain_releases(bool unmasked = false) {
        auto take = [&](const BorrowRelease& r) {
            // The IO producer can have sampled the source just before the bucket ownership edge.
            // Recheck before the first FlatStore touch and forward the stale release intact.
            if (forward_stale_release(r)) return;
            srv_->shard(r.shard).store().unborrow(r.ptr);
        };
        return unmasked ? self_->drain_releases_unmasked(take) : self_->drain_releases(take);
    }

    // The gathered array is live through dispatch. Only its actual spans may
    // train this unit. Forced admissions, recursive service, and discarded R7
    // members do not name that array. A stack binding preserves nested calls.
    struct RoundUnit {
        inline static thread_local RoundUnit* active = nullptr;
        RoundUnit* outer = active;
        const Task* tasks;
        uint32_t length;
        const Task* copied = nullptr;
        FusedDrainBudget::Service service{};
        RoundUnit(const Task* batch, uint32_t n) : tasks(batch), length(n) {
            service.accounted = true;
            active = this;
        }
        ~RoundUnit() { active = outer; }
        bool contains(const Task* task) const {
            return task == copied || uintptr_t(task) - uintptr_t(tasks) < length * sizeof(Task);
        }
    };

    [[gnu::always_inline]] static bool owner_late(const Op& op, const cost::Table* table) {
        return !op.spec || cost::mandatory(*op.spec) || !table || table->late(cost::shape(op));
    }
    // Long enough that finished replies should not wait for it (History::brief).
    [[gnu::always_inline]] bool owner_long(const Op& op) const {
        auto* costs = srv_->reorder_learning();
        return !op.spec || (cost::mandatory(*op.spec) && !cost::unit(*op.spec)) || !costs ||
               !costs->workers[self_->id()].table.brief(cost::shape(op));
    }
    [[gnu::always_inline]] bool owner_late(const Op& op) const {
        auto* costs = srv_->reorder_learning();
        return owner_late(op, costs ? &costs->workers[self_->id()].table : nullptr);
    }

    // The driver charges the entire visit. For c, bracket actual execution
    // spans only, including ordinary held service outside the inbox. Close
    // before forced work or a nested pass. Never charge residence to a member.
    enum class Exclusion : uint8_t { None, Forced, Storage };
    inline static thread_local Exclusion cost_exclusion_ = Exclusion::None;
    struct ForcedService {
        Exclusion saved = cost_exclusion_;
        explicit ForcedService(Exclusion reason) { cost_exclusion_ = std::max(saved, reason); }
        ~ForcedService() { cost_exclusion_ = saved; }
    };
    struct CostBatch;
    inline static thread_local CostBatch* cost_batch_ = nullptr;
    // The drain's reading of the clock at the start of the unit it is about to run, while nothing
    // has run since (RoundHooks::unit_start). The batch of that unit takes it for its own start.
    inline static thread_local uint64_t unit_start_ns_ = 0;
    struct CostBatch {
        ExLoop& loop;
        CostBatch* outer;
        uint32_t width, eligible = 0;
        uint64_t start = 0;
        FusedDrainBudget::Service* report = nullptr;
        // A reading made just before the first command of this batch: by the drain for the start
        // of its unit, or by the slow log for its own start. The first span begins there and
        // reads no clock of its own. Whatever runs before that span voids the offer.
        uint64_t offer = 0;
        bool lent = false;  // the open span began at an offered reading
        // A nested pass adjusts the batch clock and any separate member
        // clock. Most members have no clock. Keep their account private to
        // execute instead of publishing a pointer to the whole object.
        bool running = false;
        uint64_t* member_start = nullptr;
        uint64_t paused = 0;
        explicit CostBatch(ExLoop& executor, uint32_t n, const Task* tasks = nullptr)
            : loop(executor), outer(cost_batch_), width(n) {
            // A recursive dispatch may interrupt a member before it stages
            // Done. Exclude the nested interval from both shared endpoints.
            if (outer && outer->running)
                paused = now_ns();
            else if (outer)
                outer->flush();
            auto* unit = RoundUnit::active;
            if (tasks && unit && unit->contains(tasks)) report = &unit->service;
            // Whatever a batch before this one left as the end of the unit is not its end any more.
            if (unit) unit->service.end = 0;
            cost_batch_ = this;
        }
        ~CostBatch() {
            if (eligible) close(now_ns());
            cost_batch_ = outer;
            if (paused) {
                const auto gap = now_ns() - paused;
                outer->start += gap;
                if (outer->member_start) *outer->member_start += gap;
            }
        }
        [[gnu::always_inline]] void begin() {
            lent = offer != 0;
            start = lent ? std::exchange(offer, 0) : now_ns();
        }
        void flush() {
            offer = 0;
            if (eligible) finish(now_ns());
        }
        // The last command of the batch is done, and `end` was read after it. That closes the
        // open span, and it is the end of the unit for the drain that gathered the batch.
        void close(uint64_t end) {
            if (eligible) finish(end);
            if (report) report->end = end;
        }
        void finish(uint64_t end) {
            if (end < start) std::abort();
            auto& sweep = *loop.srv_->fused_drain_budget(loop.self_->id()).sweep;
            // Count only the actual span. Standalone held work trains here
            // too, without being attributed to the gather that admitted it.
            sweep.service_clocks = rounds::add<uint64_t>(sweep.service_clocks, lent ? 1 : 2);
            sweep.service_ns = rounds::add(sweep.service_ns, end - start);
            if (report) {
                report->count += eligible;
                report->ns = rounds::add(report->ns, end - start);
            }
            auto& clock = sweep.cost;
            if (!sweep.active && !servicing_slices_) clock.begin();
            if (clock.complete(eligible, end - start)) clock.refresh(round_probe().sample(clock));
            if (!sweep.active && !servicing_slices_) clock.finish();
            eligible = 0;
        }
    };
    static void cost_gap() {
        if (cost_batch_) cost_batch_->flush();
        // Forced or special work follows: a start of the unit that was read before it is void, and
        // so is an end.
        unit_start_ns_ = 0;
        if (auto* unit = RoundUnit::active) unit->service.end = 0;
    }
    // Where the batch at hand starts for the slow log: at the reading that its cost batch was
    // offered, or at one made here, which is then offered to the cost batch. Only before the
    // first command of the batch.
    [[gnu::always_inline]] static uint64_t shared_start() {
        auto* batch = cost_batch_;
        if (batch && batch->offer) return batch->offer;
        const uint64_t ns = now_ns();
        if (batch && !batch->eligible && !batch->running) batch->offer = ns;
        return ns;
    }

    [[gnu::noinline]] void complete_sample(const cost::Ticket& ticket) {
        auto* costs = srv_->reorder_learning();
        auto& clock = srv_->fused_drain_budget(self_->id()).sweep->cost;
        // No Op or Client may be consulted beyond the Done edge.
        bool promoted = false;
        promoted = costs->complete(self_->id(), ticket, clock.reference);
        if (promoted) {
            // There may already be younger work predicted early in a held
            // group. Publish an edge even if this was the last owner task.
            auto transition = wb_slow_scope(true);
        }
    }

    // Batches tell what an ordinary command costs here. Transactions and scripts run outside of
    // them, and a worker that has nothing else to do would keep the price from its start.
    [[gnu::noinline]] void price_unit(uint64_t ns) {
        auto& sweep = *srv_->fused_drain_budget(self_->id()).sweep;
        auto& clock = sweep.cost;
        const bool outside = !sweep.active && !servicing_slices_;
        if (outside) clock.begin();
        if (clock.complete(1, ns)) clock.refresh(round_probe().sample(clock));
        if (outside) clock.finish();
    }

    struct MemberSample {
        ExLoop* loop = nullptr;
        cost::Ticket ticket;
        CostBatch* batch = nullptr;
        pull::Member account;
        slices::Measurement* slice = nullptr;
        uint64_t slice_start = 0;
        void measure(slices::Measurement& out) {
            slice = &out;
            slice_start = account.start ? account.start : now_ns();
            auto& clock = loop->srv_->fused_drain_budget(loop->self_->id()).sweep->cost;
            slice_measures(clock);
        }
        using Draw = pull::Member::Draw;
        MemberSample() = default;
        [[gnu::always_inline]] MemberSample(ExLoop* owner, cost::Ticket value, bool ordinary,
                                            uint32_t sid, Draw draw, uint64_t start = 0)
            : loop(owner),
              ticket(value),
              batch(ordinary ? cost_batch_ : nullptr),
              account(sid, nullptr, draw, start) {
            // A ticket beside the draw: the account took no clock.
            if (ticket && !account.start) account.start = start ? start : now_ns();
            if (batch) {
                batch->running = true;
                if (account.start) batch->member_start = &account.start;
            }
        }
        [[gnu::always_inline]] void leave() {
            batch->running = false;
            if (account.start) batch->member_start = nullptr;
        }
        void charge() {
            const auto end = now_ns();
            if (end < account.start) std::abort();
            if (slice) {
                slice->finish(slice_start, end);
                slice = nullptr;
            }
            ticket.add(end - account.start);
            account.finish(end);
            if (batch && batch->width == 1) batch->close(end);
        }
        [[gnu::noinline]] void finish_ticket() {
            charge();
            loop->complete_sample(ticket);
            if (ticket.unit) loop->price_unit(ticket.elapsed);
        }
        [[gnu::always_inline]] ~MemberSample() {
            // Do not credit a member until its terminal path has staged the
            // completion. An interruption can then close a preceding prefix.
            if (batch) {
                leave();
                ++batch->eligible;
            }
            if (ticket) [[unlikely]]
                finish_ticket();
            else if (slice)
                slice->finish(slice_start, now_ns());
        }
        void interrupt() {
            if (batch) {
                leave();
                batch->flush();
                batch = nullptr;
            }
        }
        void censor() {
            account.censor();
            interrupt();
            if (ticket) {
                loop->srv_->reorder_learning()->workers[loop->self_->id()].censor();
                ticket = {};
            }
        }
        // A fragment waits for the others of its transaction. The balancer's account does not
        // follow it there; its history gets the sum of the steps.
        void wait(cost::Ticket& pending) {
            account.censor();
            interrupt();
            if (!ticket) return;
            ticket.add(now_ns() - account.start);
            ticket.shard = -1;
            pending = std::exchange(ticket, {});
        }
        void resume(cost::Ticket& pending) {
            if (!pending) return;
            ticket = std::exchange(pending, {});
            if (!account.start) account.start = now_ns();
        }
        void suspend(cost::Ticket& pending) {
            interrupt();
            if (ticket) {
                charge();
                pending = ticket;
                ticket = {};
            }
        }
    };
    // What a shard and its store hear before a task runs there: the time, and whose task it is. A command that
    // runs on several shards in one visit (run_others) tells it to each, or the command before stays in force there.
    [[gnu::always_inline]] void announce_task(Shard& sh, const Op& op, bool moves) {
        sh.set_cached_now_ms(cached_now_ms_);
        if (moves) note_moved(static_cast<uint32_t>(sh.id()));
        // CLIENT NO-TOUCH, and whether memory can refuse the command. maxmemory_enabled_ is this loop's own
        // per-pass value, so with the default (maxmemory off) this is one predicted-not-taken test on a
        // register -- and the read path in FlatStore never loads the byte at all, because its && short-circuits.
        if (__builtin_expect(maxmemory_enabled_, false)) {
            const bool no_touch = op.no_touch();
            sh.store().set_task(no_touch, op.spec->flags & CmdFlags::NeverOom);
            if (no_touch) srv_->climon_note_no_touch();
        }
    }
    // The parts of a unit that have not been started yet (execute_unit).
    struct Parts {
        uint16_t shards[kMaxShards];
        uint32_t at = 0, n = 0;
        bool moved;  // some of these shards have another owner by now
        bool next(Task& part) {
            if (at == n) return false;
            part.shard = static_cast<int16_t>(shards[at++]);
            return true;
        }
        // The time of a unit is charged to one shard, `own` or one of these. Each of them can be it, so
        // in sum every shard gets its share. `number` differs from unit to unit.
        int32_t charged(int32_t own, uint64_t number) const {
            const uint32_t left = n - at;
            const auto pick = static_cast<uint32_t>((mix64(number) >> 32) * (left + 1) >> 32);
            return pick < left ? shards[at + pick] : own;
        }
    };
    // Specialize the forced and ordinary paths at the dispatch site. The random draw
    // and sample completion already have their own out-of-line bodies.
    [[gnu::always_inline]] MemberSample sample_dispatch(const Task& task, const Op& op,
                                                        bool forced = false,
                                                        const Parts* others = nullptr) {
        auto* costs = srv_->reorder_learning();
        using Draw = pull::Member::Draw;
        if (!costs || !op.spec) {
            cost_gap();
            return {};
        }
        int32_t shard = task.shard < 0 ? op.shard : task.shard;
        if (task.cost_resumed()) {
            cost_gap();
            return {this, {}, false, uint32_t(shard), Draw::Resume};
        }
        // Mark the consumed private copy before any retry can copy it. Plain
        // point commands have no post-start retry or suspension through Task.
        if (task.scatter || forced) task.mark_cost_started();
        auto& worker = costs->workers[self_->id()];
        if (others) shard = others->charged(shard, worker.starts);
        auto& clock = srv_->fused_drain_budget(self_->id()).sweep->cost;
        if (__builtin_expect(!clock.tick, false)) seed_round_cost();
        auto* batch = cost_batch_;
        const bool eligible = batch && !forced && cost_exclusion_ == Exclusion::None &&
                              !cost::mandatory(*op.spec) &&
                              snapshot_owner_state_ == SnapshotOwnerState::None;
        // Only a scatter that can still be censored needs to close its
        // predecessor. Ordinary fragments share the same service endpoints
        // as points. Each still gets its own draw and any selected clocks.
        if (!eligible ||
            (task.scatter && batch->eligible && !xshard_terminal_fragment(*srv_, task, op)))
            cost_gap();
        const bool first = eligible && !batch->eligible;
        if (first) batch->begin();
        const bool drawn = worker.select();
        const auto cell = cost::shape(op);
        // A shape that nobody has timed counts as long, which holds up everything beside it. The
        // draw may not reach a rare one for hours. So it is timed at once, for its own history
        // only: the shard's sample keeps to the draw. For most shapes one service settles it. A
        // shape that is suspected to be long is examined the same way (History::check).
        if (!drawn && !worker.table.open(cell)) [[likely]]
            return {this, {}, eligible, uint32_t(shard), Draw::Miss};
        if (costs->holds) {
            note_long(worker.table, cell, task, op);
            if (!drawn && worker.table.along(cell)) return {this, {}, eligible, uint32_t(shard), Draw::Miss};
        }
        const auto draw = drawn ? Draw::Hit : Draw::Miss;
        // The allocation fallback still consumed one physical start. The balancer's account
        // charges it on the shared draw, but it cannot train the cold
        // shape or generate a hint, even if the command later suspends.
        if (cell >= worker.table.size || cost_exclusion_ == Exclusion::Storage) {
            if (drawn) worker.censor();
            return {this, {}, eligible, uint32_t(shard), draw};
        }
        const bool both = costs->holds && cost::grows(*op.spec);
        cost::Ticket ticket{
            long_from(clock, both), costs->generation(), 0, cell, task.client->ifid_thread(),
            drawn ? shard : -1, cost::unit(*op.spec), both};
        return {this, ticket, eligible, uint32_t(shard), draw, first ? batch->start : 0};
    }

    using Maintenance = rounds::Maintenance;
    struct MaintenanceTurn {
        FusedDrainBudget::Sweep& sweep;
        Maintenance& state;
        MaintenanceTurn(ExLoop& loop, bool audit, bool frozen)
            : sweep(*loop.srv_->fused_drain_budget(loop.self_->id()).sweep),
              state(sweep.maintenance) {
            if (state.depth++ || state.saved || (frozen && loop.srv_->lb_acked(loop.self_->id())))
                return;
            const auto prior = uint32_t(
                std::min<uint64_t>(UINT32_MAX, sweep.cost.eligible - state.last_completed));
            state.last_completed = sweep.cost.eligible;
            const auto cap = std::max(rounds::width, prior);
            state.prior = prior;
            state.capture = true;
            const auto nshards = uint32_t(loop.self_->shards().size());
            std::array<uint32_t, Maintenance::Classes> due{};
            const bool waiters = loop.srv_->blocking_waiters() && !frozen;
            const bool versions = audit || loop.srv_->atomic_work_active();
            if (audit) {
                // A whole-cache flush can be owed without any queue.
                for (auto* shard : loop.self_->shards())
                    if (shard->notify_output_pending()) {
                        loop.notify_keyless_pending_ = true;
                        due[Maintenance::Keyless] = 1;
                        break;
                    }
            }
            if (waiters) {
                auto ready = blocking_owner_front(
                    *loop.self_, CommandClock::machine(loop.pass_now_ms()), cap);
                due[Maintenance::Blocking] = ready.timeouts;
                due[Maintenance::Dirty] = ready.dirty;
            }
            if (versions) {
                due[Maintenance::Atomic] = uint32_t(std::min<uint64_t>(cap, loop.live_versions()));
                state.versions_limit = uint64_t(cap) * nshards;
                state.commits_due = true;
            }
            // An ordinary turn has no front here (no audit, no waiter, no version): its fronts come
            // from the capture after dispatch, and there is no sum to take before that.
            if (waiters || versions)
                state.actions.begin(due, prior);
            else
                state.actions.none();
        }
        ~MaintenanceTurn() {
            if (!--state.depth) state.saved = sweep.active;
        }
    };

#if !TOMO_STRICT_BUILD
    // Once a turn, if a shard here has versions: they wait for the commit watermark, and readers
    // take their cut from it. Has it reached what had been drawn by the last turn? If not,
    // commits that overlap hold it, and this asks them (Server::atomic_commit_ask). While one
    // that old is open the target stays, so each committer can put it off at most twice.
    void look_after_commits() {
        auto& state = srv_->fused_drain_budget(self_->id()).sweep->maintenance;
        if (std::exchange(state.commits_due, false) &&
            srv_->atomic_commit_decided(state.commits_target, true))
            state.commits_target = srv_->atomic_commit_drawn();
    }
#endif

    // What is looked after on the beat of the cron (IoLoop::upkeep_left). Old versions and spare blocks go
    // back in the maintenance turns once readers have moved on, and nobody waits for that. A task that
    // waits here is rung by the end of its wait, but one that found no memory has nobody to ring it.
    bool upkeep_left() const {
        if (waits_for_steps() || !xshard_retries_.empty() || !ordered_deferred_.empty() ||
            !stale_tasks_.empty() || notify_retries_pending())
            return true;
#if TOMO_STRICT_BUILD
        if (strict_has_gated()) return true;
#endif
        for (const auto* sh : self_->shards())
            if (sh->store().atomic_upkeep_left()) return true;
        return false;
    }

    uint64_t live_versions() const {
        uint64_t live = 0, held = 0;
        for (auto* sh : self_->shards()) {
            live += sh->store().atomic_unswept();
            held += sh->store().object_bytes();
        }
        held_bytes_ = held;
        return live;
    }

    // What bounds the versions that a slow read keeps (docs/design/versions.md). One write over several
    // keys leaves one per key, as long as a read point from before it is in use, and they can go
    // nowhere. When what the kernel has left has halved since this worker last kept no version, new
    // writes over several keys wait, as they do for a FLUSH, until every read point from before the
    // wait is over: the worker whose read ends last rings (Server::publish_atomic_read_floor). Nobody
    // gets an error, and without a slow read the wait is over at once. What a version takes is not
    // counted, with its record, the state of its write and the allocator's share, but measured.
    // (Not "until none is kept": in a steady flow there is always one.)
    //
    // To find out what is left costs a few small reads, some 20 us. So a worker that keeps versions asks
    // when, at the price of those it keeps, half of the memory will be gone. The price is what is gone
    // so far, by all workers, over the number of its own. The first ones tell little, so it asks after
    // twice as many at the latest, and near the end after an eighth more. Until there is a price, each
    // one is taken to pin a page, and those of all workers may take a quarter of what was left: a
    // worker with a few short writes under way keeps none, one, three and none again within
    // microseconds, and starting from one it asked for every second command. Values come in all sizes: it
    // also asks when its own have taken their part of a quarter of what was left (with nothing left once
    // per megabyte: writing that takes longer than the question). And others take memory, too: so it
    // asks once in a beat of the cron.
    bool version_room_due(const rounds::Maintenance& state) const {
        return state.versions_left >= state.versions_ask || held_bytes_ >= version_room_.look ||
               uint64_t(cached_now_ms_ - version_room_.asked_ms) * srv_->configured_hz() >= 1000;
    }
    [[gnu::cold, gnu::noinline]] void version_room(rounds::Maintenance& state) {
        auto& room = version_room_;
        if (version_room_due(state)) {
            room.asked_ms = cached_now_ms_;
            room.left = srv_->memory_left()();
            room.look =
                held_bytes_ + std::max<uint64_t>(room.left / (4 * srv_->nthreads()), 1 << 20);
        }
        if (!room.start) room.start = std::max<uint64_t>(room.left, 1);
        const double gone = double(room.start) - double(room.left),
                     to_go = double(room.start) / 2 - gone;
        const double more = gone > 0 ? std::clamp(to_go / gone, 1. / 8, 1.) : 1.;
        state.versions_ask =
            state.versions_left + std::max<uint64_t>(double(state.versions_left) * more, 1);
        if (more == 1)
            state.versions_ask =
                std::max(state.versions_ask, room.start / (4 * srv_->nthreads() * uint64_t(::sysconf(_SC_PAGESIZE))));
        if (room.waits || room.left >= room.start / 2) return;
        room.until = srv_->atomic_snapshot();
        room.waits = srv_->version_room_full(self_->id(), room.until);
    }
    [[gnu::cold, gnu::noinline]] void version_room_again() {
        if (srv_->atomic_read_floor() <= version_room_.until) return;
        version_room_.waits = false;
        version_room_.start = 0;
        srv_->version_room_free(self_->id());
    }

    uint32_t spend_maintenance(bool frozen = false, bool commands = true) {
        pass_now_ms();
#if TOMO_STRICT_BUILD
        if (!frozen) strict_parked_snapshot();
#endif
        auto& sweep = *srv_->fused_drain_budget(self_->id()).sweep;
        auto& state = sweep.maintenance;
        auto& turn = state.actions;
        if (read_local_enabled()) {
            srv_->drain_local_access(self_->id());
        }
        auto& shards = self_->shards();
        auto runnable = [&](unsigned c) {
            if (c == Maintenance::Reclaim) return read_local_enabled();
            if (c == Maintenance::Destroy) return !shards.empty();
            if (frozen) return false;
            // Both producer classes can append tracking invalidations.
            // Take their ready tails before capturing the delivery prefix.
            if (c == Maintenance::Keyless && !snapshot_blocks_tasks() &&
                (turn.due[Maintenance::Expire] || turn.due[Maintenance::Evict]))
                return false;
            if (c == Maintenance::Blocking) return true;
            if (c == Maintenance::Dirty) return !shutdown_snapshot_blocks_tasks();
            if (c == Maintenance::Atomic) return xshard_retries_.empty();
            return !shards.empty() && (c == Maintenance::Keyless || !snapshot_blocks_tasks());
        };
        auto next = [&](auto& cursor) {
            if (cursor >= shards.size()) cursor = 0;
            return shards[cursor++];
        };
        // A shard about to be given away keeps its notices and loses its upkeep: every entry it
        // retired and every record it logged must lie behind a captured position.
        const Shard* const leaving = srv_->handoff_frozen(self_->id());
        // Capture once, after dispatch. A saved sweep or nested retry can
        // only spend the remainder. These are readiness tests, not a walk
        // of every due appointment or an estimate of the rows in a value.
        uint32_t work = 0;
        if (std::exchange(state.capture, false)) {
            // Exclusion from cost training does not cancel maintenance
            // created by a wide or resumed command.
            const auto completed = uint32_t(std::min<uint64_t>(
                UINT32_MAX, rounds::add(sweep.cost.eligible - state.last_completed,
                                        sweep.excluded - state.last_excluded)));
            state.last_excluded = sweep.excluded;
            const auto cap = std::max({rounds::width, state.prior, completed});
            const bool busy = commands && !frozen && (state.prior || completed);
            // A command can fan out across a gather or all the shards.
            // Only actual steps are charged. Idle service shares one width.
            state.limit =
                busy ? rounds::multiply(cap, std::max(rounds::width, uint32_t(shards.size()))) : 0;
            auto& due = turn.due;
            if (notify_keyless_pending_) due[Maintenance::Keyless] = cap;
            if (read_local_enabled()) {
                auto& queue = read_local_impl().deferred;
                if (!busy || queue.look_due()) due[Maintenance::Reclaim] = queue.size();
            }
            const bool expire =
                !frozen && srv_->active_expire_enabled() && !snapshot_blocks_tasks();
            for (auto* sh : shards) {
                if (sh == leaving) continue;
                auto& store = sh->store();
                if (store.reclaim_due()) due[Maintenance::Destroy] = cap;
                if (expire && store.next_expiry_ms() <= cached_now_ms_)
                    due[Maintenance::Expire] = cap;
            }
            if (!frozen && maxmemory_enabled_) {
                const MemoryDue memory = settle_memory(state, leaving);
                if (memory.evict) due[Maintenance::Evict] = cap;
                if (memory.scores && !snapshot_blocks_tasks()) due[Maintenance::Expire] = cap;
                work += memory.spares;
                srv_->idle_stats(self_->id()).upkeep += memory.spares;
            }
            turn.begin(due, cap);
        }
        // Expiry, eviction and the rows of a large value can come due in any amount at once. Beyond
        // their grant they get as long as the commands had since the last turn: at most half of a
        // busy worker, and never a turn that outlasts what came before it.
        uint64_t service_start = 0, service_now = 0;
        const auto awake_ns = [&] { return now_ns() - self_->sig().idle_ns; };
        // Only a step asks how long the commands had. A turn with nothing due runs none, and reads
        // the clock once, when it leaves.
        const uint64_t entered = turn.remaining ? awake_ns() : 0;
        const uint64_t fair_ns = entered - std::min(entered, state.left_ns);
        const auto fair = [&](uint32_t used, uint32_t grant) {
            return used < grant || service_now - service_start < fair_ns;
        };
        auto step = [&](unsigned c) {
            switch (c) {
                case Maintenance::Keyless:
                case Maintenance::Expire:
                case Maintenance::Evict:
                case Maintenance::Destroy: {
                    const auto grant = turn.batch(c);
                    // An unlinked collection can itself span many rows. Give
                    // each admitted item up to a gather of continuation steps.
                    const auto limit =
                        std::max(grant, c == Maintenance::Destroy
                                            ? rounds::multiply(state.limit, rounds::width)
                                            : state.limit);
                    uint32_t used = 0;
                    for (size_t i = 0; i < shards.size() && used < limit &&
                                       (c == Maintenance::Keyless || fair(used, grant));
                         ++i) {
                        auto* sh = c == Maintenance::Keyless   ? next(state.keyless_cursor)
                                   : c == Maintenance::Destroy ? next(state.destroy_cursor)
                                   : c == Maintenance::Expire  ? next(expire_shard_cursor_)
                                                               : next(state.eviction_cursor);
                        const auto room = limit - used;
                        if (c == Maintenance::Keyless) {
                            if (!sh->notify_output_pending()) continue;
                            const auto n = notify_ex_pass_entry(*srv_, *sh, self_->id(), *self_,
                                                                ring_, self_->sig(), room);
                            work += n;
                            used += n + unsigned(n < room && sh->notify_output_pending());
                            continue;
                        }
                        if (sh == leaving) continue;
                        auto& store = sh->store();
                        uint32_t n;
                        bool upkeep = c == Maintenance::Destroy;
                        if (upkeep) {
                            if (!store.reclaim_due()) continue;
                            if (!service_start) service_start = service_now = now_ns();
                            n = 0;
                            for (uint32_t before = used + 1; used != before && used < limit &&
                                                             store.reclaim_due() &&
                                                             fair(used, grant);) {
                                before = used;
                                n += store.reclaim_batch(std::min(limit - used, rounds::width),
                                                         used);
                                service_now = now_ns();
                            }
                        } else {
                            const bool expire = c == Maintenance::Expire;
                            const bool active = expire && srv_->active_expire_enabled();
                            const auto due = [&] {
                                return expire
                                           ? (active && store.next_expiry_ms() <= cached_now_ms_) ||
                                                 store.score_walk_due()
                                           : store.eviction_due();
                            };
                            if (!due()) continue;
                            upkeep = expire && store.score_walk_due();
                            sh->set_cached_now_ms(cached_now_ms_);
                            n = 0;
                            uint64_t tour = store.capacity();
                            // Keep the INFO action peak distinct from the time
                            // for the whole batch. Charge moves and probes too.
                            do {
                                const auto before = now_ns();
                                if (!service_start) service_start = before;
                                const auto left = tour;
                                const auto done = !expire  ? store.evict_over_limit(&tour)
                                                  : active ? sh->active_expire(1)
                                                           : store.score_step();
                                ++used;
                                n += done;
                                const auto after = service_now = now_ns();
                                store.note_maintenance_time(after - before, after - service_start);
                                if (!done && (!tour || tour == left)) break;
                                if (done && !expire) tour = store.capacity();
                            } while (used < limit && fair(used, grant) && due());
                        }
                        // Over its limit a shard first gives back what it kept for reuse. That is no work
                        // done for anybody, but INFO counts it.
                        if (n || c == Maintenance::Evict) sh->publish_size();
                        work += n;
                        if (upkeep) srv_->idle_stats(self_->id()).upkeep += n;
                    }
                    state.spent += used;
                    turn.refund(grant, used);
                    break;
                }
                case Maintenance::Blocking:
                case Maintenance::Dirty: {
                    ++state.spent;
                    const bool timer = c == Maintenance::Blocking;
                    if (blocking_owner_step(
                            *self_, ring_, CommandClock::machine(cached_now_ms_), timer,
                            timer ? blocking_timeout_cursor_ : blocking_dirty_cursor_))
                        ++work;
                    else
                        turn.due[c] = 0;
                    break;
                }
                case Maintenance::Reclaim: {
                    const auto grant = turn.batch(c);
                    auto& queue = read_local_impl().deferred;
                    // Includes detached tables. Seal once and read one grace
                    // floor even if the ready prefix spans several stamps.
                    const auto freed =
                        queue.drain_ready(std::min(queue.size(), std::max(grant, state.limit)));
                    // Under a memory limit what waited for its readers was charged to its store
                    // (FlatStore::retire_read_local_value): INFO has to see that it is gone, also
                    // when no command follows on that shard.
                    if (freed && maxmemory_enabled_)
                        for (auto* sh : shards) sh->publish_size();
                    work += freed;
                    srv_->idle_stats(self_->id()).upkeep += freed;
                    const auto used = std::max(1u, freed);
                    state.spent += used;
                    turn.refund(grant, used);
                    break;
                }
                case Maintenance::Atomic: {
                    // One look at the floor for the whole sweep: it reads every thread.
                    const uint64_t live = live_versions();
                    const uint64_t made = live - std::min(live, state.versions_left);
                    const auto grant = turn.batch(c);
                    const auto budget =
                        rounds::add(grant, uint32_t(std::min<uint64_t>(
                                               UINT32_MAX, std::min(made, state.versions_limit))));
                    uint32_t left = 0;
                    const uint32_t freed = atomic_cleanup_cycle(budget, &left);
                    work += freed;
                    srv_->idle_stats(self_->id()).upkeep += freed;
                    // A version that nobody can read any more waits for its destruction.
                    if (maxmemory_enabled_ && left != budget)
                        for (auto* sh : shards) sh->store().memory_freed();
                    state.spent += budget - left;
                    turn.remaining += std::min(grant - 1, left);
                    state.versions_left = live_versions();
                    if (!state.versions_left)
                        version_room_.start = 0;
                    else if (!version_room_.start || version_room_due(state))
                        version_room(state);
                    break;
                }
            }
        };
        if (!frozen && srv_->blocking_waiters() && !shutdown_snapshot_blocks_tasks())
            work += blocking_serve_deferred_ready(*self_, ring_);
        while (turn.one(runnable, step)) {
        }
        if (__builtin_expect(version_room_.waits, false)) version_room_again();
        // This reading also ends the balancer's span of the pass, unless something runs after it.
        const uint64_t left = now_ns();
        state.left_ns = left - self_->sig().idle_ns;
        pass_end_ns_ = left;
        if (frozen) return work;
        // A sweep of versions marks the shards it changed (atomic_cleanup_cycle) and leaves the
        // publication to the next batch, which publishes its own shards anyway. A turn without
        // commands has no batch behind it: it publishes them itself. Otherwise `used_memory`
        // kept deleted bytes, and DBSIZE the keys of a refused MSETNX, on a server at rest.
        if (!state.limit) {
            uint64_t marked = 0;
            for (const uint64_t word : moved_) marked |= word;
            if (marked) {
                publish_moved();
                pass_end_ns_ = 0;
            }
        }
        if (__builtin_expect(script_cleanup_due, false)) {
            work += script_worker_cleanup();
            pass_end_ns_ = 0;
        }
        // The next audit catches lost notification hints. Preserve a real
        // level across cuts and when the grant ran out before the last shard.
        if (notify_keyless_pending_) {
            notify_keyless_pending_ = false;
            // A shard that waits for room in a channel is no work: the door Room brings us back.
            bool runnable_now = false;
            for (auto* sh : shards) {
                if (!sh->notify_output_pending()) continue;
                notify_keyless_pending_ = true;
                runnable_now |= !sh->notify_wants_room();
            }
            if (runnable_now) ++work;
        }
        return work;
    }

    // Allocate on the physical worker. The GET copy handler performs ordinary
    // lookup, miss accounting and reply construction against private state only.
    struct RoundProbe {
        Shard empty;
        uint32_t keys[kExecBatch];
        Op slots[kExecBatch];
        RoundProbe() {
            empty.init_private(nullptr, 0, {}, {});
            for (uint32_t i = 0; i < kExecBatch; ++i) {
                keys[i] = i;
                auto& op = slots[i];
                op.reset();
                if (!op.push_arg(Slice("GET", 3)) ||
                    !op.push_arg(Slice(reinterpret_cast<const char*>(&keys[i]), sizeof(keys[i]))))
                    std::abort();
                op.hash = FlatStore::hash_key(op.key());
            }
        }
        uint64_t measure(uint32_t count) {
#if TOMO_STRICT_BUILD
            // A sample can end after the client operation published Done,
            // while its execution scope is still on the stack. The private
            // lookup must never consult that slot or inherit its read cut.
            order::ExecutionScope calibration(order::current_owner, nullptr);
#endif
            for (uint32_t i = 0; i < count; ++i) slots[i].clear_reply();
            const uint64_t start = now_ns();
            for (uint32_t i = 0; i < count; ++i) cmd_get_tls(empty, slots[i]);
            const uint64_t end = now_ns();
            if (end < start) std::abort();
            return end - start;
        }
        // One GET as it comes, for what a cheap command costs here now; and the same at once again.
        uint64_t sample(rounds::Cost& cost) {
            const auto first = measure(1);
            cost.again(measure(1));
            return first;
        }
    };
    static RoundProbe& round_probe() {
        static thread_local auto probe = std::make_unique<RoundProbe>();
        return *probe;
    }
    void seed_round_cost() {
        auto& cost = srv_->fused_drain_budget(self_->id()).sweep->cost;
        if (cost.tick) {
            return slice_measures(cost);
        }
        timespec resolution{};
        if (clock_getres(CLOCK_MONOTONIC, &resolution) || resolution.tv_sec < 0 ||
            resolution.tv_nsec < 0)
            std::abort();
        const auto tick = rounds::add<uint64_t>(
            rounds::multiply<uint64_t>(resolution.tv_sec, 1'000'000'000), resolution.tv_nsec);
        cost.seed(tick, round_probe().measure(kExecBatch));
        slice_measures(cost);
    }
    // What takes longer counts as long. A command that takes less than a gather of cheap ones holds up nobody much.
    // But with `reorder 1` a read may come with every cheap command, and then the reads take nearly all of the
    // time. They empty the caches as well, so the cheap ones get dear and the gather longer than the read: beside
    // BITCOUNTs of 64 KB, which take 7 us, it was 28 us. So there a read whose work grows with its key is long from
    // four cheap commands on, because one of them alone, without a gather, can take so long. Whether the others
    // gain by setting it aside, the server finds out by trying (time_share.h).
    static uint64_t long_from(const rounds::Cost& clock, bool medium) {
        const uint64_t gather = clock.threshold();
        return medium ? std::max<uint64_t>(1, gather / cost::medium) : gather;
    }
    // A command that counts as long begins. The same ones are counted in every phase of the search, whether
    // they were set aside or not.
    void note_long(const cost::Table& table, unsigned cell, const Task& task, const Op& op) {
        auto* share = srv_->time_share();
        if (!share || task.scatter || !table.counts_as_long(cell)) return;
        share->began(share->owner(self_->id()), cost::grows(*op.spec) && !table.longer_than_gather(cell) &&
                                                    command_point_route(op));
    }
    static void slice_measures(const rounds::Cost& cost) {
        slices::threshold = cost.threshold();
        slices::piece = std::min(cost.piece(), slices::threshold);
        slices::tick = std::max<uint64_t>(1, cost.tick);
        slices::aside.ordinary = cost.eligible;
    }

    bool round_inbox_open() const {
        return !snapshot_blocks_tasks() && xshard_retries_.empty() && ordered_deferred_.empty();
    }

    void compact_round_tombstones() {
        auto& lane = read_local_impl();
        auto& record = *srv_->fused_drain_budget(self_->id()).sweep;
        record.local = std::min(record.local, lane.lane_count);
        if (!lane.lane_has_tombstones) return;
        uint32_t kept = 0;
        for (uint32_t i = 0; i < record.local; ++i) {
            const auto task = lane.lane[(lane.lane_head + i) & lane.lane_mask];
            kept += task.client && task.client->rob().pending_read_local(task.op_id);
        }
        record.local = kept;
        compact_local_read_tombstones();
    }

    // The connection thread closes this client through the usual output
    // accounting path. Completion may have been consumed by the time a
    // service interval ends, so make the client ready again.
    [[gnu::cold, gnu::noinline]] void broken_account(Client* client) {
        if (!client) return;  // internal work
        client->output_account().broken();
        notify_sender(client);
    }

    struct RoundHooks {
        ExLoop& loop;
        FusedDrainBudget::Sweep& sweep;
        bool snapshot;
        uint32_t local_work = 0;
        bool interrupted = false, io = false;
        bool alone = false;  // the present unit is one task that the classifier set apart

        bool open() const {
            return loop.round_inbox_open() &&
                   snapshot == (loop.snapshot_owner_state_ != SnapshotOwnerState::None);
        }
        uint32_t capture(uint32_t available) const {
            return snapshot ? std::min(available, kExecBatch) : available;
        }
        bool dependency(const Task* task) const {
            return loop.held_pending() && task && depends_on_held(*task);
        }
        [[gnu::noinline]] bool depends_on_held(const Task& task) const {
            r7::HeldCounter reason;
            return loop.held_dependency(task, reason) != r7::kHeldNil;
        }
        void broken(const Task& head) { loop.broken_account(head.client); }
        void force(const Task* task) {
            if (!loop.force_held_head(*task)) std::abort();
        }
        auto classifier() const {
            // The owner alone changes held membership and training state.
            // Only their addresses and an empty-set test are shared. Inspect
            // every task and recheck the actual class at execution as usual.
            const bool held = loop.held_pending();
            auto* costs = loop.srv_->reorder_learning();
            auto* table = costs ? &costs->workers[loop.self_->id()].table : nullptr;
            return [ this, held, table ](const Task* task) __attribute__((always_inline)) {
                if (!task || !task->client || task->op_id == UINT64_MAX) return true;
                if (held && depends_on_held(*task)) return true;
                if (task->scatter && multi_task_tagged(*task)) return true;
                const auto& op = task->client->rob().at(task->op_id);
                if (loop.owner_late(op, table)) return true;
                if (!task->scatter && !(op.spec->flags & CmdFlags::Write)) op.warm_value_to_write();
                return false;
            };
        }
        bool single(const Task* task) const { return classifier()(task); }
        // A gather takes commands of many connections from many queues, and all of it was written
        // by other workers: the queue's entries, the connection's directory, the slot. Each of these
        // steps is asked for in all queues before the next, so that a gather waits three times and
        // not three times per command.
        void warm(const Task& task, unsigned step) const {
            if (!step) return __builtin_prefetch(&task, 0, 3);
            if (!task.client || task.op_id == UINT64_MAX) return;
            const auto& rob = task.client->rob();
            if (step == 1)
                rob.warm_directory();
            else
                task.client->rob().at(task.op_id).warm_for_owner(task.scatter != nullptr);
        }
        // No remote clock read. Publish only for a real space subscriber
        // during the first uninterrupted short gather of this lane. A
        // carried or mixed visit lacks a trustworthy common origin.
        wblat::ShortVisit* short_visit(unsigned io, const rounds::Visit& visit, uint64_t origin) {
            if (loop.self_->task_line().interests[io].wanted.load(std::memory_order_acquire) != 1 ||
                visit.charged || snapshot || !open() || loop.held_pending() ||
                loop.srv_->txn_retry_held() || loop.srv_->placement_transition_active())
                return nullptr;
            auto& slow = loop.srv_->wb_group_thread(loop.self_->id())->slow;
            if (slow.running.load(std::memory_order_acquire)) return nullptr;
            return slow.visit.begin(io, origin, visit.allowance, visit.charged, origin)
                       ? &slow.visit
                       : nullptr;
        }
        void wake_visit_end(unsigned io) const {
            const auto& routes = loop.srv_->wb_group_thread(0)->routes;
            if (routes.waiting_ios[io >> 6].load(std::memory_order_seq_cst) &
                (uint64_t{1} << (io & 63)))
                loop.srv_->interrupt_parked(io);
        }
        uint64_t reference() const { return round_probe().sample(sweep.cost); }
        void unit_start(uint64_t ns) const { unit_start_ns_ = ns; }
        void unit_alone(bool yes) { alone = yes; }
        bool boundary() {
            const bool commit = loop.xshard_commit_pending_;
            if (commit) loop.flush_xshard_commits();
            if (!sweep.local || !open()) return commit;
            auto& lane = loop.read_local_impl();
            const uint32_t before = lane.lane_count;
            const auto limit = std::min(sweep.local, kReadLocalDrainChunkOps);
            local_work += limit == kReadLocalDrainChunkOps ? loop.drain_local_read_owner_boundary()
                                                           : loop.drain_local_reads_bounded(limit);
            sweep.local -= std::min(sweep.local, before - lane.lane_count);
            return true;
        }
        bool waiting(bool peer) {
            io = loop.self_->any_io_inbound() || loop.ring_.buffered_completion_ready() ||
                 loop.srv_->drain_control_pending(loop.live_config_version_) ||
                 loop.self_->stop_flag().load(std::memory_order_relaxed);
            return io || peer || sweep.local || loop.held_pending();
        }
        bool cut() {
            // Yield through the existing fused caller. Never enter the socket
            // loop recursively or take another maintenance turn inside the cut.
            interrupted = io;
            if (io) {
                loop.flush_xshard_commits();
                loop.aof_flush_pass();
                // Make the readiness level visible now. Delivery consumes
                // only the saved allowance after IO, never an extra sweep.
                if (loop.notify_keyless_pending_) loop.ring_fused_owner();
            }
            return io;
        }
    };

    template <bool IofusedPrivateQueue, class Execute>
    uint32_t drain_round(bool unmasked, bool snapshot, Execute execute) {
        auto& budget = srv_->fused_drain_budget(self_->id());
        auto& record = *budget.sweep;
        seed_round_cost();
        RoundHooks hooks{*this, record, snapshot};
        if (read_local_enabled()) {
            compact_round_tombstones();
            if (!record.active) record.local = read_local_impl().lane_count;
        }
        auto run = [&](auto& batch, uint32_t n) {
            RoundUnit unit(batch, snapshot ? 0 : n);
            if constexpr (std::is_invocable_v<Execute&, decltype(batch), uint32_t, bool>)
                execute(batch, n, hooks.alone);
            else
                execute(batch, n);
            unit_start_ns_ = 0;  // only the batch of this unit could take it
            return unit.service;
        };
        const auto n = self_->drain_tasks_budgeted<IofusedPrivateQueue>(
            budget, run, unmasked, [] { return now_ns(); }, hooks);
        self_->sig().ops += n;
        while (!hooks.interrupted && record.local && hooks.open()) {
            const auto before = record.local;
            hooks.boundary();
            if (before == record.local) break;  // demotion awaits real room
        }
        return n + hooks.local_work;
    }

    template <uint32_t BatchOps = kGenthreadExBatchOps, bool IofusedPrivateQueue = false>
    __attribute__((noinline)) uint32_t drain_tasks(bool unmasked = false) {
        static_assert(BatchOps == kGenthreadExBatchOps);
        return drain_round<IofusedPrivateQueue>(unmasked, false, [&](auto& batch, uint32_t n) {
            exec_batch<IofusedPrivateQueue>(batch, n);
        });
    }

    // The local entry uses the same gate and executor as non-local
    // traffic. The older (bool, bool&) parser/owner adapter keeps a signature of its own, like its
    // generated twin.
    template <bool Private, uint32_t BatchOps>
    auto drain_tasks_read_local_interleaved() -> uint32_t {
        return drain_tasks<BatchOps, Private>();
    }
    template <bool Private, uint32_t BatchOps>
    auto r7_drain_tasks_read_local_interleaved() -> uint32_t {
        return r7_drain_tasks<BatchOps, Private>();
    }

    template <bool IofusedPrivateQueue>
    uint32_t drain_snapshot_round(bool unmasked = false) {
        uint32_t added = 0;
        auto schedule = [&](auto& batch, uint32_t n) {
            for (uint32_t i = 0; i < n; ++i) {
                refresh_command_clock();
                schedule_snapshot_task<IofusedPrivateQueue>(batch[i]);
            }
            added += n;
        };
        const auto work = drain_round<IofusedPrivateQueue>(unmasked, true, schedule);
        return work + service_snapshot_backlogs<IofusedPrivateQueue>(kExecBatch + added);
    }

    enum class SnapshotOwnerState : uint8_t {
        None,
        Preparing,
        Prepared,
        Publishing,  // at the freeze, behind a full AOF channel
        Frozen,
        Marked,
        ShutdownHeld,
        Capturing,
        Draining
    };

    bool snapshot_blocks_tasks() const {
        if (snapshot_owner_state_ == SnapshotOwnerState::Publishing ||
            snapshot_owner_state_ == SnapshotOwnerState::Frozen ||
            snapshot_owner_state_ == SnapshotOwnerState::Marked ||
            snapshot_owner_state_ == SnapshotOwnerState::ShutdownHeld)
            return true;
        return snapshot_owner_state_ == SnapshotOwnerState::Capturing && snapshot_manager_ &&
               snapshot_manager_->blocking();
    }

    // Parked blocking operations and self-directed stale tasks can mutate outside
    // the ordinary inbox drain. They owe the final shutdown cut the same hold.
    bool shutdown_snapshot_blocks_tasks() const {
        return snapshot_blocks_tasks() &&
               (srv_->shutdown_snapshot_active() ||
                (aof_manager_ && aof_manager_->failed() && aof_manager_->rewrite_in_progress()));
    }

    void begin_snapshot(SnapshotManager* manager) {
        if (!manager || snapshot_owner_state_ != SnapshotOwnerState::None) return;
        snapshot_manager_ = manager;
        snapshot_epoch_ = manager->epoch();
        snapshot_was_cancelled_ = false;
        snapshot_settled_ = false;
        snapshot_owner_state_ = SnapshotOwnerState::Preparing;
        snapshot_prepare_cursor_ = 0;
        snapshot_progress_cursor_ = 0;
        snapshot_done_shards_.assign(srv_->nshards(), 0);
        snapshot_backlogs_.clear();
        snapshot_backlogs_.resize(srv_->nshards());
    }

    // Contract: the shard owner advances one snapshot phase while its manager/epoch remain
    // live. Owned vectors track per-shard chunks and post-cut task backlogs. Manager callbacks
    // publish prepare/freeze/mark/finish acknowledgements; local state gates mutation between
    // them. Serialization failure marks the manager failed and cancels captures before backlog
    // draining. A successful shutdown capture holds post-cut tasks until stop; failed shutdown
    // releases them. Returns progress and preserves unfinished work for the next pass.
    template <uint32_t BatchOps = kGenthreadExBatchOps, bool IofusedPrivateQueue = false>
    uint32_t snapshot_control_pass() {
        // Phase 1: handle shutdown holds and cancellation before advancing capture state.
        if (snapshot_owner_state_ == SnapshotOwnerState::None) return 0;
        pass_now_ms();  // snapshot preparation can sweep versions before the inbox
        // A shutdown snapshot counts capture completion without executing post-cut backlogs.
        // Success stops us before releasing this hold; failure releases it and resumes service.
        if (snapshot_owner_state_ == SnapshotOwnerState::ShutdownHeld) {
            if (srv_->shutdown_snapshot_active()) return 0;
            const uint32_t n = service_snapshot_backlogs<IofusedPrivateQueue>(BatchOps, false);
            if (snapshot_backlogs_empty()) {
                snapshot_owner_state_ = SnapshotOwnerState::None;
                snapshot_manager_ = nullptr;  // owner_finished was already counted on entry
                srv_->shutdown_snapshot_release();
            }
            return n;
        }
        SnapshotManager::Phase phase = snapshot_manager_->phase();
        if (phase == SnapshotManager::Phase::Failed &&
            snapshot_owner_state_ != SnapshotOwnerState::Draining) {
            for (Shard* shard : self_->shards()) shard->store().snapshot_cancel();
            set_storage_holds(storage_holds_ & ~kImageHolds);
            snapshot_was_cancelled_ = true;
            snapshot_owner_state_ = SnapshotOwnerState::Draining;
            return 1;
        }

        // Phase 2: prepare stores, then acknowledge the freeze and shared snapshot cut.
        if (snapshot_owner_state_ == SnapshotOwnerState::Preparing) {
            held_admit_all<IofusedPrivateQueue>(r7::PrepareAdmissions);
            auto& shards = self_->shards();
            if (snapshot_prepare_cursor_ < shards.size()) {
                FlatStore::SnapshotWriteResult result =
                    shards[snapshot_prepare_cursor_]->store().snapshot_prepare(snapshot_epoch_, 0);
                if (result == FlatStore::SnapshotWriteResult::Error) {
                    snapshot_manager_->fail(snapshot_epoch_, "could not prepare shard snapshot");
                    return 1;
                }
                if (result == FlatStore::SnapshotWriteResult::Ready) snapshot_prepare_cursor_++;
                return 1;
            }
            snapshot_owner_state_ = SnapshotOwnerState::Prepared;
            snapshot_manager_->owner_ready(snapshot_epoch_);
            return 1;
        }

        // All owners still run here, and this one goes on with its tasks between two looks. A look
        // that finds a table unsettled is no work: the save rings when a read point has moved.
        if (snapshot_owner_state_ == SnapshotOwnerState::Prepared && !snapshot_settled_ &&
            phase == SnapshotManager::Phase::Preparing && snapshot_manager_->groups_drained()) {
            // One sweep finds that a head is stuck, the next one looks behind it.
            for (uint32_t quiet = 0; quiet < 2;)
                quiet = atomic_cleanup_cycle(UINT32_MAX) ? 0 : quiet + 1;
            for (Shard* shard : self_->shards())
                if (!shard->store().atomic_settled()) return 0;
            snapshot_settled_ = true;
            snapshot_manager_->owner_settled(snapshot_epoch_);
            return 1;
        }

        if ((snapshot_owner_state_ == SnapshotOwnerState::Prepared ||
             snapshot_owner_state_ == SnapshotOwnerState::Publishing) &&
            phase == SnapshotManager::Phase::Freeze) {
            held_admit_all<IofusedPrivateQueue>(r7::PrepareAdmissions);
            // The Mark-time AOF segment switch is positional. Publish every pre-cut owner buffer
            // before acknowledging Freeze so the writer can drain a complete old segment.
            aof_flush_pass();
            // A full channel frees up only while the writer runs, and that can be this thread:
            // stay at the cut, execute nothing and come back for the rest. How often is no
            // evidence. A log that closed meanwhile refuses the rewrite at the mark.
            if (aof_manager_ && aof_manager_->rewrite_in_progress() && aof_manager_->recording() &&
                aof_unposted()) {
                snapshot_owner_state_ = SnapshotOwnerState::Publishing;
                return !aof_manager_->room_wait(self_->id()).owed;
            }
            // On a closed log the replacement cut supersedes the producer's entire suffix.
            // Stale forwards and blocking wakes stay out until the fresh journal is armed.
            if (aof_manager_ && aof_manager_->rewrite_in_progress() && aof_manager_->failed())
                aof_manager_->freeze_failed_owner(*self_);
            snapshot_owner_state_ = SnapshotOwnerState::Frozen;
            snapshot_manager_->owner_frozen(snapshot_epoch_);
            return 1;
        }
        if (snapshot_owner_state_ == SnapshotOwnerState::Frozen &&
            phase == SnapshotManager::Phase::Mark) {
            for (Shard* shard : self_->shards()) {
                if (!shard->store().snapshot_mark(shard->id(), snapshot_manager_->cut_ms())) {
                    snapshot_manager_->fail(snapshot_epoch_, "could not mark shard snapshot epoch");
                    return 1;
                }
            }
            snapshot_owner_state_ = SnapshotOwnerState::Marked;
            snapshot_manager_->owner_marked(snapshot_epoch_);
            return 1;
        }
        // Phase 3: capture bounded chunks, then discharge post-cut backlogs when permitted.
        if (snapshot_owner_state_ == SnapshotOwnerState::Marked &&
            phase == SnapshotManager::Phase::Capture) {
            snapshot_owner_state_ = SnapshotOwnerState::Capturing;
            snapshot_capture_end_ = now_ns();
            return 1;
        }
        if (snapshot_owner_state_ == SnapshotOwnerState::Capturing &&
            phase == SnapshotManager::Phase::Capture) {
            return progress_snapshot_capture();
        }
        if (snapshot_owner_state_ == SnapshotOwnerState::Draining) {
            const uint32_t n = service_snapshot_backlogs<IofusedPrivateQueue>(BatchOps, false);
            if (snapshot_backlogs_empty()) {
                if (snapshot_was_cancelled_)
                    snapshot_manager_->owner_cancelled(snapshot_epoch_, *self_);
                else
                    snapshot_manager_->owner_finished(snapshot_epoch_, *self_);
                snapshot_owner_state_ = SnapshotOwnerState::None;
                snapshot_manager_ = nullptr;
            }
            return n;
        }
        return 0;
    }

    void snapshot_capture_finished() {
        // Do this on the final-chunk pass, before its caller checks admission.
        // Going through Draining even for one turn admits Ready post-cut writes
        // whose acknowledged values cannot appear in the final snapshot.
        if (srv_->shutdown_snapshot_active()) {
            snapshot_owner_state_ = SnapshotOwnerState::ShutdownHeld;
            srv_->shutdown_snapshot_hold();
            snapshot_manager_->owner_finished(snapshot_epoch_, *self_);
        } else {
            snapshot_owner_state_ = SnapshotOwnerState::Draining;
        }
    }

    // One step of a capture is sized to a fraction of one gather of short commands: the threshold
    // divided by the storage streams. A pass can last far longer than a gather. One step per pass
    // then is a share that goes to zero: behind pipelined reads of 2.7 ms each a save of 207 MB
    // wrote three frames a second and did not end (ORDER.1). So the capture gets the same fraction
    // of the time the owner spent since the capture was last served, in as many steps as that
    // takes, and one step at least. With passes of one gather that is what it was. A step is told
    // what is left of the share: the pace of the writer sizes a step to the time it is given, and
    // steps sized to half a threshold would spend a long share on their own overhead.
    inline static constinit thread_local uint64_t snapshot_capture_end_ = 0;
    uint32_t progress_snapshot_capture() {
        const uint64_t entered = now_ns();
        const uint64_t share = (entered - snapshot_capture_end_) / storage::streams;
        const uint64_t floor =
            srv_->fused_drain_budget(self_->id()).sweep->cost.threshold() / storage::streams;
        uint32_t work = 0;
        for (;;) {
            const uint64_t used = now_ns() - entered;
            const uint32_t step =
                snapshot_capture_step(std::max(floor, share > used ? share - used : 0));
            work += step;
            // No step: the writer has no room or the shard nothing ready. Do not wait for it here.
            if (!step || snapshot_owner_state_ != SnapshotOwnerState::Capturing ||
                snapshot_manager_->phase() != SnapshotManager::Phase::Capture ||
                now_ns() - entered >= share)
                break;
        }
        snapshot_capture_end_ = now_ns();
        return work;
    }

    static constexpr uint8_t kLogHolds = 1, kImageHolds = 2;

    // Post what this shard has ready, in order. False: the channel has no room for the rest.
    bool snapshot_post_line(FlatStore& store, uint32_t sid, uint32_t& work) {
        while (!store.snapshot_line().empty()) {
            bool end = false;
            if (!store.snapshot_line().pass([&](std::unique_ptr<SnapshotChunk>& chunk) {
                    end = (chunk->flags & SnapshotFrameEnd) != 0;
                    return snapshot_manager_->post_chunk(self_->id(), chunk, ring_, self_->sig());
                }))
                return false;
            work++;
            if (end) {
                store.snapshot_handoff_complete();
                snapshot_done_shards_[sid] = 1;
                break;
            }
        }
        return true;
    }

    // Contract: the capturing owner posts what its shards have ready, lets the records go on that a
    // write waits for, and scans at most one eligible shard per step. Require a live
    // snapshot_manager_ and per-shard vectors initialized by begin_snapshot. A shard keeps each frame
    // in its line until post_chunk accepts it, then the end-frame handoff is recorded. Without room
    // the frames stay in line and the writer wakes this owner; serialization failure fails the
    // manager. Once all shards finish, transition to backlog draining or the shutdown hold before
    // admitting more tasks.
    uint32_t snapshot_capture_step(uint64_t slack_ns) {
        auto& shards = self_->shards();
        if (shards.empty()) {
            snapshot_capture_finished();
            return 1;
        }
        uint32_t work = 0;
        bool room = true;
        const uint32_t wanted_sid = snapshot_manager_->save_current_shard();
        const auto eligible = [&](uint32_t sid) {
            return !snapshot_done_shards_[sid] &&
                   (!snapshot_manager_->blocking() || sid == wanted_sid);
        };
        // False: the capture has failed.
        const auto advance = [&](FlatStore& store) {
            work += snapshot_manager_->produce(self_->id(), store, slack_ns);
            if (!store.snapshot_failed()) return true;
            snapshot_manager_->fail(snapshot_epoch_, "snapshot type serialization failed");
            return false;
        };
        for (Shard* shard : shards) {
            const uint32_t sid = static_cast<uint32_t>(shard->id());
            if (!eligible(sid)) continue;
            FlatStore& store = shard->store();
            // A long pre-image. Its frames wait in line and not its write: nothing but this owner's
            // own work is between them, so come back for the rest of it.
            if (store.snapshot_awaited()) {
                if (!advance(store)) return work + 1;
                work++;
            }
            room = room && snapshot_post_line(store, sid, work);
        }
        for (size_t visits = 0; visits < shards.size(); visits++) {
            if (snapshot_progress_cursor_ >= shards.size()) snapshot_progress_cursor_ = 0;
            Shard* shard = shards[snapshot_progress_cursor_++];
            const uint32_t sid = static_cast<uint32_t>(shard->id());
            if (!eligible(sid)) continue;
            FlatStore& store = shard->store();
            if (store.snapshot_paused()) continue;  // goes on when the writer has its frame
            if (!advance(store)) return work + 1;
            room = room && snapshot_post_line(store, sid, work);
            break;  // one shard, one bounded byte/slot budget per step
        }
        if (!room || (storage_holds_ & kImageHolds))
            work += storage_room(kImageHolds, !room, snapshot_manager_->room_wait(self_->id()));
        bool all_done = true;
        for (Shard* shard : shards)
            all_done &= snapshot_done_shards_[static_cast<uint32_t>(shard->id())] != 0;
        if (all_done) {
            set_storage_holds(storage_holds_ & ~kImageHolds);
            snapshot_capture_finished();
        }
        return work;
    }

    bool snapshot_backlogs_empty() const {
        for (const auto& queue : snapshot_backlogs_)
            if (!queue.empty()) return false;
        return true;
    }

    FlatStore::SnapshotWriteResult snapshot_prepare_plain_write(Op& op, Shard& shard) {
        if (!(op.spec->flags & CmdFlags::SubcmdRoute))
            return shard.store().snapshot_prepare_write(op.hash, op.key());

        // A routed container's key position belongs to its selected child, not argv[1].  The
        // registered position is still the common keyed-child position; a short keyless child
        // such as XGROUP HELP has no pre-image to capture.
        const int16_t first_key = op.spec->first_key;
        if (first_key <= 0 || static_cast<uint32_t>(first_key) >= op.argc())
            return FlatStore::SnapshotWriteResult::Ready;
        return shard.store().snapshot_prepare_write(op.hash, op.arg(first_key));
    }

    template <bool IofusedPrivateQueue = false>
    bool execute_snapshot_task(const Task& task, bool capture_writes, bool* ran = nullptr) {
        // Pre-image preparation and backlog ownership belong to the current owner too.
        // execute()'s forwarding guard runs too late for this wrapper.
        if (forward_stale_task<IofusedPrivateQueue>(task)) return true;
#if TOMO_STRICT_BUILD
        if (strict_gate_or_park(task)) return true;
#endif
        // MULTI's tagged task owns its command images outside the public ROB and performs the
        // snapshot pre-image gate per installed transaction key.  Never decode it as a normal op.
        if (multi_task_tagged(task)) return execute_resumed<IofusedPrivateQueue>(task);
        if (!task.client) return execute_resumed<IofusedPrivateQueue>(task);
        Op& op = task.client->rob().at(task.op_id);
        const int32_t sid = task.shard >= 0 ? task.shard : op.shard;
        Shard& shard = srv_->shard(sid);
        if (op.has_blocking_state()) {
            if (capture_writes) {
                const BlockingSnapshotPrepare result = blocking_snapshot_prepare(task, shard, op);
                if (result == BlockingSnapshotPrepare::Pending) return false;
                if (result == BlockingSnapshotPrepare::Error) {
                    snapshot_manager_->fail(snapshot_epoch_,
                                            "snapshot pre-image serialization failed");
                    return false;
                }
            }
            return execute_resumed<IofusedPrivateQueue>(task);
        }
        if (capture_writes && (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))) {
            const FlatStore::SnapshotWriteResult result =
                task.scatter          ? xshard_snapshot_prepare(*task.scatter, op, shard)
                : xshard_is_local(op) ? xshard_local_snapshot_prepare(op, shard)
                                      : snapshot_prepare_plain_write(op, shard);
            if (result == FlatStore::SnapshotWriteResult::Pending) return false;
            if (result == FlatStore::SnapshotWriteResult::Error) {
                snapshot_manager_->fail(snapshot_epoch_, "snapshot pre-image serialization failed");
                return false;
            }
        }
        if (ran) *ran = true;
        if (!execute_resumed<IofusedPrivateQueue>(task)) return false;
        shard.publish_size();
        return true;
    }

    // A plain write that meets the capture waits for its pre-image in its shard's backlog, and
    // later plain tasks queue behind it. A later EXEC or cross-shard part on that shard joins the
    // same backlog too, which drains in arrival order: run around it, a connection's MGET/EXEC
    // read the value before its own earlier write, and its later MSET was overwritten by the
    // earlier SET. Ownerless tasks carry no connection order.
    bool snapshot_backlog_holds(const Task& task) {
        if (!task.client || task.shard < 0) return false;
        auto& queue = snapshot_backlogs_[static_cast<uint32_t>(task.shard)];
        if (queue.empty()) return false;
        queue.push_back(task);
        return true;
    }

    template <bool IofusedPrivateQueue = false>
    void schedule_snapshot_task(const Task& task) {
        if (multi_task_tagged(task)) {
            // A client transaction part keeps the suffix order of a pending scatter part too, as
            // exec_batch already does outside a capture: a plain write held in ordered_deferred_
            // below must not be read around by the same connection's later EXEC.
            if (task.client && !xshard_retries_.empty()) {
                ordered_deferred_.push_back(task);
                return;
            }
            if (snapshot_backlog_holds(task)) return;
            execute<IofusedPrivateQueue>(task);
            return;
        }
        if (!task.client) {
            execute<IofusedPrivateQueue>(task);
            return;
        }
        // A bounded scatter continuation is still the oldest task on this owner.  Holding later
        // work here preserves the queue-order RYOW argument without installing a conn barrier for
        // KEYS.  Snapshot-gated scatter writes use the same ordering hold while Pending.
        if (!xshard_retries_.empty()) {
            ordered_deferred_.push_back(task);
            return;
        }
        if (task.scatter) {
            if (Parts parts; open_unit(task, parts)) {
                // The parts take the place of the unit. If one is refused, the rest stays ahead of all
                // that waits here: it came later, and a read among it can be for a key of the rest.
                Task part = task;
                while (xshard_retries_.empty() && parts.next(part))
                    schedule_snapshot_task<IofusedPrivateQueue>(part);
                while (parts.n > parts.at) {
                    part.shard = static_cast<int16_t>(parts.shards[--parts.n]);
                    ordered_deferred_.push_front(part);
                }
                return;
            }
            if (snapshot_backlog_holds(task)) return;
            execute_or_retry<IofusedPrivateQueue>(task, true, false);
            return;
        }
        const Op& op = task.client->rob().at(task.op_id);
        const int32_t sid = task.shard >= 0 ? task.shard : op.shard;
        auto& queue = snapshot_backlogs_[static_cast<uint32_t>(sid)];
        if (!queue.empty() || !execute_snapshot_task<IofusedPrivateQueue>(task, true))
            queue.push_back(task);
    }

    template <bool IofusedPrivateQueue = false>
    uint32_t service_snapshot_backlogs(uint32_t budget, bool capture_writes = true) {
        uint32_t n = 0;
        for (Shard* shard : self_->shards()) {
            auto& queue = snapshot_backlogs_[static_cast<uint32_t>(shard->id())];
            while (budget && !queue.empty()) {
                if (!execute_snapshot_task<IofusedPrivateQueue>(queue.front(), capture_writes))
                    break;
                queue.pop_front();
                budget--;
                n++;
            }
            if (!budget) break;
        }
        return n;
    }

    template <uint32_t BatchOps = kGenthreadExBatchOps, bool IofusedPrivateQueue = false>
    uint32_t drain_tasks_snapshot(bool unmasked = false) {
        // Bound each producer to one quantum. During capture, atomic_collapse cannot clean
        // pending MVCC entries, so hot-key write walks grow until snapshot_control_pass advances
        // capture between drains. An always-refilled lane must not monopolize the owner and
        // starve that progress, other producers or EXEC/WATCH/group retries. A capped lane is
        // re-flagged for the next pass. Split owners without a snapshot use the same producer bound.
        auto take = [&](const Task& task) {
            refresh_command_clock();
            schedule_snapshot_task<IofusedPrivateQueue>(task);
        };
        bool hit_bound = false;
        const uint32_t n =
            unmasked ? self_->drain_tasks_unmasked_capped<IofusedPrivateQueue, BatchOps>(take,
                                                                                         &hit_bound)
                     : self_->drain_tasks_capped<IofusedPrivateQueue, BatchOps>(take, &hit_bound);
        self_->sig().ops += n;
        // Retire at least as many deferred Tasks as this drain can add, plus one batch of old debt;
        // otherwise a saturated post-capture owner could remain in Draining forever.
        return n + service_snapshot_backlogs<IofusedPrivateQueue>(BatchOps + n);
    }

    // Keep exact-operation lifetime bookkeeping out of the batch-average arm.
    // It must not change the pipelined fast loop's register allocation.
    template <bool IofusedPrivateQueue = false>
    __attribute__((noinline, cold)) void exec_batch_exact(const Task* batch, uint32_t n,
                                                          const SlowlogArm& arm, int64_t now_ms) {
        if (slowlog_state_.escalate_batches) slowlog_state_.escalate_batches--;
        for (uint32_t i = 0; i < n; i++) {
            Client* client = batch[i].client;
            const uint64_t started = i ? now_ns() : shared_start();
            SlowlogTiming timing(client ? &client->rob().at(batch[i].op_id) : nullptr,
                                 client ? client->id() : 0, self_->id(), started, now_ms, arm);
            const bool ok = execute_timed<IofusedPrivateQueue>(batch[i]);
            // The last owner records after the commit, before publishing Done.
            // Fast operations copy no argv and acquire no identity reference.
            flush_xshard_commits_timed();
            if (ok) continue;
            xshard_retries_.push_back(batch[i]);
            for (uint32_t j = i + 1; j < n; j++) ordered_deferred_.push_back(batch[j]);
            return;
        }
    }

#if !TOMO_STRICT_BUILD && !defined(TOMO_LONG_YIELD_ARM_ALL_CONTROL)
    // Consume only an uninterrupted prefix of a real gather. The owner turn has
    // already fixed the FIFO, service budget and quiescence boundaries.
    // A special member hands the entire remaining suffix to execute().
    [[gnu::noinline]] uint32_t execute_points(const Task* tasks, uint32_t n) {
        auto* service = cost_batch_;
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if (test_after_done_) return 0;
#endif
        if (!service || !service->report || cost_exclusion_ != Exclusion::None ||
            read_local_enabled() || maxmemory_enabled_ || aof_manager_ || owner_debt_pending() ||
            srv_->handoff_sealed(self_->id()) || srv_->txn_retry_held() ||
            !srv_->reorder_learning())
            return 0;
        auto* account = pull::local;
        if (account && account->data().shards.empty()) account = nullptr;
        if (account && !account->measuring()) return 0;
        const auto owner = self_->id();
        auto& worker = srv_->reorder_learning()->workers[owner];
        Server::ClientWorkScope client_work(*srv_, owner);
        // Every member of a run is a plain command of its own connection: a reader among them may
        // ask for slices (cmd/long_yield.h). It says so by an exception, which costs a run without
        // a long read nothing.
        struct PlainRun {
            PlainRun() { long_yield_hook.run = true; }
            ~PlainRun() { long_yield_hook.run = false; }
        } plain_run;
        uint32_t i = 0;
        while (i < n) {
            // No draws can fall in this prefix. End *before* the next
            // selection, so the shared sampler retains its exact position.
            uint32_t begin = i, first_shard = 0;
            const auto stop = i + std::min(n - i, worker.sampler.before_draw());
            bool mixed = false;
            auto charge = [&] {
                if (begin == i) return;
                const auto count = i - begin;
                if (!worker.sampler.consume_misses(count)) [[unlikely]]
                    broken_account(tasks[begin].client);
                worker.starts += count;
                if (account) account->starts(first_shard, count, mixed);
                service->eligible += count;
                service->running = false;
            };
            for (;;) {
                const auto& task = tasks[i];
                if (!task.client || task.op_id == UINT64_MAX || task.shard >= 0 || task.scatter ||
                    task.cost_resumed()) {
                    charge();
                    return i;
                }
                auto& op = task.client->rob().at(task.op_id);
                const unsigned cell = cost::shape(op);
                bool along = false;
                // A sample can promote this very shape, or open its examination, in
                // which every service is timed. Tracking, tripwire
                // and routing can change remotely. Never dereference a
                // shard before checking the physical owner.
                if (!plain_point(op.spec, op.argc()) || op.atomic_hazard() || op.has_attachment() ||
                    op.shard < 0 || cost::mandatory(*op.spec) ||
                    (!worker.table.plain(cell) && !(along = worker.table.along(cell))) || atomic_tripwire_enabled() ||
                    srv_->climon_armed() || srv_->worker_of_shard(op.shard) != owner) {
                    charge();
                    return i;
                }
                const unsigned sid = op.shard;
                auto& sh = srv_->shard(sid);
                if (sh.has_blocking_waiters() || sh.has_watches() ||
                    sh.store().atomic_has_records() || sh.store().maxmemory_enabled()) {
                    charge();
                    return i;
                }
                sh.set_cached_now_ms(cached_now_ms_);
                // True: a long read was found and the run ends after this member.
                auto dispatch = [&](MemberSample* sample = nullptr) {
                    sh.note_execution(self_->domain());
                    self_->note_command(op.spec->id);
                    try {
                        op.spec->handler(sh, op);
                    } catch (const LongRead&) {
                        // The first slice runs now. If more is left, the reply and Done belong to
                        // the list of continuations, and a sample goes with them.
                        if (plain_capture(task, op)) {
                            if (sample) sample->suspend(long_yield_pending_->newest->ticket);
                            return true;
                        }
                        op.state.store(OpState::Done, std::memory_order_release);
                        notify_sender(task.client);
                        return true;
                    }
                    if (op.spec->flags & CmdFlags::Write) note_moved(sid);
                    op.state.store(OpState::Done, std::memory_order_release);
                    notify_sender(task.client);
                    return false;
                };
                if (i == stop) {
                    charge();
                    // Use the actual ticket, both member clocks, and the
                    // normal completion edge, including the balancer and promotion.
                    auto sample = sample_dispatch(task, op);
                    const bool long_read = dispatch(&sample);
                    ++i;
                    if (long_read) return i;
                    break;
                }
                if (i == begin) {
                    if (!service->eligible) service->begin();
                    service->running = true;
                    first_shard = sid;
                } else
                    mixed |= first_shard != sid;
                if (along) [[unlikely]] note_long(worker.table, cell, task, op);
                // The capture closed the clock of the batch. Hand the rest to execute().
                if (dispatch()) {
                    ++i;
                    charge();
                    return i;
                }
                if (++i == n) {
                    charge();
                    return n;
                }
            }
        }
        return i;
    }
#endif

    // The unarmed loop and the two-clock slowlog screen use identical
    // starts, suffix ownership and completion counts. Exact timing and
    // latency histograms continue to bracket each command individually.
    template <bool IofusedPrivateQueue>
    uint32_t execute_gather(const Task* batch, uint32_t n) {
        uint32_t i = 0;
#if !TOMO_STRICT_BUILD && !defined(TOMO_LONG_YIELD_ARM_ALL_CONTROL)
        if (n > 1) i = execute_points(batch, n);
#endif
        for (; i < n; ++i) {
            if (execute<IofusedPrivateQueue>(batch[i])) continue;
            xshard_retries_.push_back(batch[i]);
            for (uint32_t j = i + 1; j < n; ++j) ordered_deferred_.push_back(batch[j]);
            break;
        }
        return i;
    }

    // The armed slow-log arm. Out of line and cold-marked so its register pressure and its clock
    // calls never reach the disabled batch loop above.
    //
    // TWO MODES. Normal mode brackets the whole batch with two now_ns() reads. A batch of ONE op
    // gives that op's exact duration, which is every command on an unpipelined connection. A batch
    // of many that overruns cannot be attributed retroactively -- the ops already ran -- so it
    // arms per-op timing for the next kSlowlogEscalateBatches batches instead, and the recurrence
    // is timed exactly. This is the documented divergence from redis, which times every command.
    //
    template <bool IofusedPrivateQueue = false>
    __attribute__((noinline, cold)) static void exec_batch_timed(ExLoop* loop, const Task* batch,
                                                                 uint32_t n) {
        // The caller holds the client work scope: a pass, a sweep, or the service of held reads
        // (learn_exec_batch_prefetched). What is recorded here is read after a command is done.
        const SlowlogArm arm = loop->slowlog_arm_;
        const int64_t now_ms = loop->cached_now_ms_;
        slowlog_note_batch_timed(loop->self_->id());
        // Earlier service queues in this outer pass are not part of this batch's timing sample.
        // If there are any, a reading from before them is no start of this batch either.
        if (loop->xshard_commit_pending_) {
            loop->flush_xshard_commits();
            if (cost_batch_) cost_batch_->offer = 0;
        }

        if (loop->slowlog_state_.escalate_batches || n == 1) {
            loop->template exec_batch_exact<IofusedPrivateQueue>(batch, n, arm, now_ms);
            return;
        }

        const uint64_t started = shared_start();
        const uint32_t executed = loop->template execute_gather<IofusedPrivateQueue>(batch, n);
        loop->flush_xshard_commits();
        const uint64_t ended = now_ns();
        const uint64_t elapsed = ended - started;
        // The reading that ends the batch for the slow log ends it for cost learning and for the
        // drain as well: the batch of exec_batch_body would read the clock again right here.
        if (cost_batch_) cost_batch_->close(ended);
        // The screen is per-op-average, not whole-batch: a full batch of ordinary commands must
        // not look like one slow command just because there were 32 of them.
        const uint64_t threshold_ns =
            arm.slowlog_us >= 0 ? static_cast<uint64_t>(arm.slowlog_us) * 1000 : UINT64_MAX;
        const uint64_t latency_ns =
            arm.latency_ms ? static_cast<uint64_t>(arm.latency_ms) * 1000000 : UINT64_MAX;
        const uint64_t bar = std::min(threshold_ns, latency_ns);
        if (executed && bar != UINT64_MAX && elapsed / executed >= bar) {
            loop->slowlog_state_.escalate_batches = kSlowlogEscalateBatches;
            slowlog_note_escalation();
        }
    }

    // Ask for all that a batch of plain commands is going to wait for before any of it runs, so that
    // the trips to memory overlap: the table slots, then the objects they name, then the values that are
    // read or written over, the way to expanded hashes and to a deadline's entry. A command takes several hundred instructions, more than
    // a core looks ahead, so without this every command waits for its own object. (SET of 256 bytes
    // at depth 32, 4 million keys: 150 of 2,030 cycles.) With all data in the caches it costs
    // nothing that can be measured.
    //
    // Ownership checks match execution: not even a hint may look into a table that has left.
    __attribute__((noinline, flatten)) void prefetch_owner_batch(const Task* batch, uint32_t n) {
#ifdef TOMO_OWNER_PREFETCH_WITNESS
        TOMO_OWNER_PREFETCH_WITNESS();
#endif
        struct Wanted {
            const FlatStore* store;
            uint64_t hash;
            const KvObj* object;
            bool value, write, rows;  // the value of a string is read or, by SET, written over
        } wanted[rounds::width];
        const auto* const whole = g_hot_command_specs.hgetall;
        const auto* const over = g_hot_command_specs.set;
        for (uint32_t i = 0; i < n;) {
            uint32_t used = 0;
            for (; i < n && used < rounds::width; ++i) {
                if (!batch[i].client || batch[i].scatter || batch[i].op_id == UINT64_MAX) continue;
                const Op& op = batch[i].client->rob().at(batch[i].op_id);
                const int32_t shard = batch[i].shard >= 0 ? batch[i].shard : op.shard;
                if (shard < 0 || srv_->worker_of_shard(shard) != self_->id() ||
                    (op.spec->flags & (CmdFlags::CursorShard | CmdFlags::RandomShard)))
                    continue;
                auto& want = wanted[used++];
                want.store = &srv_->shard(shard).store();
                want.hash = op.hash;
                want.write = op.spec->flags & CmdFlags::Write;
                want.value = !want.write || op.spec == over;
                want.rows = whole && op.spec->id == whole->id;
                want.store->prefetch(op.hash);
            }
            for (uint32_t k = 0; k < used; ++k)
                wanted[k].object = wanted[k].store->prefetch_object(wanted[k].hash);
            struct {
                const HashVal* value;
                bool rows;
            } hashes[rounds::width];
            struct {
                const FlatStore* store;
                uint64_t hash;
                const void* at;
            } dated[rounds::width];
            uint32_t left = 0, dates = 0;
            for (uint32_t k = 0; k < used; ++k) {
                const auto& want = wanted[k];
                if (want.write && want.store->calendar_ahead(want.object))
                    dated[dates++] = {want.store, want.hash, nullptr};
                if (!want.object) continue;
                if (want.object->encoding() != Enc::Extern) {
                    if (want.value) FlatStore::prefetch_embedded_value(want.object, want.write);
                } else if (want.object->is_type(Type::Hash)) {
                    const auto* const value = static_cast<const HashVal*>(
                        static_cast<const CompactValue*>(want.object->external_ptr()));
                    __builtin_prefetch(value, 0, 3);
                    __builtin_prefetch(reinterpret_cast<const char*>(value) + 64, 0, 3);
                    hashes[left++] = {value, want.rows};
                }
            }
            for (uint32_t step = 0; left; ++step) {
                const uint32_t n_hashes = std::exchange(left, 0);
                for (uint32_t k = 0; k < n_hashes; ++k)
                    if (hash_prefetch(*hashes[k].value, step, hashes[k].rows))
                        hashes[left++] = hashes[k];
            }
            for (uint32_t step = 0; dates; ++step) {
                const uint32_t n_dates = std::exchange(dates, 0);
                for (uint32_t k = 0; k < n_dates; ++k)
                    if (dated[k].store->ask_calendar(dated[k].hash, step, dated[k].at))
                        dated[dates++] = dated[k];
            }
        }
    }

    // Returns how many tasks it has asked for. The rest comes when these have run: more at once would
    // push the first ones out of the nearest cache again. It asks whatever the size of the data is. What
    // lies in the caches already is found at once, and asking for it costs no time that could be measured
    // (8 workers, 8,000 keys of 256 bytes: MGET of 8 keys +1%, MSET +2%). A shard of less than 1,024 keys
    // was left out before, on every machine and for every size of value.
    __attribute__((noinline)) uint32_t prefetch_weave_batch(const Task* batch, uint32_t n,
                                                            bool plain = true) {
        return xshard_prefetch_weave(batch, n, self_->id(), *srv_, plain, owner_prefetch_enabled(n));
    }
    bool owner_prefetch_enabled(uint32_t n) const {
        return n > 1 && (!slowlog_armed_ || !slowlog_state_.escalate_batches);
    }

    // The counts of a shard (keys, bytes, deadlines, evictions, rows per database) lie on about ten
    // cache lines that a read has no use for. So a batch publishes the shards that its tasks may
    // have changed, and a batch of reads publishes nothing. Whatever changes without a task (a
    // sweep, a deadline, a late release) is found by the walk over all shards, once a millisecond.
    static bool may_move(const CommandSpec& spec) {
        return (spec.flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) || cost::mandatory(spec);
    }
    void note_moved(uint32_t sid) { moved_[sid / 64] |= uint64_t{1} << (sid % 64); }
    void publish_moved() {
        if (FlatStore::key_left || published_ms_ != cached_now_ms_) {
            FlatStore::key_left = false;
            published_ms_ = cached_now_ms_;
            moved_ = {};
            for (Shard* sh : self_->shards()) sh->publish_size();
            return;
        }
        for (uint32_t word = 0; word < moved_.size(); ++word)
            for (uint64_t bits = std::exchange(moved_[word], 0); bits; bits &= bits - 1) {
                const uint32_t sid = word * 64 + static_cast<uint32_t>(__builtin_ctzll(bits));
                // A shard that has left publishes at its new owner.
                if (srv_->worker_of_shard(sid) == self_->id()) srv_->shard(sid).publish_size();
            }
    }

    // Consume a complete prefetched batch in its selected order. Both ordinary drain and
    // R7 submit whole batches here; completion notification ends before the
    // per-batch shard-size publication and atomic cleanup below.
    template <bool IofusedPrivateQueue = false>
    void exec_batch_body(const Task* batch, uint32_t n) {
        // All tasks in this batch were dequeued before this sample. Keep it
        // fixed throughout each command/script; MULTI and scatter retain their
        // operation-wide pins. Later local reads inherit this newer pass value.
        refresh_command_clock();
        {
            // Completion notification is coalesced over this loop and flushed when the scope
            // closes -- before the publish and reclamation work below, so the io is not made to
            // wait on either.
            NotifyBatchScope notify_batch(this);
            CostBatch service(*this, n, batch);
            service.offer = std::exchange(unit_start_ns_, 0);
            // THE ENTIRE DISABLED-FEATURE COST OF SLOWLOG/LATENCY: one predicted-false branch
            // here, once per batch of up to kExecBatch ops. No clock is read and the recorder is
            // not linked into this loop at all. The armed body is out of line in
            // exec_batch_timed().
            if (__builtin_expect(slowlog_armed_, false)) {
                timed_batch_(this, batch, n);
            } else {
                execute_gather<IofusedPrivateQueue>(batch, n);
            }
        }
        publish_moved();
        // Atomic backlog work shares the owner turn with other maintenance.
    }

    // Plain commands have had their lines asked for (prefetch_owner_batch). A command over several keys,
    // a script or an EXEC names many at once. Without help it waits for each: 480 cycles for the object
    // of every key of an MSET or an MGET, with 300 MB of values.
    template <bool IofusedPrivateQueue>
    __attribute__((noinline)) void exec_batch_weave(const Task* batch, uint32_t n) {
        bool wanted = false;
        for (uint32_t i = 0; i < n && !wanted; ++i)
            wanted = batch[i].scatter && batch[i].client && batch[i].op_id != UINT64_MAX;
#if TOMO_STRICT_BUILD
        constexpr bool plain = true;  // for their change marks and version indexes
#else
        constexpr bool plain = false;
#endif
        while (n) {
            if (!xshard_retries_.empty()) {
                for (uint32_t i = 0; i < n; ++i) ordered_deferred_.push_back(batch[i]);
                return;
            }
            const uint32_t covered = wanted ? prefetch_weave_batch(batch, n, plain) : n;
            exec_batch_body<IofusedPrivateQueue>(batch, covered);
            batch += covered;
            n -= covered;
        }
    }
    template <bool IofusedPrivateQueue = false>
    void exec_batch_prefetched(const Task* batch, uint32_t n) {
        if (!xshard_retries_.empty()) {
            for (uint32_t i = 0; i < n; ++i) ordered_deferred_.push_back(batch[i]);
            return;
        }
        // A single task has nothing to overlap with, unless it is a unit (execute_unit).
        if (n < 2)
            exec_batch_body<IofusedPrivateQueue>(batch, n);
        else
            exec_batch_weave<IofusedPrivateQueue>(batch, n);
    }

    // Whole-batch prefetch follows the gathered FIFO order.
    template <bool IofusedPrivateQueue = false, size_t BatchOps>
    void exec_batch(Task (&batch)[BatchOps], uint32_t n) {
        // Deferral first: skip wasted prefetch on the rare retry path.
        if (!xshard_retries_.empty()) {
            for (uint32_t i = 0; i < n; i++) ordered_deferred_.push_back(batch[i]);
            return;
        }
        if (__builtin_expect(owner_prefetch_enabled(n), false)) {
            prefetch_owner_batch(batch, n);
            exec_batch_prefetched<IofusedPrivateQueue>(batch, n);
            return;
        }
        exec_batch_prefetched<IofusedPrivateQueue>(batch, n);
    }

    wblat::SlowScope wb_slow_scope(bool heavy) {
        return wblat::SlowScope(heavy ? srv_->wb_group_thread(self_->id()) : nullptr, heavy, [&] {
            flush_notify_batch();
            wblat::wake_slow_waiters(*srv_, *self_, handoff_ring());
            if (handoff_ring().completion_service_needed()) handoff_ring().submit_and_reap();
        });
    }

#if TOMO_STRICT_BUILD
    // Even an in-place read has a context. Records that appeared since publication
    // use the same current execution cut; the publication stamp only pins history.
    struct StrictReadContext {
        FlatStore& store;
        uint64_t saved_epoch, saved_origin;
        bool bound;
        StrictReadContext(FlatStore& store, Server& server, const Op& op, uint64_t origin)
            : store(store),
              saved_epoch(store.atomic_read_epoch()),
              saved_origin(store.atomic_read_origin_conn_id()),
              bound(!(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) ||
                    (strict_row_bits(*op.spec) & kStrictRowPfcount)) {
            if (bound) {
                const auto now = server.atomic_snapshot();
                store.atomic_set_read_context(op.has_read_cut() ? op.read_cut(now) : now, origin);
            }
        }
        ~StrictReadContext() {
            if (bound) store.atomic_set_read_context(saved_epoch, saved_origin);
        }
    };
#endif

    // One task is posted for all that a command has to do on this worker (xshard_open_unit). Here it is
    // opened: a part for each shard. The first part that need not wait goes through execute() and takes
    // the others along, under one sample and one completion. Whoever has to wait is parked by itself.
    bool open_unit(const Task& t, Parts& parts) {
        if (!t.client || t.op_id == UINT64_MAX || multi_task_tagged(t) ||
            t.client->rob().at(t.op_id).has_blocking_state())
            return false;
        parts.n = xshard_open_unit(*srv_, t, self_->id(), parts.shards, parts.moved);
        return parts.n;
    }
    // False: the task is one part and nothing has been done.
    template <bool IofusedPrivateQueue, bool Timed, bool LatencyTracking>
    [[gnu::noinline]] bool execute_unit(const Task& t) {
        Parts parts;
        if (!open_unit(t, parts)) return false;
        if (!cost_batch_ ||
            cost_batch_->width == 1) {  // nobody has asked for its keys (exec_batch_weave)
            Task ask[rounds::width];
            const uint32_t n = std::min<uint32_t>(parts.n, rounds::width);
            for (uint32_t i = 0; i < n; ++i) {
                ask[i] = t;
                ask[i].shard = static_cast<int16_t>(parts.shards[i]);
            }
            prefetch_weave_batch(ask, n, false);
        }
        for (Task part = t; parts.next(part);) {
            Parts* const others = parts.moved ? nullptr : &parts;
            const bool done = [&] {
                if constexpr (LatencyTracking)
                    return execute_latency<IofusedPrivateQueue>(part, others);
                else if constexpr (Timed)
                    return execute_timed<IofusedPrivateQueue>(part, others);
                else
                    return execute_part<IofusedPrivateQueue>(part, others);
            }();
            // Only a walk over a whole shard and a change of the keyspace come back.
            if (!done) std::abort();
        }
        return true;
    }
    // Parks the parts that have to wait. The rest can go on now, and nothing in this visit changes that.
    [[gnu::noinline]] void park_waiting(const Task& t, Op& op, Parts& parts) {
        uint32_t kept = parts.at;
        Task part = t;
        for (uint32_t i = parts.at; i < parts.n; ++i) {
            part.shard = static_cast<int16_t>(parts.shards[i]);
#if TOMO_STRICT_BUILD
            if (strict_gate_or_park(part)) continue;
#endif
            Shard& sh = srv_->shard(part.shard);
            sh.set_cached_now_ms(cached_now_ms_);
            if (__builtin_expect(atomic_tripwire_enabled(), false))
                xshard_tripwire_fragment_begin(part, sh, op);
            if (has_parked_predecessor(part, op, part.shard) ||
                xshard_task_should_defer(*srv_, sh, part, op)) {
                cost_gap();
                park_atomic_task(part);
                continue;
            }
            parts.shards[kept++] = parts.shards[i];
        }
        parts.n = kept;
    }
    // What a part does on its shard. Defer: nothing yet, it has to wait.
    template <bool LatencyTracking>
    [[gnu::always_inline]] ScatterTaskResult run_part(const Task& part, Shard& sh, Op& op,
                                                      bool moves) {
        const ScatterTaskResult result = [&] {
            if constexpr (LatencyTracking)
                return sh.has_watches() ? latency_watch_execute(part, sh, op, self_->id())
                                        : latency_xshard_execute(part, sh, op, self_->id());
            else
                return sh.has_watches() ? watch_execute_scatter(part, sh, op, self_->id())
                                        : xshard_execute(part, sh, op, self_->id());
        }();
        if (result != ScatterTaskResult::Complete) return result;
        if (__builtin_expect(sh.has_blocking_waiters(), false))
            blocking_scatter_mutation_published(part, sh, op);
        if (__builtin_expect(aof_manager_ != nullptr, false)) {
            AofOwnerContext context{self_->id(), &ring_, &self_->sig(), part.client->id()};
            xshard_aof_emit(part, sh, op, context);
        }
        if (moves) sh.publish_keys();
        return result;
    }
    template <bool LatencyTracking>
    [[gnu::noinline]] void run_others(const Task& t, Op& op, Parts& parts, bool moves) {
        const bool writes = op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite);
        uint32_t done = 0;
        Task part = t;
        while (parts.next(part)) {
            Shard& sh = srv_->shard(part.shard);
            announce_task(sh, op, moves);
#if TOMO_STRICT_BUILD
            StrictReadContext strict_read_context(sh.store(), *srv_, op, t.client->id());
#endif
            sh.note_execution(self_->domain());
            if (__builtin_expect(srv_->climon_armed() & Server::kClimonTracking, false))
                tracking_observe_read(sh, op);
            if (__builtin_expect(sh.has_blocking_waiters(), false) && writes)
                blocking_before_replacement(part, sh, op);
            const auto result = run_part<LatencyTracking>(part, sh, op, moves);
            if (result == ScatterTaskResult::Retry) std::abort();
            if (result == ScatterTaskResult::Defer) park_atomic_task(part, true);
            // A long read of this shard's keys goes on in slices, and ends by itself (scatter_part_done).
            else if (result != ScatterTaskResult::Paused || !scatter_capture(part, op, true))
                ++done;
        }
        if (done) xshard_parts_done(*srv_, t, self_->id(), done);
    }

    // Execute/transfer one Task on its current owner; see ex_execute.inc for the full contract
    // and phases. true includes queued/parked work; false requires caller-owned retry and suffix
    // ordering. Done uses release.
    template <bool IofusedPrivateQueue = false>
    bool execute(const Task& t) {
        constexpr bool Timed = false;
        constexpr bool LatencyTracking = false;
        constexpr bool Yielding = false;
        constexpr Parts* others = nullptr;
#include "ex_execute.inc"
    }
    // The same for a part of a unit, so that no plain command asks whether it is one.
    template <bool IofusedPrivateQueue>
    [[gnu::noinline]] bool execute_part(const Task& t, Parts* others) {
        constexpr bool Timed = false;
        constexpr bool LatencyTracking = false;
        constexpr bool Yielding = false;
#include "ex_execute.inc"
    }

    // Same ownership, retry and release-Done contract as execute. This cold specialization
    // completes exact slowlog timing before handing completion to persistence or the IO owner.
    template <bool IofusedPrivateQueue = false>
    __attribute__((noinline, cold)) bool execute_timed(const Task& t, Parts* others = nullptr) {
        constexpr bool Timed = true;
        constexpr bool LatencyTracking = false;
        constexpr bool Yielding = false;
#include "ex_execute.inc"
    }

#include "ex_long_yield.inc"

    template <bool IofusedPrivateQueue = false>
    __attribute__((noinline, cold)) bool execute_latency(const Task& t, Parts* others = nullptr);
    __attribute__((noinline, cold)) static void exec_batch_latency(ExLoop* loop, const Task* batch,
                                                                   uint32_t n);
    using TimedBatch = void (*)(ExLoop*, const Task*, uint32_t);
    static inline thread_local constinit
        __attribute__((tls_model("local-exec"))) TimedBatch timed_batch_ = exec_batch_timed<false>;

    __attribute__((noinline, cold)) bool execute_resumed_latency(const Task& task);
    template <bool IofusedPrivateQueue = false>
    __attribute__((always_inline)) bool execute_resumed(const Task& task) {
        pass_now_ms();
        if (__builtin_expect(slowlog_arm_.latency_tracking, false))
            return execute_resumed_latency(task);
        return execute<IofusedPrivateQueue>(task);
    }

    // Snapshot preimage preparation may return before a fragment has begun.
    // Preserve the distinction through as many rotations as it needs.
    template <bool IofusedPrivateQueue>
    void execute_or_retry(const Task& task, bool snapshot, bool ran) {
        pull::Retry account_retry(&task, ran);
        if (snapshot) {
            if (!execute_snapshot_task<IofusedPrivateQueue>(task, true, &ran))
                xshard_retries_.push_back(task, ran);
        } else if (!execute_resumed<IofusedPrivateQueue>(task)) {
            xshard_retries_.push_back(task);
        }
    }

    // A deferred FLUSH closes the inbox. A saved prefix cannot finish
    // (or receive another maintenance grant) until this retry can run.
    // Charge at most one prerequisite to the outer retry itself. Neither
    // the saved fronts nor the rotation of budgeted classes is changed.
    bool advance_flush_dependency(int sid, const Op& command) {
        auto& m = srv_->fused_drain_budget(self_->id()).sweep->maintenance;
        if (!m.saved || m.depth != 1 || sid < 0 || !xshard_flush_command(command) ||
            srv_->worker_of_shard(sid) != self_->id())
            return false;
        auto& shard = srv_->shard(sid);
        auto& store = shard.store();
        if (!store.flush_busy()) return false;
        const bool destroy = store.reclaim_due();
        if (read_local_enabled() && (!destroy || m.flush_grace_turn) &&
            !read_local_impl().deferred.empty()) {
            m.flush_grace_turn = false;
            return read_local_impl().deferred.drain_ready(1);
        }
        if (!destroy) return false;
        m.flush_grace_turn = true;
        if (!store.reclaim_step()) return false;
        shard.publish_size();
        return true;
    }

    template <bool IofusedPrivateQueue = false>
    __attribute__((noinline)) uint32_t service_xshard_retries() {
        if (xshard_retries_.empty()) return 0;
        const Task task = xshard_retries_.front();
        xshard_retries_.pop_front();
        if (task.scatter && task.client)
            advance_flush_dependency(task.shard, task.client->rob().at(task.op_id));
        execute_or_retry<IofusedPrivateQueue>(
            task, snapshot_owner_state_ != SnapshotOwnerState::None, pull::started(task));
        return 1;  // one bounded KEYS pass (or one snapshot-gate attempt) per executor iteration
    }

    // Four two-key EXECs amortize a prefix collapse against eight-record walks.
    // Only transaction completion reaches this helper; ordinary command paths
    // do not acquire a cleanup clock/floor or update per-operation cleanup state.
    __attribute__((noinline)) void reclaim_multi_prefix(Shard& shard) {
        if (shard.store().atomic_live_records() < 8) return;
        const uint64_t cutoff = srv_->atomic_snapshot();  // must precede floor
        const uint64_t floor = srv_->atomic_read_floor();
        if (xshard_cleanup_shard_at(shard, floor, cutoff, 8))
            ++exec1s_counters[self_->id()].eager_collapses;
    }

    // Keep completion bookkeeping inside the transaction branch without
    // extending its result's live range across calls in ordinary dispatch.
    __attribute__((noinline)) MultiTaskResult finish_multi_store(Shard& shard,
                                                                 MultiTaskResult result) {
        if (result == MultiTaskResult::Complete || result == MultiTaskResult::Final)
            reclaim_multi_prefix(shard);
        // Expiry/object-byte statistics may change while the key count stays fixed.
        shard.publish_size();
        return result;
    }

    [[gnu::cold]] [[gnu::noinline]] MultiTaskResult execute_multi_unit(
        const Task& task, Shard& shard, void (*promote)(void*, MultiOwnerRetryNode&)) {
        cost_gap();
        auto wb_slow = wb_slow_scope(!task.client || task.op_id == UINT64_MAX ||
                                     owner_long(task.client->rob().at(task.op_id)));
        const bool measured = task.client && task.op_id != UINT64_MAX;
        auto sample = measured ? sample_dispatch(task, task.client->rob().at(task.op_id), true)
                               : MemberSample{};
        if (measured) sample.resume(multi_owner_retry_node(task).measured);
        AofOwnerContext context{self_->id(), &ring_, &self_->sig()};
        const MultiRetryPromoter promoter{
            this, promote, [](void* loop, const void* token, int32_t sid) {
                static_cast<ExLoop*>(loop)->promote_deferred_writer(token, sid);
            }};
#ifdef TOMO_EXEC1S_DEBUG
        Exec1sVisitScope visits(self_->id());
#endif
        const auto result =
            multi_execute_task_fused(*srv_, task, shard, self_->id(), self_->domain(),
                                     aof_manager_ ? &context : nullptr, &promoter);
        if (multi_task_retry(result)) {
            if (measured)
                sample.wait(multi_owner_retry_node(task).measured);
            else
                sample.censor();
        }
        return result;
    }

    // The blind predicate is owner-local. A shard with records keeps its old fast/rotation
    // policy. For a quiet shard, tell write-back now: there will be no looks to count.
    bool stand_in_line(MultiOwnerRetryNode& node, const Task& task, bool fast) {
        if (node.wait_reason != static_cast<uint8_t>(ExecPollWait::OlderUnit) ||
            !multi_line_wait(task) || srv_->shard(task.shard).store().atomic_may_have_blind_records())
            return false;
        multi_retries_.stand(node, task, fast, srv_->txn_retry_line(task.shard));
        tell_wait(task, true);
        return true;
    }

    __attribute__((noinline)) void queue_fast_multi_retry(const Task& task) {
        auto& node = multi_owner_retry_node(task);
        if (stand_in_line(node, task, true)) return;
        multi_retries_.enqueue(node, task, true);
        // One more turn at once, except for a wait whose end rings: the bell would keep this worker awake.
        if (!node.wait_rings) ring_fused_owner();
    }
    __attribute__((noinline)) void queue_multi_retry(const Task& task) {
        auto& node = multi_owner_retry_node(task);
        if (!stand_in_line(node, task, false)) multi_retries_.enqueue(node, task, false);
    }
    void promote_deferred_writer(const void* token, int32_t sid) {
        if (atomic_deferred_.promote_writer(token, sid))
            srv_->note_txn(self_->id(), TxnCounter::WriterPromotions);
    }
    void promote_multi_retry(MultiOwnerRetryNode& node) {
        multi_retries_.make_runnable(node);
        ring_fused_owner();
    }

#include "ex_txn_chain.inc"

    // A task that goes back to its queue is no work if it waits for a step of another worker
    // (core/step_wait.h). With nothing else to do this worker then sleeps, and the other wakes it.
    // Before that sleep (`all`) check all polled tasks and the events of the third list.
    bool waits_for_steps() const { return !atomic_deferred_.empty() || !multi_retries_.empty(); }
    uint64_t waiting_for_steps() const { return atomic_deferred_.size() + multi_retries_.standing(); }
    uint32_t waits_ended() const { return waits_ended_; }

    // One route and one blind flag per represented shard. Neither test follows a task
    // link. On a change restore just that shard to its old polling policy. A cancellation
    // names the owner, so check its lines once, coalescing all such news. The timer audit
    // deliberately does the same check even if no event was announced.
    [[gnu::noinline]] void service_line_events() {
        const auto owner = self_->id();
        auto& events = srv_->txn_line_events(owner);
        const auto now = events.cancellations.load(std::memory_order_acquire);
        const bool check = std::exchange(events.seen, now) != now ||
                           srv_->idle_stats(owner).audit_state() == IdleStats::Watch;
        for (auto* line = multi_retries_.lines; line;) {
            auto* next = line->next;
            if (srv_->worker_of_shard(line->shard) != owner ||
                srv_->shard(line->shard).store().atomic_may_have_blind_records()) {
                multi_retries_.poll_again(*line);
            } else if (check) {
                for (auto* node = line->head; node;) {
                    auto* after = node->next;
                    if (multi_exec_wait_ready(node->task, owner)) multi_retries_.promote(*node);
                    node = after;
                }
            }
            line = next;
        }
    }

    template <bool IofusedPrivateQueue = false>
    uint32_t service_multi_retries(bool all = false) {
        if (multi_retries_.empty()) return 0;
        if (multi_retries_.lines) {
            service_line_events();
            if (!multi_retries_.count) return 0;
        }
        // Snapshot the fast prefix and reserve this pass's rotation head. Promotions and
        // demotions append behind it, so new readiness cannot extend the captured prefix.
        const bool nested = multi_retries_.chaining;
        multi_retries_.chaining = true;
        const uint32_t fast = multi_retries_.fast_count;
        uint32_t rotate = !multi_retries_.rotation_head ? 0 : all ? multi_retries_.count - fast : 1;
        pull::Row row;
        uint32_t work = 0;
        const auto resume = [&](const Task& task) {
            const auto* node = &multi_owner_retry_node(task);
            task.look();
            pull::Retry account_retry(&task);
            execute_resumed<IofusedPrivateQueue>(task);
            // Its unit can be gone: the address is compared before the node is read.
            // A join already told write-back. Only actual polls train usual_wait_.
            if (node == multi_retries_.joined) return;
            const bool waits =
                node == multi_retries_.fast_tail || node == multi_retries_.rotation_tail;
            work += !(waits && multi_waits_for_step(*node));
            if (waits)
                work += tell_wait(task, all);
            else
                wait_ended(task);
        };
        Task rotation{};
        if (rotate) rotation = multi_retries_.pop(false);
        // Only this owner adds notes or markless tasks. Looking at a waiter
        // adds neither, so an empty boundary stays empty across those looks.
        // Blocking clients can appear elsewhere. Ask about them every time.
        bool clear = false;
        for (uint32_t i = 0; i < fast && multi_retries_.fast_head; ++i) {
            if (!clear || srv_->blocking_waiters())
                clear = service_txn_boundary<IofusedPrivateQueue>();
            if (!multi_retries_.fast_head) break;
            Task& task = multi_retries_.fast_head->task;
            if (!multi_exec_wait_ready(task, self_->id())) {
                task.look();
                if (multi_retries_.fast_head->wait_reason ==
                    static_cast<uint8_t>(ExecPollWait::OlderUnit)) {
                    auto& node = *multi_retries_.fast_head;
                    const Task parked = multi_retries_.pop(true);
                    if (!stand_in_line(node, parked, true)) {
                        multi_retries_.enqueue(node, parked, true);
                        work += tell_wait(parked, all);
                    }
                    continue;
                }
                multi_retries_.rotate_fast();
                work += tell_wait(task, all);
                continue;
            }
            clear = false;
            srv_->note_txn_own(self_->id(), TxnCounter::FastPolls);
            resume(multi_retries_.pop(true));
        }
        // Always advance the rotation too: a fast waiter may depend on it.
        while (rotate) {
            if (multi_exec_wait_ready(rotation, self_->id()))
                resume(rotation);
            else {
                rotation.look();
                auto& node = multi_owner_retry_node(rotation);
                if (!stand_in_line(node, rotation, false)) {
                    multi_retries_.enqueue(node, rotation, false);
                    work += tell_wait(rotation, all);
                }
            }
            if (!--rotate || !multi_retries_.rotation_head) break;
            rotation = multi_retries_.pop(false);
        }
        multi_retries_.chaining = nested;
        work += service_multi_chain<IofusedPrivateQueue>();
        return work;
    }

    // A parked command that has to go on waiting can take as long as somebody else does. The replies
    // before it must not wait for that (wblat::decide), and nobody but this worker knows. It says so when
    // it has nothing else to do (`idle`), or when the command waits for longer than waits take here
    // (usual_wait_). A shorter wait is one with the work under way, and a batch that is cut costs those
    // most who wait for each other. Once for a command: the first of its parts to find that speaks for
    // all. A blocking command has its connection to itself. Returns whether there is something to serve.
    [[gnu::noinline]] uint32_t tell_wait(const Task& task, bool idle) {
        if ((!idle && task.looks() <= usual_wait_) || !task.client || task.op_id == UINT64_MAX)
            return 0;
        Op& op = task.client->rob().at(task.op_id);
        if (op.state.load(std::memory_order_relaxed) != OpState::Free || op.has_blocking_state())
            return 0;
        auto running = OpState::Free;
        if (!op.state.compare_exchange_strong(running, OpState::Waits, std::memory_order_acq_rel))
            return 0;
        notify_sender(task.client);
        return 1;
    }
    // The longest of about the last 32 waits that ended here, in passes: one in so many is longer.
    void wait_ended(const Task& task) {
        usual_wait_ = std::max(task.looks(), usual_wait_ - usual_wait_ / rounds::samples);
        ++waits_ended_;
    }

    // Counters are touched only after a task actually parks, never on the empty path.
    [[gnu::cold]] [[gnu::noinline]] void park_atomic_task(const Task& task, bool ran = false) {
        parked_for_step_ = step_wait_known;
        atomic_deferred_.push_back(
            pull::parked(task, ran || (pull::local && pull::local->retry == &task)));
        srv_->note_txn(self_->id(), TxnCounter::DeferredTasks);
    }

    // Owner-only bounded poll of each connection's parked commands: the oldest, and where that has to go on
    // waiting, one of the younger ones. has_parked_predecessor holds those that share a key with an older one;
    // any other may pass it, as it would have done had it come only now. In strict order a connection's
    // order covers all keys. A failed execution moves to xshard_retries_, and fresh inbox work pauses
    // while that queue is nonempty.
#if TOMO_STRICT_BUILD
    static constexpr bool kParkedPass = false;
#else
    static constexpr bool kParkedPass = true;
#endif
    template <bool IofusedPrivateQueue = false>
    uint32_t service_atomic_deferred(bool all = false) {
#if TOMO_STRICT_BUILD
        const uint32_t strict_work = strict_service_held<IofusedPrivateQueue>();
#else
        constexpr uint32_t strict_work = 0;
#endif
        if (atomic_deferred_.empty()) return strict_work;
        uint32_t work = 0;
        idle_look_ = all;
        size_t rounds = all ? atomic_deferred_.turns(kParkedPass) : 1;
        while (poll_atomic_deferred<IofusedPrivateQueue>(work) && --rounds) {
        }
        return work + strict_work;
    }

    // One turn of every connection. False: such a round is under way.
    template <bool IofusedPrivateQueue>
    bool poll_atomic_deferred(uint32_t& work) {
        if (atomic_deferred_.empty() || !atomic_deferred_.begin_poll()) return false;
        struct Poll {
            AtomicParkedTasks& queue;
            ~Poll() { queue.end_poll(); }
        } poll{atomic_deferred_};
        // Each new connection occupies at least one task in a producer
        // prefix. Bound an inherited rotation by one full set of lanes.
        const auto workers = srv_->nthreads();
        const auto limit = task_lane_slots(workers, srv_->nshards()) * workers;
        const auto budget = std::min<size_t>(limit, atomic_deferred_.connections());
        size_t looked = 0;
        while (looked < budget && atomic_deferred_.poll_pending()) {
            ++looked;
            parked_turn<IofusedPrivateQueue>(work);
        }
        work += atomic_deferred_.poll_pending();
        return true;
    }

    template <bool IofusedPrivateQueue>
    void parked_turn(uint32_t& work) {
        ++exec1s_counters[self_->id()].parked_polls;
        const auto oldest = atomic_deferred_.next_oldest();
        Client* const client = oldest->client;
        if (!look_at_parked<IofusedPrivateQueue>(oldest, work) || !kParkedPass) return;
        if (const auto next = atomic_deferred_.younger(client); next != atomic_deferred_.end())
            look_at_parked<IofusedPrivateQueue>(next, work);
    }

    // One look at a parked task. True: it has to go on waiting. A part of a group is asked for its
    // claims or for those of others only when it runs, so it can be back in the queue after that.
    template <bool IofusedPrivateQueue, typename Place>
    bool look_at_parked(Place parked, uint32_t& work) {
        parked->look();
        const Task task = *parked;
        srv_->note_txn_own(self_->id(), TxnCounter::DeferredPolls);
        Op& op = task.client->rob().at(task.op_id);
        const int32_t shard_id = task.shard >= 0 ? task.shard : op.shard;
        Shard& shard = srv_->shard(shard_id);
        shard.set_cached_now_ms(pass_now_ms());
        // A blocking command has the connection to itself and waits for nothing but room.
        if (!op.has_blocking_state() && (has_parked_predecessor(task, op, shard_id) ||
                                         xshard_task_should_defer(*srv_, shard, task, op))) {
            work += !step_wait_known;
            work += tell_wait(task, idle_look_);
            return true;
        }
        // Out of the indexes before it runs: Done lets the IO retire the slot.
        atomic_deferred_.erase(parked);
        execute_or_retry<IofusedPrivateQueue>(
            task, snapshot_owner_state_ != SnapshotOwnerState::None, pull::started(task));
        const bool waits = atomic_deferred_.newest_is(task);
        work += !(waits && parked_for_step_);
        if (waits)
            work += tell_wait(task, idle_look_);
        else
            wait_ended(task);
        return waits;
    }

    // PROGRAM ORDER AGAINST EVERY PARKED PREDECESSOR, NOT JUST THE DEFERRED ONES.
    // Both queues hold tasks that have been taken off the inbox but have not finished, and both are
    // serviced ahead of a fresh drain, so a younger task from the same connection can reach a shard
    // before an older one that is sitting in either. xshard_retries_ matters as much as
    // atomic_deferred_ because a bounded KEYS walk lives there between passes: service_atomic_
    // deferred() runs first in the loop, so a younger write parked earlier could install a key
    // behind the walker's cursor and be reported by a listing that must not see it yet.
    // Both indexes are empty on any path with no cross-shard atomic window open.
    __attribute__((always_inline)) bool has_parked_predecessor(const Task& task, Op& op,
                                                               int32_t shard_id) {
#if TOMO_STRICT_BUILD
        // Of its own predecessor a task knows that this worker holds it: that one says what it waits for.
        if (strict_gated_ && strict_held_predecessor(task, op, shard_id) != kStrictNone)
            return step_wait_known = true;
#endif
        if (__builtin_expect(atomic_deferred_.empty() && xshard_retries_.empty(), true))
            return false;
        return parked_predecessor_in(atomic_deferred_, task, op, shard_id) ||
               parked_predecessor_in(xshard_retries_, task, op, shard_id);
    }

    __attribute__((noinline)) bool parked_predecessor_in(const AtomicParkedTasks& parked,
                                                         const Task& task, Op& op,
                                                         int32_t shard_id) {
        return step_wait_known = parked.older(task.client, task.op_id, [&](const Task& older) {
            ++exec1s_counters[self_->id()].parked_visits;
            Op& older_op = older.client->rob().at(older.op_id);
            if (!xshard_tasks_share_key(older, older_op, task, op, shard_id)) return false;
            // Either direction is the scan-ordering hold: a walker held behind an older
            // write, or a younger write held behind a walk that is already in flight.
            if (xshard_task_is_whole_owner(older) || xshard_task_is_whole_owner(task))
                self_->note_atomic_scan_hold();
            return true;
        });
    }

    template <uint32_t BatchOps = kGenthreadExBatchOps, bool IofusedPrivateQueue = false>
    uint32_t service_ordered_deferred() {
        uint32_t work = 0;
        while (work < BatchOps && !ordered_deferred_.empty() && xshard_retries_.empty()) {
            const Task task = ordered_deferred_.front();
            ordered_deferred_.pop_front();
            if (snapshot_owner_state_ == SnapshotOwnerState::None) {
                if (!execute_resumed<IofusedPrivateQueue>(task)) xshard_retries_.push_back(task);
            } else {
                schedule_snapshot_task<IofusedPrivateQueue>(task);
            }
            work++;
        }
#if TOMO_STRICT_BUILD
        // The gate poll left its chains indexed while this suffix drained.
        // Give them their turn before fresh input can create another suffix.
        if (work && ordered_deferred_.empty() && strict_has_gated())
            work += strict_service_held<IofusedPrivateQueue>();
#endif
        return work;
    }

    int32_t task_shard(const Task& task) const {
        if (task.shard >= 0) return task.shard;
        if (!task.client) return -1;
        return task.client->rob().at(task.op_id).shard;
    }

    template <bool IofusedPrivateQueue = false>
    bool post_forwarded_task(const Task& task, uint32_t target) {
        const int32_t held = srv_->handoff_held(self_->id());
        if (__builtin_expect(held >= 0, false) && task_shard(task) == held) return false;
        ThreadCtx& destination = srv_->thread(target);
        if (!destination.task_free_slots(self_->id()) && !self_->await_task_room(destination, 1))
            return false;
        return destination.post_task(self_->id(), task, handoff_ring(), self_->sig());
    }

    template <bool IofusedPrivateQueue = false>
    __attribute__((always_inline)) bool forward_stale_task(const Task& task) {
        const int32_t sid = task_shard(task);
        if (sid < 0) return false;
        const uint32_t target = srv_->worker_of_shard(sid);
        if (target == self_->id()) return false;
        cost_gap();  // Forwarding and its queue work never train a preceding prefix.
        // Preserve FIFO for the same physical dependency, even if the
        // consumer pops between the first refusal and a younger forward.
        for (const auto& earlier : stale_tasks_) {
            if (srv_->worker_of_shard(task_shard(earlier)) != target) continue;
            stale_tasks_.push_back(task);
            return true;
        }
        if (!post_forwarded_task<IofusedPrivateQueue>(task, target)) {
            if (stale_tasks_.empty()) self_->task_line().stale_target = target;
            stale_tasks_.push_back(task);
        }
        return true;
    }

    bool post_forwarded_release(const BorrowRelease& release, uint32_t target) {
        if (release.shard == srv_->handoff_held(self_->id())) return false;  // its owner may change
        ThreadCtx& destination = srv_->thread(target);
        return destination.post<Door::Release>(*self_, handoff_ring(), release) == Posted::Yes;
    }

    bool forward_stale_release(const BorrowRelease& release) {
        if (release.shard < 0) std::abort();
        const uint32_t target = srv_->worker_of_shard(release.shard);
        if (target == self_->id()) return false;
        if (!post_forwarded_release(release, target)) stale_releases_.push_back(release);
        return true;
    }

    // Owner-thread retry of refused forwarding, bounded by BatchOps across Tasks and releases.
    // Re-read each route before touching a store. A full destination preserves FIFO debt; a local
    // read fallback must republish at the inbox tail so it cannot pass earlier refused siblings.
    // Pop ownership only after successful handoff or before local execution; never drop a borrow
    // release. Shutdown snapshot holds prevent local task mutation until released.
    template <uint32_t BatchOps = kGenthreadExBatchOps, bool IofusedPrivateQueue = false>
    uint32_t service_stale_forwards() {
        uint32_t work = 0;
        if (__builtin_expect(self_->task_line().waves != nullptr, false) &&
            !snapshot_blocks_tasks())
            work += xshard_resume_posts(*srv_, *self_, ring_);
        const bool had_stale = !stale_tasks_.empty();
        while (!stale_tasks_.empty() && work < BatchOps) {
            const Task task = stale_tasks_.front();
            const int32_t sid = task_shard(task);
            if (sid < 0) std::abort();
            const uint32_t target = srv_->worker_of_shard(sid);
            if (target == self_->id()) {
                if (shutdown_snapshot_blocks_tasks()) break;
                {
                    // A read-local fallback reached this FIFO after its own or an older group
                    // member's SPSC refusal. Executing it directly would jump the older queued
                    // tasks. Retry the tail publication and leave it stale until room exists.
                    if (read_local_enabled() && task.client &&
                        task.client->rob().at(task.op_id).read_local()) {
                        if (!post_forwarded_task(task, target)) break;
                        stale_tasks_.pop_front();
                        work++;
                        continue;
                    }
                }
                stale_tasks_.pop_front();
                if (snapshot_owner_state_ != SnapshotOwnerState::None)
                    schedule_snapshot_task<IofusedPrivateQueue>(
                        task);  // as if it came from the inbox
                else if (!execute_resumed<IofusedPrivateQueue>(task))
                    xshard_retries_.push_back(task);
                work++;
                continue;
            }
            if (!post_forwarded_task<IofusedPrivateQueue>(task, target)) break;
            stale_tasks_.pop_front();
            work++;
        }
        // A yield on the visit limit must still promote the next forward.
        // Recompute its destination after route reconciliation.
        if (had_stale)
            self_->task_line().stale_target =
                stale_tasks_.empty() ? UINT32_MAX
                                     : srv_->worker_of_shard(task_shard(stale_tasks_.front()));
        while (!stale_releases_.empty() && work < BatchOps) {
            const BorrowRelease release = stale_releases_.front();
            const uint32_t target = srv_->worker_of_shard(release.shard);
            if (target == self_->id()) {
                stale_releases_.pop_front();
                srv_->shard(release.shard).store().unborrow(release.ptr);
                work++;
                continue;
            }
            if (!post_forwarded_release(release, target)) break;
            stale_releases_.pop_front();
            work++;
        }
        return work;
    }
    __attribute__((noinline)) void flush_xshard_commits() { flush_xshard_commits_impl<false>(); }
    __attribute__((always_inline)) void flush_xshard_commits_timed() {
        flush_xshard_commits_impl<true>();
    }
    template <bool Timed>
    __attribute__((always_inline)) void flush_xshard_commits_impl() {
        if (__builtin_expect(!xshard_commit_pending_, true)) return;
        // Keep both the queue and its pending-work bit armed. The owner continues servicing
        // CONFIG and foreign work, and cannot park while the test holds these decisions open.
        if (__builtin_expect(srv_->debug_atomic_commit_hold(), false)) return;
        Server::ClientWorkScope client_work(*srv_, self_->id());
        if (aof_manager_) aof_manager_->open_receipts(self_->id());  // the decisions become visible
        const auto flush = [] {
            if constexpr (Timed)
                return xshard_flush_commits_timed;
            else
                return xshard_flush_commits;
        }();
        flush(*srv_, *self_, ring_, this, [](void* context, Client* client) {
            static_cast<ExLoop*>(context)->notify_sender(client);
        });
        xshard_commit_pending_ = false;
    }

    // Tell this client's io thread it has completed ops -- it retires the ROB and writes, so it is
    // what needs waking. Deduplicated: a pipelined burst of N completions on one client must not
    // enqueue it N times.
    __attribute__((always_inline)) void notify_sender(Client* c) {
        const uint32_t target = c->ifid_thread();
        {
            if (target == self_->id()) {
                // Self-owned work was consumed from the same SPSC lane as remote work. Schedule
                // local retirement without a redundant cross-thread post or wake.
                if (!fused_completion_) std::abort();
                fused_completion_(fused_io_context_, c);
                return;
            }
        }
        // A ready-slot assignment lets completion signal an idempotent bit with no Client
        // pointer in flight. The empty-to-flagged RMW orders the park check; the thread that
        // creates that edge owes the conditional wake.
        const uint32_t slot = c->wb_slot();
        if (slot != Client::kNoWbSlot) {
            // INSIDE AN EXECUTOR BATCH: record and return. The ready-bit publication and the
            // wake decision are paid once per batch in flush_notify_batch(). A batch of one op
            // degrades to exactly the sequence below it.
            if (__builtin_expect(notify_batch_open_, true)) {
                if (__builtin_expect(notify_batch_n_ == kNotifyBatchMax, false))
                    flush_notify_batch();
                notify_batch_[notify_batch_n_++] = NotifyEntry{target, slot};
                return;
            }
            // The SC RMW publishes Done even if a previous notification is outstanding.
            srv_->thread(target).post_ready(*self_, handoff_ring(), slot);
            return;
        }
        // No ready slot: use the claimed channel post. This remains the completion route
        // for a connection while the sender's ready-slot table is full.
        notify_sender_to(c, target);
    }

    void notify_sender_to(Client* c, uint32_t target) {
        if (c->retire_queued().exchange(true, std::memory_order_acq_rel)) return;
        ThreadCtx& snd = srv_->thread(target);
        if (snd.post<Door::Client>(*self_, handoff_ring(), c) == Posted::Kept) {
            self_->sig().notify_drop++;
            srv_->defer_completion_notice(self_->id(), c);  // keep the claim; reposted per pass
        }
    }

    // The door Room was up: every shard whose notices wait for a channel may try again.
    void channel_room_came() {
        if (!notify_keyless_pending_) return;
        for (Shard* shard : self_->shards()) shard->want_notify_room(false);
    }
    // Reposts the completion notices a full EX->IO channel refused (Server::notify_retries). Only a
    // notice that went out is work. The others wait for the door Room, which the refusal asked for.
    __attribute__((noinline, cold)) uint32_t service_notify_retries() {
        auto& queue = srv_->notify_retries(self_->id());
        size_t kept = 0;
        for (Client* c : queue) {
            ThreadCtx& sender = srv_->thread(c->ifid_thread());
            if (sender.post<Door::Client>(*self_, handoff_ring(), c) == Posted::Kept)
                queue[kept++] = c;
        }
        const auto posted = static_cast<uint32_t>(queue.size() - kept);
        queue.resize(kept);
        return posted;
    }
    bool notify_retries_pending() const { return !srv_->notify_retries(self_->id()).empty(); }

    // Publish every run with an SC RMW, then make one wake decision
    // per destination with a new edge. The parked load follows every RMW.
    // The wake is never memoised across flushes -- a cached "already
    // woke this io" could straddle a park/unpark cycle of the consumer and miss its second park.
    void flush_notify_batch() {
        const uint32_t n = notify_batch_n_;
        if (!n) return;
        notify_batch_n_ = 0;
        ThreadCtx::ReadyBatch doors;
        uint32_t prev_io = UINT32_MAX;
        uint32_t prev_slot = UINT32_MAX;
        for (uint32_t i = 0; i < n; i++) {
            const NotifyEntry e = notify_batch_[i];
            // A connection's completions arrive in runs, so the adjacent skip removes nearly
            // every repeat; a non-adjacent repeat publishes again.
            if (e.io == prev_io && e.slot == prev_slot) continue;
            prev_io = e.io;
            prev_slot = e.slot;
            doors.post(srv_->thread(e.io), e.io, e.slot);
        }
        doors.ring(*self_, handoff_ring(),
                   [&](uint32_t io) -> ThreadCtx& { return srv_->thread(io); });
    }

    // Contract: same-thread scope borrowing the executor's completion record. Destruction
    // restores the enclosing open state and flushes each run with SC ready-bit
    // publication/wakes. Nested scopes may flush early; records hold ids, never Client pointers.
    // The executor must outlive the scope. Full records flush in place instead of allocating.
    struct NotifyBatchScope {
        ExLoop* loop;
        bool was_open;
        explicit NotifyBatchScope(ExLoop* l) : loop(l), was_open(l->notify_batch_open_) {
            loop->notify_batch_open_ = true;
        }
        ~NotifyBatchScope() {
            loop->notify_batch_open_ = was_open;
            loop->flush_notify_batch();
        }
        NotifyBatchScope(const NotifyBatchScope&) = delete;
        NotifyBatchScope& operator=(const NotifyBatchScope&) = delete;
    };

    void on_cqe(io_uring_cqe* cqe) {
        // Dispatch wake, snapshot-start, database and shutdown events; executors issue no sends.
        if (ur_kind(cqe->user_data) == UrKind::Wake)
            self_->sig().wakes_recv++;
        else if (ur_kind(cqe->user_data) == UrKind::SnapshotStart)
            begin_snapshot(ur_ptr<SnapshotManager>(cqe->user_data));
        else if (ur_kind(cqe->user_data) == UrKind::DatabaseWake) {
            srv_->databases().consume_wake(self_->id(), ring_);
            self_->sig().wakes_recv++;
        } else if (ur_kind(cqe->user_data) == UrKind::Shutdown) {
            if (!self_->stop_flag().load(std::memory_order_relaxed)) ring_.rearm_shutdown_poll();
        }
    }

    Server* srv_ = nullptr;
    ThreadCtx* self_ = nullptr;
    Ring ring_;
    int64_t cached_now_ms_ = 0;
    uint32_t blocking_timeout_cursor_ = 0;
    uint32_t blocking_dirty_cursor_ = 0;
    size_t expire_shard_cursor_ = 0;
    size_t atomic_cleanup_cursor_ = 0;
    uint64_t live_config_version_ = UINT64_MAX;
    AofManager* aof_manager_ = nullptr;
    bool maxmemory_enabled_ = false;
    uint8_t retired_reorder_padding_[2] = {};  // preserve later offsets
    uint32_t lend_min_ = 0;  // zc-min as this worker's configuration has it; 0: nothing is lent
    uint32_t lane_lend_min_ = 0;  // the same for the connection whose local reads run now
    uint32_t reserved_age_ = 0;   // preserve the executor layout
    bool lb_controller_armed_ = false;
    bool lb_rebind_pending_ = false;  // set at ExDrain ack; rebind owned shards after stage
    // These policy/debug values fill the alignment region before the following int64. They
    // are latched with live configuration and used behind maxmemory/debug arming gates.
    uint8_t foreign_touch_policy_ =
        kForeignTouchNone;  // producer policy for accepted owner records
    // TEST HOOK (DEBUG ATOMIC-FANOUT-DEFER), read-local half; production 0. See
    // debug_fanout_stall_local().
    uint32_t debug_fanout_defer_us_ = 0;
    // Where the maintenance turn of this pass read the clock as it left: PassSpan takes it for the
    // end of the pass. 0: no turn yet, or something ran after it.
    uint64_t pass_end_ns_ = 0;
    uint64_t retired_bucket_census_ = 0;  // preserve LFU dice
    // LFU logarithmic-increment dice for a lane-served read, per thread: the store's PRNG belongs
    // to its owner and must not be advanced by a foreign reader.
    uint64_t foreign_touch_random_ = 0x9e3779b97f4a7c15ULL;
    SnapshotManager* snapshot_manager_ = nullptr;
    // What can stand between this owner and its inbox, side by side so that the pass asks both
    // with one load (intake_clear): a capture, and a log without room. The second byte lies in
    // what was padding.
    union {
        struct {
            SnapshotOwnerState snapshot_owner_state_;
            // kLogHolds, kImageHolds: a storage stream has refused this owner's frames, and its
            // budget is used up, or a record of its own is owed for too long. The owner takes nothing
            // new from its inbox until the writer has come further and woken it (storage_room). What it
            // has begun goes on: a group may wait for that.
            uint8_t storage_holds_;
        };
        uint16_t intake_gate_ = 0;  // SnapshotOwnerState::None and no hold
    };
    bool aof_lines_wait_ =
        false;  // a frame for the log has found no room (aof_post_oldest); in padding too
    uint64_t snapshot_epoch_ = 0;
    bool snapshot_was_cancelled_ = false;
    bool snapshot_settled_ = false;  // this save has been told that the tables here are settled
    bool parked_for_step_ = false;   // step_wait_known of the task that was parked last
    bool idle_look_ = false;   // service_atomic_deferred(all): this worker has nothing else to do
    uint32_t usual_wait_ = 0;  // see wait_ended()
    size_t snapshot_prepare_cursor_ = 0;
    size_t snapshot_progress_cursor_ = 0;
    std::vector<uint8_t> snapshot_done_shards_;
    uint64_t former_pending_chunks_[3]{};  // keeps the pinned layout
    std::vector<std::deque<Task>> snapshot_backlogs_;
#include "strict_poll.inc"
    AtomicParkedTasks atomic_deferred_;
    TxnRetryQueues multi_retries_;
    pull::RetryQueue<AtomicParkedTasks> xshard_retries_;
    std::deque<Task> ordered_deferred_;
    // Backpressure cannot turn a stale route into a dropped request/release. These queues contain
    // objects for shards this loop no longer owns and are serviced before ordinary inbox work.
    std::deque<Task> stale_tasks_;
    ReleaseBacklog stale_releases_;
    bool notify_keyless_pending_ = false;
    bool initialized_ = false;
    // Cold slowlog state: slowlog_armed_ gates timing once per batch when the feature is off.
    bool slowlog_armed_ = false;
    SlowlogArm slowlog_arm_{};
    SlowlogExState slowlog_state_{};
    // Fused-thread state (idle spins and completion context/callback), used only when Fused;
    // common completion fields follow.
    uint32_t waits_ended_ = 0;
    void* fused_io_context_ = nullptr;
    FusedCompletionFn fused_completion_ = nullptr;
    // An empty commit queue needs only the boundary flag test; ordinary commands do not touch
    // the TLS commit list.
    bool xshard_commit_pending_ = false;
    // Per-batch completion notification. While a batch is open, the slot
    // path of notify_sender records (io, slot) here instead of fencing and setting per op; the
    // batch end pays one ReadyMask::set per recorded client run and one wake
    // decision per io that saw an empty->flagged edge. Sized to this loop's largest batch; the
    // record never holds more than one entry per executed task, and a full record flushes in
    // place regardless. (io, slot), never Client*: the flush may run a whole batch after the Done
    // store, and a connection is only guaranteed allocated until the io's second reap prologue
    // after close.
    // Thread-owned completion identity, copied into the batch record. It deliberately owns no
    // Client reference: the IO owner can retire/reap a Client before this batch flushes.
    struct NotifyEntry {
        uint32_t io;
        uint32_t slot;
    };
    static constexpr uint32_t kNotifyBatchMax = kGenthreadExBatchOps;
    bool notify_batch_open_ = false;
    uint32_t notify_batch_n_ = 0;
    NotifyEntry notify_batch_[kNotifyBatchMax] = {};
    [[no_unique_address]] ReadLocalExState read_local_;

public:
    // R7 bodies are isolated from the FIFO translation units.
    // clang-format off
// BEGIN R7 GENERATED ENVELOPES
    uint32_t  r7_fused_baseline_pass();
    template <uint32_t BatchOps, bool ConsumeTasks, bool IofusedPrivateQueue = false,
                  bool InterleaveLocalReads = false>
        uint32_t  r7_fused_pass_impl();
    uint32_t  r7_fused_baseline_sweep();
    template <uint32_t BatchOps, bool ConsumeTasks, bool IofusedPrivateQueue = false,
                  bool InterleaveLocalReads = false>
        uint32_t  r7_fused_sweep_impl();
    template <uint32_t BatchOps = kGenthreadExBatchOps, bool ConsumeTasks = true,
                  bool IofusedPrivateQueue = false, bool InterleaveLocalReads = false>
        uint32_t  r7_sweep();
    template <bool IofusedPrivateQueue = false> void learn_exec_batch_prefetched(const Task* batch, uint32_t n);
    uint32_t learn_long_yield_rotation(bool abandon = false, bool oldest = false);
// END R7 GENERATED ENVELOPES
    // clang-format on
    uint32_t r7_learning_owner_service(bool (*ready)(void*) = nullptr, IoLoop* context = nullptr,
                                       Ring* prepared = nullptr
#ifdef TOMO_SIGNALACCT_WITNESS
                                       ,
                                       void (*submitted)(void*) = nullptr, void* witness = nullptr
#endif
    ) {
#if !defined(TOMO_HELD_UNIT) && !TOMO_HELD_INFO
        // Nothing held and nothing paused: that is all this costs per pass.
        if (!long_yield_pending_ && srv_->held_owner(self_->id())->unused()) [[likely]] {
            long_yield_idle_ = true;
            return 0;
        }
#endif
        return held_owner_service(ready, context, prepared
#ifdef TOMO_SIGNALACCT_WITNESS
                                  ,
                                  submitted, witness
#endif
        );
    }
#ifdef TOMO_HELD_UNIT
    inline static thread_local uint64_t (*held_test_clock_)() = nullptr;
    inline static thread_local unsigned held_test_control_ = 0;
    inline static thread_local unsigned held_test_barrier_classifications_ = 0;
    inline static thread_local unsigned held_test_calls_ = 0;
    inline static thread_local unsigned held_test_exec_spans_ = 0;
    inline static thread_local unsigned held_test_scans_ = 0;
#endif
    uint64_t held_clock() const {
#ifdef TOMO_HELD_UNIT
        if (held_test_clock_) return held_test_clock_();
#endif
        return now_ns();
    }
    template <bool IofusedPrivateQueue = false>
    void held_admit_one(unsigned at, r7::HeldCounter reason, bool slot = false);
    void held_admit_unit(uint64_t start, uint64_t through = UINT64_MAX);
    // Re-evaluate the live connection chain after each forced unit. The lane
    // head stays in the frozen inbox, so a cut needs no second Task copy.
    bool held_aside(const Op& op) const;
    unsigned held_dependency(const Task& task, r7::HeldCounter& reason, bool queue = true) const;
    bool force_held_head(const Task& task);
    template <bool IofusedPrivateQueue = false>
    void held_admit_all(r7::HeldCounter reason, Client* client = nullptr);
    template <bool IofusedPrivateQueue = false>
    void held_admit_special(const Task& task);
    template <bool IofusedPrivateQueue, size_t BatchOps>
    void held_gather(Task (&batch)[BatchOps], uint32_t n);
    template <bool IofusedPrivateQueue = false>
    void held_batch(const Task* batch, uint32_t n, uint32_t ranks = UINT32_MAX, bool multi = false);
    uint32_t held_owner_service(bool (*ready)(void*) = nullptr, IoLoop* context = nullptr,
                                Ring* prepared = nullptr
#ifdef TOMO_SIGNALACCT_WITNESS
                                ,
                                void (*submitted)(void*) = nullptr, void* witness = nullptr
#endif
    );
    // The armed boot's snapshot progress hook: one fused pass, then the held service.
    uint32_t r7_fused_progress_pass();
    template <uint32_t BatchOps = kGenthreadExBatchOps, bool IofusedPrivateQueue = false>
    __attribute__((noinline)) uint32_t r7_drain_tasks(bool unmasked = false);
    // Shards whose tasks may have changed their counts since they were published (publish_moved).
    std::array<uint64_t, (kMaxShards + 63) / 64> moved_{};
    int64_t published_ms_ = INT64_MIN;
    mutable uint64_t held_bytes_ = 0;  // of all shards here, as live_versions() has found them
    struct VersionRoom {
        uint64_t start = 0;  // left when versions were first kept again. 0: none are
        uint64_t left = 0;   // when it was asked last
        uint64_t look = 0;   // ask again when this worker holds that many bytes
        int64_t asked_ms = 0;
        uint64_t until = 0;  // the watermark when the wait began: every read point must reach it
        bool waits = false;  // writes over several keys wait for this worker
    } version_room_;
};

using FusedExLoop = ExLoop;
#if TOMO_STRICT_BUILD
static_assert(sizeof(FusedExLoop) == 5888 + 96);
#else
static_assert(sizeof(FusedExLoop) == 5856 + 96);
#endif

// The instrumented schedules and capture tests still exercise an inline
// read. Both server engines send those reads through their regular lanes.
#if !TOMO_STRICT_BUILD && defined(TOMO_CORE_CONCURRENCY_TEST)
inline void ExLoop::strict_local_read_begin() {
    flush_xshard_commits();  // once per parse pass, before any inline capture
    // An idle IO can parse immediately after waking, before its next owner
    // turn refreshes this clock. Inline reads must not accept an expired value
    // using the timestamp from before that sleep.
    refresh_command_clock();
}

inline ReadLocalFallbackReason ExLoop::strict_local_read(Op& op) {
    const bool tracking = srv_->climon_armed() & Server::kClimonTracking;
    const uint64_t stamp = tracking ? tracking_clock_observe() : 0;
    const bool special = command_is_read_local_special(*op.spec);
    ReadLocalScope foreign_window(*self_, *srv_);
    AccessPrefix accepted;
    const bool account = maxmemory_enabled_;
    if (account) begin_access(accepted);
    lane_lend_min_ = lend_min_;
    self_->require_read_local_capture();
    auto prepared =
        prepare_local_read(op, special ? nullptr : &srv_->shard(op.shard).store(), special);
    if (account) finish_access(accepted, prepared);
    if (accepted.cursor != accepted.first) publish_access(accepted);
    if (tracking && prepared.fallback == ReadLocalFallbackReason::None)
        tracking_observe_local(*srv_, op, stamp);
    foreign_window.close();
    if (prepared.fallback != ReadLocalFallbackReason::None) {
        strict_order_note(*srv_, self_->id(), StrictOrderEvent::InlineFallback);
        return prepared.fallback;
    }
    auto& stats = self_->read_local_stats();
    ++stats.hits;
    stats.keyspace_hits += prepared.keyspace_hits;
    stats.keyspace_misses += prepared.keyspace_misses;
    if (special) {
        if (read_local_mget(op))
            ++stats.mget_local_hits;
        else {
            auto& hits = self_->read_local_hash_stats().hits;
            hits.store(hits.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }
    }
    self_->note_command(op.spec->id);
    strict_order_note(*srv_, self_->id(), StrictOrderEvent::InlineHit);
    return ReadLocalFallbackReason::None;
}

#endif

}  // namespace tomo
