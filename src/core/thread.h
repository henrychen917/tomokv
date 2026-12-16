// Physical worker state, runtime role and inbound transports, shared by server.h and
// the IO/executor loops. There is no fixed inclusion point. A role is runtime state:
// FLIP drains EX inboxes/shards before EX-to-IO and quiesces each client ROB before
// IO-to-EX. The role changes directly, without an intermediate Idle publication.
//
// Each physical worker owns four inbound transport families:
//   task_in_.lane(p): IO-to-EX parsed tasks from producer p.
//   client_in_[p]: EX-to-IO completion notices.
//   release_in_[p]: IO-to-EX notifications that store borrows are off the wire.
//   transfer_in_[p]: IO-to-IO quiesced client ownership transfers.
// Task storage is one consumer-local allocation, remasked into SPSC lanes at boot
// and ExInstall. The other transports use per-producer Channel arrays. Each producer
// uses only its own lane; the consumer alone drains it. This avoids an MPSC push RMW.
// Notification bits follow queue publication, and pre-park queue scans preserve progress
// even if a summary bit is missing. Private state follows the physical worker across roles.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <vector>
#include "shard.h"
#include "signal.h"
#include "fused_drain_budget.h"
#include "../net/rob.h"  // ReadLocalArmStats: the armed lane's cold arm-on-demand counters
#if TOMO_SPLIT_BUILD
#include "flipctl.h"
#endif
#include "pubsub_event.h"
#include "../base/topology.h"

namespace tomo {

class Client;
class Ring;
class WbEngine;
class SnapshotManager;

// Heap-side multi-shard state is deliberately opaque here.  Its vectors, result slots and phase
// bookkeeping live in cmd/xshard so neither Task nor the footprint-locked Op grows.
struct ScatterState;

inline constexpr uint32_t kMaxThreads = 128;
inline constexpr uint32_t kInboxSlots = 1024;
// Default split drain bound: 128 tasks per producer for reply batching on shallow
// multi-key pipelines in split mode; execution and snapshot bounds stay separate.
#ifndef TOMO_SPLIT_DRAIN_CAP
#define TOMO_SPLIT_DRAIN_CAP 128
#endif
static_assert(TOMO_SPLIT_DRAIN_CAP >= 32 && TOMO_SPLIT_DRAIN_CAP <= 4096 &&
                  TOMO_SPLIT_DRAIN_CAP % 32 == 0,
              "TOMO_SPLIT_DRAIN_CAP must be a multiple of 32 in [32, 4096]");
inline constexpr uint32_t kSplitDrainCap = TOMO_SPLIT_DRAIN_CAP;
// ReadLocalExState<true>::Impl::lane_admit_cap stores capacity in a uint16 field.
// The physical inbox capacity must fit that representation.
static_assert(kInboxSlots <= UINT16_MAX, "lane_admit_cap is a uint16");

enum class Role : uint8_t { Idle = 0, Ifid = 1, Ex = 2 };

// Owned by the physical connection-serving thread, independent of shard ownership.
// Tracks active admitted groups and credit-wait state without local synchronization.
// The first/last group updates Server::atomic_activity_; the separate credit doorbell
// publishes waits. This fixed cache line owns no allocations or blocking operations.
struct alignas(64) AtomicAdmissionState {
    uint32_t active = 0;
    // IO-owned, never read by another thread. Set by script_window_resume when one of this
    // thread's connections still holds a frame the global window refused; cleared before every
    // pre-park sweep, which recomputes it. The park then publishes a credit-doorbell bit.
    bool credit_wait = false;
    // Owner-written: the waiter bit this thread's next doorbell scan starts from, one past the
    // bit it rang last (Server::atomic_ring_credit_waiters), so waiters are rung in turn.
    uint8_t credit_ring_cursor = 0;
    uint64_t deferred_examined = 0;
    uint64_t deferred_examined_max = 0;
    uint64_t deferred_waiting_hwm = 0;
    // BUGS9 (tail padding of this line; size unchanged). Owner-written relaxed counters, read by
    // INFO: joins under observed capacity pressure (IoLoop::capacity_wait_join) and
    // groups the full-window waiver admitted above the limit (Server::atomic_admit_over).
    std::atomic<uint64_t> capacity_waits{0};
    std::atomic<uint64_t> window_over{0};
    // IO-private: the connection whose resumed blocking move is being prepared (blocking.inc sets
    // it around that xshard_prepare call, which has no origin client), so the waiver can test it.
    Client* waiver_client = nullptr;
};
static_assert(sizeof(AtomicAdmissionState) == 64);

// Task handle published through a producer's SPSC lane. client/scatter are borrowed;
// the ROB operation id resolves the slot without trusting a stale Op pointer. The
// client must remain allocated until operations and executor pointer scopes quiesce.
// Queue publication orders the fields; a full lane refuses the post without consuming
// the caller's task. The carrier itself owns no allocation.
struct Task {
    Client* client = nullptr;
    uint64_t op_id = 0;
    int32_t shard = -1;  // -1 means use Op::shard (the ordinary single-shard path)
    // The enqueue stamp occupies the four bytes before the aligned scatter pointer.
    // It is the low monotonic-microsecond word; modular subtraction is valid for
    // queue delays below 2^32 us. Zero means unsampled.
    uint32_t enqueue_us_low = 0;
    ScatterState* scatter = nullptr;

    Task() = default;
    Task(Client* c, uint64_t id, int32_t sid, ScatterState* state)
        : client(c), op_id(id), shard(sid), scatter(state) {}
};
static_assert(sizeof(Task) == 32, "Task grew: task bytes multiply across the whole SPSC mesh");
static_assert(offsetof(Task, enqueue_us_low) == 20,
              "Task enqueue stamp no longer occupies the proven four-byte padding hole");

// Borrows the store-value address until its release reaches the shard's current owner.
// The IO producer publishes through release_in_; a full lane requires retaining the
// release for retry. Stale-owner delivery must be forwarded before touching the store.
struct BorrowRelease {
    int32_t shard = -1;
    const char* ptr = nullptr;
};

// Quiesced client handoff published through the source IO's transfer lane. catalog and
// routing are detached opaque nodes; the destination adopts them without copying
// client state. The source must prepare capacity/registration before changing owner;
// a full lane cannot discard the handoff. The payload provides no synchronization
// beyond the enclosing channel publication.
struct ClientTransfer {
    Client* client = nullptr;
    void* catalog = nullptr;
    void* routing = nullptr;
    uint32_t source = 0;
};

using TaskInbox = MaskedChannelArray<Task, kMaxThreads>;
using ClientChan = Channel<Client*, kInboxSlots>;
using ReleaseChan = Channel<BorrowRelease, kInboxSlots>;
using TransferChan = Channel<ClientTransfer, kInboxSlots>;

enum class ReadLocalFallbackReason : uint8_t {
    None,
    Multi,
    Watch,
    ContextOwnerKey,         // unfinished precise owner op with an overlapping key hash
    ContextConnectionState,  // blocked or subscriber-mode connection
    ContextRoute,            // scatter/script/all-shard or conservative broad-owner route
    ContextKeymissNotify,    // MGET miss must retain owner-side notification behavior
    InflightWrite,
    ArmTransient,  // pre-arming writes or sidecar exhaustion, bounded by ROB retirement
    AtomicPending,
    Missing,
    Typed,
    Expired,
    SeqChurn,  // topology demotion to owners, never a local retry
    Generation,
    OrderFence,  // retired reason; retain numeric value and zero INFO counters for compatibility
    HashView,  // tagged peek succeeded, but the captured hash no longer has a matching view
};

// Read-local telemetry belongs to one physical worker in either mode. That worker alone
// increments these plain fields; INFO uses the exceptional cross-thread snapshot shape
// of LoopSignals. This struct supplies no atomic publication, so a general race-free
// concurrent snapshot is not established here. No allocation or back-pressure occurs.
struct ReadLocalStats {
    // Command-level aggregate across locally completed reads. Local keyspace accounting is
    // separate and lookup-based, just like Shard::note_keyspace_read: one MGET contributes one
    // command hit here and one hit or miss per returned element below.
    uint64_t hits = 0;
    uint64_t keyspace_hits = 0;
    uint64_t keyspace_misses = 0;
    uint64_t fallback_multi = 0;
    uint64_t fallback_watch = 0;
    // Context aggregate plus exhaustive sub-reasons. INFO consumers can compute the
    // fallback total from the aggregate without summing its sub-reasons again.
    uint64_t fallback_context = 0;
    uint64_t fallback_context_owner_key = 0;
    uint64_t fallback_context_connection_state = 0;
    uint64_t fallback_context_route = 0;
    uint64_t fallback_context_keymiss_notify = 0;
    uint64_t fallback_inflight_write = 0;
    // Reads demoted because the connection carries writes published before local-read
    // arming. The RYOW ring does not record those writes. The transient lasts at most
    // one ROB drain and is counted separately from a precise in-flight key conflict.
    uint64_t fallback_arm_transient = 0;
    uint64_t fallback_atomic_pending = 0;
    uint64_t fallback_missing = 0;
    uint64_t fallback_typed = 0;
    uint64_t fallback_expired = 0;
    uint64_t fallback_seq_churn = 0;
    uint64_t fallback_generation = 0;
    // Reads sent to the owner only to keep the connection's reads in program order: an older
    // read of the same connection was owner-routed and unfinished, or a demotion wave took every
    // still-pending lane read of the connection with it (rlorder). Occupies the former inert slot,
    // so every telemetry offset stays fixed. Part of fallbacks(); MGETs are not split out.
    uint64_t fallback_order_fence = 0;
    // Lane ADMISSION deferrals. Frames the armed parser left unconsumed at rpos, to be
    // re-parsed by a later pass of the same thread, because the local-read lane had no room
    // (defer_lane_full) or because the connection already held its fair share of a lane under
    // pressure (defer_quota). Neither is a fallback: the read still completes locally, and no
    // cross-thread owner task is ever created for lack of lane capacity.
    uint64_t defer_lane_full = 0;
    uint64_t defer_quota = 0;

    // Command-level MGET telemetry. A local MGET is one hit regardless of its key count. The
    // reason counters are a subset of the aggregate fallback counters above; Missing is absent
    // deliberately because a stable MGET miss is a locally served nil element, not a fallback.
    uint64_t mget_local_hits = 0;
    uint64_t mget_fallback_multi = 0;
    uint64_t mget_fallback_watch = 0;
    uint64_t mget_fallback_context = 0;
    uint64_t mget_fallback_context_owner_key = 0;
    uint64_t mget_fallback_context_connection_state = 0;
    uint64_t mget_fallback_context_route = 0;
    uint64_t mget_fallback_context_keymiss_notify = 0;
    uint64_t mget_fallback_inflight_write = 0;
    uint64_t mget_fallback_arm_transient = 0;
    uint64_t mget_fallback_atomic_pending = 0;
    uint64_t mget_fallback_typed = 0;
    uint64_t mget_fallback_expired = 0;
    uint64_t mget_fallback_seq_churn = 0;
    uint64_t mget_fallback_generation = 0;
    // Order-fence decisions (rlorder): a demotion wave that moved at least one read for order
    // only, or a parse-time fenced read whose connection's previous op was not itself fenced at
    // parse time. An upper bound on fence episodes. Occupies the former inert slot.
    uint64_t order_fence_opens = 0;

    // Counts connections armed by a local read, allocated RYOW sidecars and writes
    // recorded in their rings. Pure-write traffic must leave all three at zero; tests
    // require this to demonstrate that arming is demand-driven.
    ReadLocalArmStats arm{};

    uint64_t fallbacks() const {
        return fallback_multi + fallback_watch + fallback_context + fallback_inflight_write +
               fallback_arm_transient + fallback_atomic_pending + fallback_missing +
               fallback_typed + fallback_expired + fallback_seq_churn + fallback_generation +
               fallback_order_fence;
    }

    uint64_t mget_fallbacks() const {
        return mget_fallback_multi + mget_fallback_watch + mget_fallback_context +
               mget_fallback_inflight_write + mget_fallback_arm_transient +
               mget_fallback_atomic_pending + mget_fallback_typed + mget_fallback_expired +
               mget_fallback_seq_churn + mget_fallback_generation;
    }

    // Record one owner-local fallback in the aggregate and, for MGET, its subset.
    // Only this physical worker may call; no publication, allocation or waiting occurs.
    // reason must describe a real fallback: None aborts, and MGET Missing aborts because
    // a stable missing element is a local nil result. Invalid enum values are not checked.
    void note_fallback(ReadLocalFallbackReason reason, bool mget = false) {
        switch (reason) {
            case ReadLocalFallbackReason::Multi:
                fallback_multi++;
                break;
            case ReadLocalFallbackReason::Watch:
                fallback_watch++;
                break;
            case ReadLocalFallbackReason::ContextOwnerKey:
                fallback_context++;
                fallback_context_owner_key++;
                break;
            case ReadLocalFallbackReason::ContextConnectionState:
                fallback_context++;
                fallback_context_connection_state++;
                break;
            case ReadLocalFallbackReason::ContextRoute:
                fallback_context++;
                fallback_context_route++;
                break;
            case ReadLocalFallbackReason::ContextKeymissNotify:
                fallback_context++;
                fallback_context_keymiss_notify++;
                break;
            case ReadLocalFallbackReason::InflightWrite:
                fallback_inflight_write++;
                break;
            case ReadLocalFallbackReason::ArmTransient:
                fallback_arm_transient++;
                break;
            case ReadLocalFallbackReason::AtomicPending:
                fallback_atomic_pending++;
                break;
            case ReadLocalFallbackReason::HashView:  // absent view, distinct in the hash subset
            case ReadLocalFallbackReason::Missing:
                fallback_missing++;
                break;
            case ReadLocalFallbackReason::Typed:
                fallback_typed++;
                break;
            case ReadLocalFallbackReason::Expired:
                fallback_expired++;
                break;
            case ReadLocalFallbackReason::SeqChurn:
                fallback_seq_churn++;
                break;
            case ReadLocalFallbackReason::Generation:
                fallback_generation++;
                break;
            case ReadLocalFallbackReason::OrderFence:
                fallback_order_fence++;
                break;
            case ReadLocalFallbackReason::None:
                std::abort();
        }
        if (!mget) return;
        switch (reason) {
            case ReadLocalFallbackReason::Multi:
                mget_fallback_multi++;
                break;
            case ReadLocalFallbackReason::Watch:
                mget_fallback_watch++;
                break;
            case ReadLocalFallbackReason::ContextOwnerKey:
                mget_fallback_context++;
                mget_fallback_context_owner_key++;
                break;
            case ReadLocalFallbackReason::ContextConnectionState:
                mget_fallback_context++;
                mget_fallback_context_connection_state++;
                break;
            case ReadLocalFallbackReason::ContextRoute:
                mget_fallback_context++;
                mget_fallback_context_route++;
                break;
            case ReadLocalFallbackReason::ContextKeymissNotify:
                mget_fallback_context++;
                mget_fallback_context_keymiss_notify++;
                break;
            case ReadLocalFallbackReason::InflightWrite:
                mget_fallback_inflight_write++;
                break;
            case ReadLocalFallbackReason::ArmTransient:
                mget_fallback_arm_transient++;
                break;
            case ReadLocalFallbackReason::AtomicPending:
                mget_fallback_atomic_pending++;
                break;
            case ReadLocalFallbackReason::Typed:
                mget_fallback_typed++;
                break;
            case ReadLocalFallbackReason::Expired:
                mget_fallback_expired++;
                break;
            case ReadLocalFallbackReason::SeqChurn:
                mget_fallback_seq_churn++;
                break;
            case ReadLocalFallbackReason::Generation:
                mget_fallback_generation++;
                break;
            case ReadLocalFallbackReason::OrderFence:
                break;  // counted in the aggregate only
            // A local MGET miss is an invariant success. Keep a hard edge here so a future caller
            // cannot silently turn it into a reasoned MGET fallback counter.
            case ReadLocalFallbackReason::HashView:
            case ReadLocalFallbackReason::Missing:
            case ReadLocalFallbackReason::None:
                std::abort();
        }
    }
};

static_assert(offsetof(ReadLocalStats, fallback_order_fence) == 144);
static_assert(offsetof(ReadLocalStats, defer_lane_full) == 152);
static_assert(offsetof(ReadLocalStats, order_fence_opens) == 288);
static_assert(offsetof(ReadLocalStats, arm) == 296);
static_assert(sizeof(ReadLocalStats) == 320);

// Hash counters are in the optional tail only. INFO loads atomically; existing
// ReadLocalStats fields/offsets and the string counter updates remain unchanged.
struct ReadLocalHashStats {
    std::atomic<uint64_t> hits{0};
    enum Reason : uint8_t { View, Typed, Expired, AtomicPending, SeqChurn, OrderFence,
                            InflightWrite, Other, Count };
    std::atomic<uint64_t> fallback[Count]{};
    void note_fallback(ReadLocalFallbackReason reason) {
        Reason target = Other;
        switch (reason) {
            case ReadLocalFallbackReason::HashView: target = View; break;
            case ReadLocalFallbackReason::Typed: target = Typed; break;
            case ReadLocalFallbackReason::Expired: target = Expired; break;
            case ReadLocalFallbackReason::AtomicPending: target = AtomicPending; break;
            case ReadLocalFallbackReason::SeqChurn: target = SeqChurn; break;
            case ReadLocalFallbackReason::OrderFence: target = OrderFence; break;
            case ReadLocalFallbackReason::InflightWrite: target = InflightWrite; break;
            default: break;
        }
        fallback[target].fetch_add(1, std::memory_order_relaxed);
    }
};

// Optional state owned by ThreadCtx, allocated only with read-local enabled. The worker
// owns its stats and borrowed retire-sink callbacks; peers acquire lane_active and
// read the seq_cst tick used by QSBR. Binding precedes use; publication does not
// extend callback lifetimes. Allocation failure is reported by init_read_local_state.
struct ReadLocalThreadState {
    std::atomic<uint64_t> tick{0};
    ReadLocalRetireSink retire_sink{};
    ReadLocalStats stats{};
    // Published only on actual reader-loop entry/exit, in fused mode. INFO must distinguish
    // an enabled boot knob from a live parser/executor lane. No per-operation publication.
    std::atomic<bool> lane_active{false};
    ReadLocalHashStats hash_stats{};
};
static_assert(offsetof(ReadLocalThreadState, lane_active) == 368,
              "resize retirement adds two cold sink hooks to the optional sidecar");
static_assert(sizeof(ReadLocalThreadState) == 376 + sizeof(ReadLocalHashStats),
              "dead retry counter removed only from the armed sidecar, never ThreadCtx");

// Owns one physical worker's inbox allocations, notification masks and private vectors;
// Shard/Client/ring/callback pointers are borrowed. Boot initializes storage; each
// producer posts only through its own SPSC lane, and the physical owner drains it.
// Role and ring changes publish with release/acquire at quiesced FLIP boundaries.
// Shard membership and retire sinks move together under the Server transfer fence.
// Bounded posts return false on a full producer lane and leave the item with the caller.
// Callers retain/retry, spin, or reserve capacity first: post_task_reserved_quiet returns
// void, and a client-transfer push failure after preflight aborts. post_pubsub_event differs:
// it always queues the event; true assigns the nullptr wake marker, false must not retry it.
// Allocation helpers may return false or throw as their signatures/bodies specify. Ordinary
// methods do not synchronize private vectors; remote access requires a drained owner.
class /* TOMO_TOOL_BIND ThreadCtx */ ThreadCtx {
    friend struct FusedDrainTest;
    friend struct FlipListenerState;
    friend uint32_t xshard_flush_snapshot_progress(Server&, ThreadCtx&);

public:
    using RolePrepareFn = bool (*)(void*);
    using RoleCancelFn = void (*)(void*);
    using ClientRegistrationPrepareFn = bool (*)(void*, Client*);
    using ClientRegistrationCancelFn = void (*)(void*, Client*);
    using ClientCapacityPrepareFn = bool (*)(void*, uint32_t);
    using ExecutorProgressFn = uint32_t (*)(void*);
    using SnapshotStartFn = void (*)(void*, SnapshotManager*);
    ThreadCtx() = default;
    ThreadCtx(const ThreadCtx&) = delete;
    ThreadCtx& operator=(const ThreadCtx&) = delete;

    // `nthreads` is the TOTAL thread count, not the io count: any thread can become a producer
    // through a role change. The task slot allocation is deferred until this physical thread has
    // pinned itself; init_task_inbox_local() reserves demand-zero slots. First producer writes
    // place payload pages; boot constructs only the queue metadata.
#if TOMO_SPLIT_BUILD
    void init(uint32_t id, Role r, uint32_t nthreads, uint32_t age_sample_rate,
              uint32_t flip_work_window) {
#else
    void init(uint32_t id, Role r, uint32_t nthreads, uint32_t age_sample_rate) {
#endif
        id_ = id;
        exec1s_counters[id_] = {};
        role_.store(r, std::memory_order_relaxed);
        nchan_ = nthreads;
        client_in_ = make_lazy_array<ClientChan>(nthreads);
        release_in_ = make_lazy_array<ReleaseChan>(nthreads);
        transfer_in_ = make_lazy_array<TransferChan>(nthreads);
        sig_.configure_age_sampling(age_sample_rate);
#if TOMO_SPLIT_BUILD
        flip_fingerprint_.configure(flip_work_window);
#endif
    }

    size_t mesh_reserved_bytes() const {
        return mapping_bytes(nchan_ * sizeof(ClientChan)) +
               mapping_bytes(nchan_ * sizeof(ReleaseChan)) +
               mapping_bytes(nchan_ * sizeof(TransferChan)) +
               (task_in_ ? task_in_->reserved_bytes() : 0);
    }
    size_t mesh_touched_bytes() const {
        return mapping_resident_bytes(client_in_.get(), nchan_ * sizeof(ClientChan)) +
               mapping_resident_bytes(release_in_.get(), nchan_ * sizeof(ReleaseChan)) +
               mapping_resident_bytes(transfer_in_.get(), nchan_ * sizeof(TransferChan)) +
               (task_in_ ? task_in_->touched_bytes() : 0);
    }

    bool init_task_inbox_local(const std::vector<uint32_t>& io, const std::vector<uint32_t>& ex) {
        std::unique_ptr<TaskInbox> inbox(new (std::nothrow) TaskInbox);
        if (!inbox || !inbox->init_local(nchan_, kInboxSlots, io, ex)) return false;
        task_in_ = std::move(inbox);
        return true;
    }
    bool init_task_inbox_local_fused() {
        std::unique_ptr<TaskInbox> inbox(new (std::nothrow) TaskInbox);
        if (!inbox || !inbox->init_local_fused<kInboxSlots>(nchan_)) return false;
        task_in_ = std::move(inbox);
        return true;
    }
    bool init_read_local_state() {
        read_local_state_.reset(new (std::nothrow) ReadLocalThreadState);
        return read_local_state_ != nullptr;
    }
    bool remask_task_inbox_quiesced(const std::vector<uint32_t>& io,
                                    const std::vector<uint32_t>& ex) {
        return task_in_ && task_in_->remask_quiesced(io, ex);
    }
    MaskedQueueDiagnostics task_inbox_diagnostics() const {
        return task_in_ ? task_in_->diagnostics() : MaskedQueueDiagnostics{};
    }

    void init_command_counts(uint32_t count) {
        command_count_size_ = count;
        // One allocation contains calls, rejected calls and failed calls in registry-indexed
        // segments. The first segment is the ordinary command-count path.
        count *= 3;  // count is the bounded boot-time command registry size
        command_counts_ = count ? std::make_unique<std::atomic<uint64_t>[]>(count) : nullptr;
    }

    uint32_t id() const { return id_; }
    Role role() const { return role_.load(std::memory_order_acquire); }
    void set_role(Role role) { role_.store(role, std::memory_order_release); }
    Role ready_role() const { return ready_role_.load(std::memory_order_acquire); }
    void publish_ready_role(Role role) { ready_role_.store(role, std::memory_order_release); }

    // A dormant opposite-role loop belongs to this same physical thread.  FLIP asks that thread
    // to prepare/cancel IO-tenure resources through these type-erased hooks, avoiding cross-thread
    // mutation of IoLoop and avoiding an include cycle between the two loop classes.
    void bind_io_role_hooks(void* context, RolePrepareFn prepare, RoleCancelFn cancel) {
        io_role_context_ = context;
        io_role_prepare_ = prepare;
        io_role_cancel_ = cancel;
    }
    void bind_client_registration_hooks(ClientRegistrationPrepareFn prepare,
                                        ClientRegistrationCancelFn cancel) {
        client_registration_prepare_ = prepare;
        client_registration_cancel_ = cancel;
    }
    void bind_client_capacity_hook(ClientCapacityPrepareFn prepare) {
        client_capacity_prepare_ = prepare;
    }
    // Request-side reservation uses the already-bound IO hook. Serverless role
    // models have no network loop; a real worker always binds this before Ready.
    bool reserve_listener_handover() {
        return !io_role_prepare_ || io_role_prepare_(io_role_context_);
    }
    bool prepare_io_role() { return io_role_prepare_ && io_role_prepare_(io_role_context_); }
    void cancel_prepared_io_role() {
        if (io_role_cancel_) io_role_cancel_(io_role_context_);
    }
    bool prepare_client_registration(Client* client) {
        return client_registration_prepare_ &&
               client_registration_prepare_(io_role_context_, client);
    }
    void cancel_client_registration(Client* client) {
        if (!client_registration_cancel_) std::abort();
        client_registration_cancel_(io_role_context_, client);
    }
    bool prepare_client_capacity(uint32_t incoming) {
        return client_capacity_prepare_ && client_capacity_prepare_(io_role_context_, incoming);
    }
    void bind_fused_executor_hooks(void* context, ExecutorProgressFn progress,
                                   SnapshotStartFn snapshot_start) {
        fused_executor_context_ = context;
        executor_progress_ = progress;
        snapshot_start_ = snapshot_start;
    }
    uint32_t progress_fused_executor() {
        return executor_progress_ ? executor_progress_(fused_executor_context_) : 0;
    }
    void begin_fused_snapshot(SnapshotManager* manager) {
        if (snapshot_start_) snapshot_start_(fused_executor_context_, manager);
    }
    // Set by SnapshotManager::start on this physical IO owner, cleared only by its IO pass.
    // A writer can be selected with appendonly/save both disabled (explicit BGSAVE).
    bool snapshot_writer_bound() const { return snapshot_writer_bound_; }
    void set_snapshot_writer_bound(bool bound) { snapshot_writer_bound_ = bound; }

    // Latch CPU/domain after the worker is pinned: sched_getcpu before pinning describes
    // the launching CPU. Shard::note_execution compares this domain with shard residency
    // to distinguish local and foreign work for placement reporting.
    void latch_placement(const Topology& topo) {
        cpu_ = sched_getcpu();
        domain_ = topo.domain_of(cpu_);
    }
    uint32_t domain() const { return domain_; }
    int cpu() const { return cpu_; }  // immutable after pinned-worker initialization

    // The owner is the only writer; INFO and its cron may read concurrently. Relaxed
    // load/store increments publish race-free counts without a lock-prefixed RMW or fence.
    __attribute__((always_inline)) void /* TOMO_TOOL_BIND note_command */ note_command(
        uint16_t id) {
        if (id < command_count_size_) {
            auto& n = command_counts_[id];
            n.store(n.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }
        total_commands_.store(total_commands_.load(std::memory_order_relaxed) + 1,
                              std::memory_order_relaxed);
    }
    uint64_t /* TOMO_TOOL_BIND command_calls */ command_calls(uint32_t id) const {
        return id < command_count_size_ ? command_counts_[id].load(std::memory_order_relaxed) : 0;
    }
    void note_command_rejected(uint16_t id) {
        if (id < command_count_size_) {
            auto& n = command_counts_[command_count_size_ + id];
            n.store(n.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }
    }
    void note_command_failed(uint16_t id) {
        if (id < command_count_size_) {
            auto& n = command_counts_[size_t(command_count_size_) * 2 + id];
            n.store(n.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }
    }
    uint64_t /* TOMO_TOOL_BIND command_rejected_calls */ command_rejected_calls(uint32_t id) const {
        return id < command_count_size_
                   ? command_counts_[command_count_size_ + id].load(std::memory_order_relaxed)
                   : 0;
    }
    uint64_t /* TOMO_TOOL_BIND command_failed_calls */ command_failed_calls(uint32_t id) const {
        return id < command_count_size_
                   ? command_counts_[size_t(command_count_size_) * 2 + id].load(
                         std::memory_order_relaxed)
                   : 0;
    }
    uint64_t /* TOMO_TOOL_BIND total_commands */ total_commands() const {
        return total_commands_.load(std::memory_order_relaxed);
    }
#if TOMO_SPLIT_BUILD
    FlipFingerprintWriter& flip_fingerprint() { return flip_fingerprint_; }
    const FlipFingerprintWriter& flip_fingerprint() const { return flip_fingerprint_; }
#endif
    void note_atomic_group() { atomic_groups_++; }
    uint64_t atomic_groups() const { return atomic_groups_; }
    void note_atomic_localfast() { atomic_localfast_++; }
    uint64_t atomic_localfast() const { return atomic_localfast_; }
    ReadLocalHashStats& read_local_hash_stats() {
        if (!read_local_state_) std::abort();
        return read_local_state_->hash_stats;
    }
    const ReadLocalHashStats& read_local_hash_stats() const {
        if (!read_local_state_) std::abort();
        return read_local_state_->hash_stats;
    }
    ReadLocalStats& read_local_stats() {
        if (!read_local_state_) std::abort();
        return read_local_state_->stats;
    }
    // Nullable arm statistics for connection adoption, which also runs with read-local
    // disabled. Fused boots allocate this state only when the lane is armed.
    ReadLocalArmStats* read_local_arm_stats_or_null() {
        return read_local_state_ ? &read_local_state_->stats.arm : nullptr;
    }
    const ReadLocalStats& read_local_stats() const {
        if (!read_local_state_) std::abort();
        return read_local_state_->stats;
    }
    // Owner-local count of whole-owner walkers (KEYS / exact DBSIZE / FLUSH) held behind
    // an older same-connection task parked on the shard. Tests require it to advance
    // to establish that they exercised the ordering hold.
    void note_atomic_scan_hold() { atomic_scan_holds_++; }
    uint64_t atomic_scan_holds() const { return atomic_scan_holds_; }
    AtomicAdmissionState& atomic_admission_state() { return atomic_admission_state_; }
    const AtomicAdmissionState& atomic_admission_state() const { return atomic_admission_state_; }

    // ---- posting (producer side) ---------------------------------------------------------------
    // Push AND flag, in that order. Flagging before the push would let the consumer take the bit,
    // find an empty queue, and clear it while the item is still in flight.
    bool post_task(uint32_t from, const Task& t, Ring& my_ring, LoopSignals& sig) {
        const bool pushed =
            sig.age_sample_rate
                ? task_in_->push_prepared(
                      from, t, sig,
                      [&](Task& queued) { queued.enqueue_us_low = sig.next_age_stamp(); })
                : task_in_->push(from, t, sig);
        if (!pushed) return false;
        // Publish the bit FIRST, wake only if we are the producer that raised it. Order matters more
        // than it looks -- see Channel::push/wake.
        if (task_notify_.publish(from)) wake_if_parked(my_ring, sig);
        return true;
    }

    // Batch dispatch pushes quietly, then flushes once per producer/consumer pair per
    // parse pass. A consumer may decide to sleep between push and flush, so its pre-park
    // inbound check examines queue depths as well as notification masks. A successful
    // quiet push must eventually be followed by the producer's flush.
    bool post_task_quiet(uint32_t from, const Task& t, LoopSignals& sig) {
        if (!sig.age_sample_rate) return task_in_->push(from, t, sig);
        return task_in_->push_prepared(
            from, t, sig, [&](Task& queued) { queued.enqueue_us_low = sig.next_age_stamp(); });
    }
    bool post_tasks_quiet(uint32_t from, const Task* tasks, uint32_t count, LoopSignals& sig) {
        if (!sig.age_sample_rate) return task_in_->push_batch(from, tasks, count, sig);
        return task_in_->push_batch_prepared(from, tasks, count, sig, [&](Task& queued) {
            queued.enqueue_us_low = sig.next_age_stamp();
        });
    }
    uint32_t task_free_slots(uint32_t from) const { return task_in_->producer_free_slots(from); }
    // Fused task transport has exactly kInboxSlots per producer for its lifetime. These
    // entry points bypass reservation-credit ceilings and dynamic split-mode geometry.
    uint32_t iofused_task_free_slots(uint32_t from) const {
        return task_in_->fused_private_free_slots<kInboxSlots>(from);
    }
    bool post_iofused_task_quiet(uint32_t from, const Task& task, LoopSignals& sig) {
        if (!sig.age_sample_rate) return task_in_->push_fused_private<kInboxSlots>(from, task, sig);
        return task_in_->push_fused_private_prepared<kInboxSlots>(
            from, task, sig, [&](Task& queued) { queued.enqueue_us_low = sig.next_age_stamp(); });
    }
    bool post_iofused_task(uint32_t from, const Task& task, Ring& my_ring, LoopSignals& sig) {
        if (!post_iofused_task_quiet(from, task, sig)) return false;
        if (task_notify_.publish(from)) wake_if_parked(my_ring, sig);
        return true;
    }
    bool post_iofused_tasks_quiet(uint32_t from, const Task* tasks, uint32_t count,
                                  LoopSignals& sig) {
        if (!sig.age_sample_rate)
            return task_in_->push_fused_private_batch<kInboxSlots>(from, tasks, count, sig);
        return task_in_->push_fused_private_batch_prepared<kInboxSlots>(
            from, tasks, count, sig,
            [&](Task& queued) { queued.enqueue_us_low = sig.next_age_stamp(); });
    }
    bool reserve_task_slots(uint32_t from, uint32_t count) {
        return task_in_->reserve(from, count);
    }
    void cancel_task_reservation(uint32_t from, uint32_t count) {
        task_in_->cancel_reservation(from, count);
    }
    void post_task_reserved_quiet(uint32_t from, const Task& task, LoopSignals& sig) {
        if (!sig.age_sample_rate) {
            task_in_->push_reserved(from, task);
            return;
        }
        task_in_->push_reserved_prepared(
            from, task, [&](Task& queued) { queued.enqueue_us_low = sig.next_age_stamp(); });
    }
    void flush_task_notify(uint32_t from, Ring& my_ring, LoopSignals& sig) {
        if (task_notify_.publish(from)) wake_if_parked(my_ring, sig);
    }
    bool post_client(uint32_t from, Client* c, Ring& my_ring, LoopSignals& sig) {
        if (!client_in_[from].push_prepared(c, sig, [&](auto&) {
                client_pending_.fetch_add(1, std::memory_order_relaxed);
            })) return false;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (client_notify_.set(from)) wake_if_parked(my_ring, sig);
        return true;
    }
    bool post_release(uint32_t from, const BorrowRelease& r, Ring& my_ring, LoopSignals& sig) {
        if (!release_in_[from].push_prepared(r, sig, [&](auto&) {
                release_pending_.fetch_add(1, std::memory_order_relaxed);
            })) return false;
        if (release_notify_.set(from)) wake_if_parked(my_ring, sig);
        return true;
    }
    bool post_client_transfer(uint32_t from, const ClientTransfer& transfer, Ring& my_ring,
                              LoopSignals& sig) {
        if (!transfer_in_[from].push_prepared(transfer, sig, [&](auto&) {
                transfer_pending_.fetch_add(1, std::memory_order_relaxed);
            })) return false;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (transfer_notify_.set(from)) wake_if_parked(my_ring, sig);
        return true;
    }
    uint32_t client_transfer_free_slots(uint32_t from) const {
        return transfer_in_[from].producer_free_slots();
    }

    // Pub/sub payloads use one cold MPSC inbox per owning IO, but wake through the
    // client_in mesh.  `true` means the caller owns posting the single nullptr marker for this
    // non-empty burst.  The mutex is never touched before the first pub/sub command.
    bool post_pubsub_event(PubSubEvent* event) {
        std::lock_guard<std::mutex> lock(pubsub_mu_);
        pubsub_events_.push_back(event);
        if (pubsub_notified_) return false;
        pubsub_notified_ = true;
        return true;
    }

    // Keyless expiry/eviction events originate on EX.  Reserve the ordinary producer lane marker
    // before making the payload visible, and never spin if that SPSC lane is full.  Holding the
    // cold inbox mutex closes the marker-before-payload race with the IO consumer.
    bool post_pubsub_event_nonblocking(uint32_t from, PubSubEvent* event, Ring& producer_ring,
                                       LoopSignals& sig) {
        std::lock_guard<std::mutex> lock(pubsub_mu_);
        if (!pubsub_notified_) {
            if (!post_client(from, nullptr, producer_ring, sig)) return false;
            pubsub_notified_ = true;
        }
        pubsub_events_.push_back(event);
        return true;
    }

    void take_pubsub_events(std::deque<PubSubEvent*>& out) {
        std::lock_guard<std::mutex> lock(pubsub_mu_);
        out.swap(pubsub_events_);
        pubsub_notified_ = false;
    }

    // ---- draining (consumer side) ---------------------------------------------------------------
    // Visits only FLAGGED producers, so cost tracks active producers rather than possible ones. The
    // bits are TAKEN before the channels are drained -- see NotifyMask on why the reverse order
    // loses a push that lands mid-drain.
    template <bool IofusedPrivateQueue = false, typename Fn>
    uint32_t drain_tasks(Fn&& fn) {
        uint32_t n = 0;
        for (uint32_t w = 0; w < NotifyMask::kWords; w++) {
            uint64_t bits = task_notify_.take(w);
            while (bits) {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                const uint32_t p = w * 64 + b;
                if (p >= nchan_) continue;
                Task t;
                auto recv = [&] {
                    if constexpr (IofusedPrivateQueue)
                        return task_in_->recv_fused_private<kInboxSlots>(p, t);
                    else
                        return task_in_->recv(p, t);
                };
                while (recv()) {
                    uint64_t age = 0;
                    if (t.enqueue_us_low && sig_.observe_queue_delay(t.enqueue_us_low, age))
                        sig_.observe_oldest_age(age);
                    fn(t);
                    task_in_->retire(p);
                    n++;
                }
            }
        }
        return n;
    }

    template <bool IofusedPrivateQueue = false, typename Fn, typename Clock>
    uint32_t drain_tasks_budgeted(FusedDrainBudget& budget, Fn&& fn, bool unmasked, Clock&& clock) {
        static_assert(std::is_trivially_copyable_v<Task> && std::is_trivially_destructible_v<Task>);
        alignas(Task) std::byte storage[sizeof(Task) * kGenthreadExBatchOps];
        auto& batch = *reinterpret_cast<Task(*)[kGenthreadExBatchOps]>(storage);
        auto recv = [&](uint32_t p, uint32_t slot) {
            Task task;
            const bool received = [&] {
                if constexpr (IofusedPrivateQueue)
                    return task_in_->recv_fused_private<kInboxSlots>(p, task);
                else
                    return task_in_->recv(p, task);
            }();
            if (!received) return false;
            uint64_t age = 0;
            if (task.enqueue_us_low && sig_.observe_queue_delay(task.enqueue_us_low, age))
                sig_.observe_oldest_age(age);
            std::construct_at(&batch[slot], task);
            return true;
        };
        return budget.drain(task_notify_, *task_in_, nchan_, unmasked, recv,
                            [&](uint32_t n) { fn(batch, n); }, clock);
    }

    // Snapshot drains take at most LaneCap tasks per producer per call. A capped
    // producer's flag is restored so its remainder is visible on the next owner pass,
    // as in drain_task_producer_chunks. Separate templates keep the unbounded drain
    // instantiations independent; ExLoopT::drain_tasks_snapshot uses the capped forms.
    template <bool IofusedPrivateQueue, uint32_t LaneCap, typename Fn>
    uint32_t drain_tasks_capped(Fn&& fn, bool* hit_bound = nullptr) {
        static_assert(LaneCap != 0);
        uint32_t n = 0;
        for (uint32_t w = 0; w < NotifyMask::kWords; w++) {
            uint64_t bits = task_notify_.take(w);
            uint64_t capped = 0;
            while (bits) {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                const uint32_t p = w * 64 + b;
                if (p >= nchan_) continue;
                Task t;
                auto recv = [&] {
                    if constexpr (IofusedPrivateQueue)
                        return task_in_->recv_fused_private<kInboxSlots>(p, t);
                    else
                        return task_in_->recv(p, t);
                };
                uint32_t taken = 0;
                while (recv()) {
                    uint64_t age = 0;
                    if (t.enqueue_us_low && sig_.observe_queue_delay(t.enqueue_us_low, age))
                        sig_.observe_oldest_age(age);
                    fn(t);
                    task_in_->retire(p);
                    n++;
                    if (++taken == LaneCap) {
                        if (hit_bound) *hit_bound = true;
                        capped |= 1ull << b;
                        break;
                    }
                }
            }
            if (capped) task_notify_.restore(w, capped);
        }
        return n;
    }

    template <bool IofusedPrivateQueue, uint32_t LaneCap, typename Fn>
    uint32_t drain_tasks_unmasked_capped(Fn&& fn, bool* hit_bound = nullptr) {
        // Capture notifications before the independent audit, as on masked
        // drains. Leaving them set would revisit the same empty lanes next pass.
        // A racing publication after this take retains its bit for a later turn.
        for (uint32_t word = 0; word < NotifyMask::kWords; ++word)
            (void)task_notify_.take(word);
        static_assert(LaneCap != 0);
        uint32_t n = 0;
        Task t;
        for (uint32_t p = 0; p < nchan_; p++) {
            auto recv = [&] {
                if constexpr (IofusedPrivateQueue)
                    return task_in_->recv_fused_private<kInboxSlots>(p, t);
                else
                    return task_in_->recv(p, t);
            };
            uint32_t taken = 0;
            while (recv()) {
                uint64_t age = 0;
                if (t.enqueue_us_low && sig_.observe_queue_delay(t.enqueue_us_low, age))
                    sig_.observe_oldest_age(age);
                fn(t);
                task_in_->retire(p);
                n++;
                if (++taken == LaneCap) {
                    if (hit_bound) *hit_bound = true;
                    task_notify_.restore((p >> 6) & (NotifyMask::kWords - 1), 1ull << (p & 63));
                    break;
                }
            }
        }
        return n;
    }

    // Armed read-local scheduling consumes at most one quantum per producer named by
    // this pass's mask. batch_boundary runs only after the task completing an execution
    // batch reaches the per-item retired frontier. Capped producers are re-notified;
    // an exactly empty lane may cause one empty check, but a nonempty lane cannot wedge.
    template <bool IofusedPrivateQueue = false, typename Fn, typename BatchBoundary>
    uint32_t drain_task_producer_chunks(uint32_t per_producer_limit, Fn&& fn,
                                        BatchBoundary&& batch_boundary, bool unmasked = false) {
        if (!per_producer_limit) std::abort();
        uint32_t n = 0;
        auto take_lane = [&](uint32_t producer) {
            uint32_t drained = 0;
            Task task;
            auto recv = [&] {
                if constexpr (IofusedPrivateQueue)
                    return task_in_->recv_fused_private<kInboxSlots>(producer, task);
                else
                    return task_in_->recv(producer, task);
            };
            while (drained < per_producer_limit && recv()) {
                uint64_t age = 0;
                if (task.enqueue_us_low && sig_.observe_queue_delay(task.enqueue_us_low, age))
                    sig_.observe_oldest_age(age);
                const bool completed_batch = fn(task);
                task_in_->retire(producer);
                drained++;
                n++;
                if (completed_batch) batch_boundary();
            }
            if (drained == per_producer_limit) {
                (void)task_notify_.set(producer);
            }
        };

        if (unmasked) {
            for (uint32_t word = 0; word < NotifyMask::kWords; ++word)
                (void)task_notify_.take(word);
            for (uint32_t producer = 0; producer < nchan_; producer++) take_lane(producer);
            return n;
        }
        for (uint32_t word = 0; word < NotifyMask::kWords; word++) {
            uint64_t bits = task_notify_.take(word);
            while (bits) {
                const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                const uint32_t producer = word * 64 + bit;
                if (producer < nchan_) take_lane(producer);
            }
        }
        return n;
    }

    // Bounded owner-work hint. Visit only producers whose task-notify bit names actual
    // queued work. A producer racing the peek is harmless: the next modulo chunk or the
    // mask-independent idle audit drains it, and this hint alone never controls correctness.
    uint32_t notified_task_depth_capped(uint32_t cap) const {
        uint32_t depth = 0;
        for (uint32_t word = 0; word < NotifyMask::kWords && depth < cap; word++) {
            uint64_t bits = task_notify_.peek(word);
            while (bits && depth < cap) {
                const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                const uint32_t producer = word * 64 + bit;
                if (producer >= nchan_) continue;
                depth += std::min(cap - depth, task_in_->depth(producer));
            }
        }
        return depth;
    }

    template <typename Fn>
    uint32_t drain_clients(Fn&& fn) {
        uint32_t n = 0;
        for (uint32_t w = 0; w < NotifyMask::kWords; w++) {
            uint64_t bits = client_notify_.take(w);
            while (bits) {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                const uint32_t p = w * 64 + b;
                if (p >= nchan_) continue;
                Client* c = nullptr;
                while (client_in_[p].recv(c)) {
                    fn(c);
                    client_in_[p].retire();
                    n++;
                }
            }
        }
        if (n) client_pending_.fetch_sub(n, std::memory_order_release);
        return n;
    }

    template <typename Fn>
    uint32_t drain_releases(Fn&& fn) {
        uint32_t n = 0;
        for (uint32_t w = 0; w < NotifyMask::kWords; w++) {
            uint64_t bits = release_notify_.take(w);
            while (bits) {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                const uint32_t p = w * 64 + b;
                if (p >= nchan_) continue;
                BorrowRelease r;
                while (release_in_[p].recv(r)) {
                    fn(r);
                    release_in_[p].retire();
                    n++;
                }
            }
        }
        if (n) release_pending_.fetch_sub(n, std::memory_order_release);
        return n;
    }

    template <typename Fn>
    uint32_t drain_client_transfers(Fn&& fn) {
        uint32_t n = 0;
        for (uint32_t w = 0; w < NotifyMask::kWords; w++) {
            uint64_t bits = transfer_notify_.take(w);
            while (bits) {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                const uint32_t p = w * 64 + b;
                if (p >= nchan_) continue;
                ClientTransfer transfer;
                while (transfer_in_[p].recv(transfer)) {
                    fn(transfer);
                    transfer_in_[p].retire();
                    n++;
                }
            }
        }
        if (n) transfer_pending_.fetch_sub(n, std::memory_order_release);
        return n;
    }

    // The current role-tenure ring peers poke to wake this physical thread. A role edge publishes
    // its already-provisioned opposite ring before that new loop acknowledges ready.
    void set_ring(Ring* r) { ring_.store(r, std::memory_order_release); }
    Ring* ring() const { return ring_.load(std::memory_order_acquire); }

    std::vector<Shard*>& shards() { return shards_; }  // Ex role
    const std::vector<Shard*>& shards() const { return shards_; }
    std::vector<Client*>& clients() { return clients_; }  // Ifid role
    uint32_t client_count() const { return client_count_.load(std::memory_order_acquire); }
    void add_client(Client* client) {
        clients_.push_back(client);
        auto& counts = exec1s_counters[id_];
        counts.clients_live = clients_.size();
        counts.clients_peak = std::max(counts.clients_peak, counts.clients_live);
        client_count_.fetch_add(1, std::memory_order_release);
    }
    bool remove_client(Client* client) {
        auto found = std::find(clients_.begin(), clients_.end(), client);
        if (found == clients_.end()) return false;
        *found = clients_.back();
        clients_.pop_back();
        exec1s_counters[id_].clients_live = clients_.size();
        if (client_count_.fetch_sub(1, std::memory_order_release) == 0) std::abort();
        return true;
    }

    // One reporting surface with common units across loop roles, so controller folds
    // compare the same quantities rather than treating CPU time as productive work.
    LoopSignals& sig() { return sig_; }

    // IO-only INFO surface. Published for each IO tenure when IoLoop binds its send engine; INFO then
    // sums the engine's single-writer counters with the same exceptional cross-thread read shape
    // used for sig(). Executor threads leave this null because they do not send.
    void set_wb_engine(WbEngine* engine) { wb_engine_.store(engine, std::memory_order_release); }
    WbEngine* wb_engine() const { return wb_engine_.load(std::memory_order_acquire); }

    // Sample inbound pressure at most once per 100 microseconds using the pass's cached
    // clock. This bounds full-channel scans and gives depth_sum/depth_samples a time
    // basis rather than weighting thousands of idle iterations as separate samples.
    bool /* TOMO_TOOL_BIND sample_depth */ sample_depth(uint64_t cached_now_us) {
        sig_.cached_now_us = cached_now_us;
        if (cached_now_us < depth_sample_next_us_) return false;
        depth_sample_next_us_ = cached_now_us + 100;
        uint64_t d = 0;
        uint64_t inbox_age_us = 0;
        bool inbox_age_observed = false;
        // A fused IO also consumes tasks. Parked transactions can keep its loop busy,
        // so an idle-only unmasked drain cannot guarantee progress; the periodic sweep
        // repairs task notifications while it is busy too.
        const bool task_consumer = role() == Role::Ex || fused_executor_context_;
        const bool sample_inbox_age = sig_.age_sample_rate && task_consumer;
        uint64_t task_bits[NotifyMask::kWords]{};
        for (uint32_t i = 0; i < nchan_; i++) {
            const uint32_t task_depth = task_in_->sample_depth(i);
            d += task_depth;
            // The 100-microsecond sweep visits every producer: republish a missing summary
            // bit whenever its lane is nonempty. drain_tasks_unmasked before park supplies
            // a second mask-independent progress check.
            if (task_consumer && task_depth) task_bits[i >> 6] |= uint64_t{1} << (i & 63);
            // An empty lane has no age sample. Its retired slot may still carry the previous
            // low-32-bit stamp, so consulting newest_nonzero() here would feed stale/sentinel age
            // into the EWMA after the queue drained.
            if (sample_inbox_age && task_depth) {
                const uint32_t stamp = task_in_->newest_nonzero(
                    i, [](const Task& task) { return task.enqueue_us_low; });
                if (stamp) {
                    uint64_t age = 0;
                    if (sig_.sampled_age(stamp, age)) {
                        inbox_age_us = std::max(inbox_age_us, age);
                        inbox_age_observed = true;
                    }
                }
            }
        }
        if (task_consumer) {
            for (uint32_t word = 0; word < NotifyMask::kWords; ++word) {
                const auto missing = task_bits[word] & ~task_notify_.peek(word);
                if (missing) task_notify_.restore(word, missing);
            }
        }
        // Preserve the measured quantity: actual head/tail depths, including
        // unnotified work. The independent occupancy guard proves an entire cold
        // family empty; a nonzero count still samples every lane of that family.
        if (client_pending_.load(std::memory_order_acquire))
            for (uint32_t i = 0; i < nchan_; ++i) d += client_in_[i].depth();
        if (release_pending_.load(std::memory_order_acquire))
            for (uint32_t i = 0; i < nchan_; ++i) d += release_in_[i].depth();
        if (transfer_pending_.load(std::memory_order_acquire))
            for (uint32_t i = 0; i < nchan_; ++i) d += transfer_in_[i].depth();
        sig_.depth_sum += d;
        sig_.depth_samples++;
        if (sample_inbox_age) {
            if (inbox_age_observed)
                sig_.observe_oldest_age(inbox_age_us);
            else
                sig_.clear_oldest_age();
        }
        return true;
    }

    // All inbound families share this physical worker's existing park word.
    // Publish once instead of writing 3N channel flags. The queue-depth audits,
    // notify publication and fence are unchanged. ALWAYS re-check after arming:
    // a producer that pushed just before the flag was set would not have woken us.
    void arm_blocked() {
        parked_.store(true, std::memory_order_release);
        // The other half of the Dekker pair: publishing blocked intent is a store, and
        // the role-specific inbound recheck is a load of a different location. Without
        // this fence, the load can precede the store, letting a producer see unblocked
        // while the consumer sees no work. This fence runs only on the sleep path.
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    void clear_blocked() {
        parked_.store(false, std::memory_order_release);
    }
    bool parked() const { return parked_.load(std::memory_order_acquire); }

    // Read-local QSBR publication. A reader publishes once at the coarse rotation boundary,
    // never per operation. Parked shares this word with the tick so a grace scan cannot accept a
    // stale separate parked=true after the thread has resumed probing foreign stores. Sequential
    // consistency orders the park/resume edge with that scan; it is paid only at rotation/park.
    void publish_read_local_tick(uint64_t tick) {
        if (tick & kReadLocalParkedBit) std::abort();
        if (!read_local_state_) std::abort();
        read_local_state_->tick.store(tick, std::memory_order_seq_cst);
    }
    void publish_read_local_parked(uint64_t tick) {
        if (tick & kReadLocalParkedBit) std::abort();
        if (!read_local_state_) std::abort();
        // No owner work runs while parked; release only already-graced reserve.
        if (auto* cache = read_local_state_->retire_sink.block_cache) cache->release_all();
        read_local_state_->tick.store(tick | kReadLocalParkedBit, std::memory_order_seq_cst);
    }
    void resume_read_local_tick() {
        if (!read_local_state_) std::abort();
        const uint64_t publication = read_local_state_->tick.load(std::memory_order_seq_cst);
        if (!(publication & kReadLocalParkedBit)) std::abort();
        // First make this participant visibly active with its conservative pre-wait tick. The
        // caller then samples the global epoch and republishes before it may probe a foreign slot.
        read_local_state_->tick.store(publication & ~kReadLocalParkedBit,
                                      std::memory_order_seq_cst);
    }
    void refresh_read_local_quiescence(uint64_t tick) {
        if (tick & kReadLocalParkedBit) std::abort();
        if (!read_local_state_) std::abort();
        const uint64_t publication = read_local_state_->tick.load(std::memory_order_seq_cst);
        read_local_state_->tick.store(tick | (publication & kReadLocalParkedBit),
                                      std::memory_order_seq_cst);
    }
    uint64_t read_local_publication() const {
        if (!read_local_state_) std::abort();
        return read_local_state_->tick.load(std::memory_order_seq_cst);
    }
    void set_read_local_lane_active(bool active) {
        if (!read_local_state_ || !read_local_state_->retire_sink.defer) std::abort();
        read_local_state_->lane_active.store(active, std::memory_order_release);
    }
    bool read_local_lane_active() const {
        return read_local_state_ && read_local_state_->lane_active.load(std::memory_order_acquire);
    }
    static bool read_local_publication_parked(uint64_t publication) {
        return (publication & kReadLocalParkedBit) != 0;
    }
    static uint64_t read_local_publication_tick(uint64_t publication) {
        return publication & ~kReadLocalParkedBit;
    }

    void bind_read_local_retire_sink(ReadLocalRetireSink sink) {
        if (!read_local_state_ || !sink.defer) std::abort();
        read_local_state_->retire_sink = sink;
    }
    ReadLocalRetireSink read_local_retire_sink() const {
        if (!read_local_state_ || !read_local_state_->retire_sink.defer) std::abort();
        return read_local_state_->retire_sink;
    }
    // The nullable form, for the shard-ownership edge in Server. A thread has no sink with the
    // lane disarmed; the edge must be able to ask without
    // knowing which, and must be able to tell "disarmed" from "armed but unbound" -- the latter is
    // a boot-order defect, and the caller aborts on it rather than moving a shard to an owner that
    // cannot retire for it.
    const ReadLocalRetireSink* read_local_retire_sink_or_null() const {
        if (!read_local_state_ || !read_local_state_->retire_sink.defer) return nullptr;
        return &read_local_state_->retire_sink;
    }
    // Bytes this owner is holding in its armed-write block cache: allocated from the allocator's
    // point of view, free from the keyspace's. Deliberately NOT in used_memory / MEMORY STATS /
    // the maxmemory budget, so INFO reports it on its own line. Read by INFO from another thread
    // with a relaxed atomic load: staleness is allowed, a C++ data race is not. The lists and
    // per-class counters remain private to their owner.
    size_t read_local_block_cache_bytes() const {
        if (!read_local_state_) return 0;
        const KvBlockCache* cache = read_local_state_->retire_sink.block_cache;
        return cache ? cache->bytes.load(std::memory_order_relaxed) : 0;
    }
    uint64_t read_local_block_cache_counter(KvBlockCache::Counter counter) const {
        const auto* sink = read_local_retire_sink_or_null();
        return sink && sink->block_cache
            ? sink->block_cache->counters[counter].load(std::memory_order_relaxed) : 0;
    }
    // The idle path scans every channel directly before parking. Hot drains use masks
    // to visit only active producers, but a missing notification bit must not strand a
    // queued item indefinitely. Queue publication supplies the release edge used by the
    // blocked protocol; the mask-independent drain and subsequent inbound recheck keep
    // summary hints from becoming the sole progress mechanism.
    template <bool IofusedPrivateQueue = false, typename Fn>
    uint32_t drain_tasks_unmasked(Fn&& fn) {
        // Capture notifications before the independent audit, as on masked
        // drains. Leaving them set would revisit the same empty lanes next pass.
        // A racing publication after this take retains its bit for a later turn.
        for (uint32_t word = 0; word < NotifyMask::kWords; ++word)
            (void)task_notify_.take(word);
        uint32_t n = 0;
        Task t;
        for (uint32_t p = 0; p < nchan_; p++) {
            auto recv = [&] {
                if constexpr (IofusedPrivateQueue)
                    return task_in_->recv_fused_private<kInboxSlots>(p, t);
                else
                    return task_in_->recv(p, t);
            };
            while (recv()) {
                uint64_t age = 0;
                if (t.enqueue_us_low && sig_.observe_queue_delay(t.enqueue_us_low, age))
                    sig_.observe_oldest_age(age);
                fn(t);
                task_in_->retire(p);
                n++;
            }
        }
        return n;
    }
    template <typename Fn>
    uint32_t drain_clients_unmasked(Fn&& fn) {
        // Count reservations precede queue publication; retire removes them only
        // after callbacks. Zero is an independent empty witness even if a notify
        // hint was lost. An in-flight producer can only cause an extra scan.
        if (!client_pending_.load(std::memory_order_acquire)) return 0;
        uint32_t n = 0;
        Client* c = nullptr;
        for (uint32_t p = 0; p < nchan_; p++)
            while (client_in_[p].recv(c)) {
                fn(c);
                client_in_[p].retire();
                n++;
            }
        if (n) client_pending_.fetch_sub(n, std::memory_order_release);
        return n;
    }
    template <typename Fn>
    uint32_t drain_releases_unmasked(Fn&& fn) {
        // Count reservations precede queue publication; retire removes them only
        // after callbacks. Zero is an independent empty witness even if a notify
        // hint was lost. An in-flight producer can only cause an extra scan.
        if (!release_pending_.load(std::memory_order_acquire)) return 0;
        uint32_t n = 0;
        BorrowRelease r;
        for (uint32_t p = 0; p < nchan_; p++)
            while (release_in_[p].recv(r)) {
                fn(r);
                release_in_[p].retire();
                n++;
            }
        if (n) release_pending_.fetch_sub(n, std::memory_order_release);
        return n;
    }
    template <typename Fn>
    uint32_t drain_client_transfers_unmasked(Fn&& fn) {
        // Count reservations precede queue publication; retire removes them only
        // after callbacks. Zero is an independent empty witness even if a notify
        // hint was lost. An in-flight producer can only cause an extra scan.
        if (!transfer_pending_.load(std::memory_order_acquire)) return 0;
        uint32_t n = 0;
        ClientTransfer transfer;
        for (uint32_t p = 0; p < nchan_; p++)
            while (transfer_in_[p].recv(transfer)) {
                fn(transfer);
                transfer_in_[p].retire();
                n++;
            }
        if (n) transfer_pending_.fetch_sub(n, std::memory_order_release);
        return n;
    }

    // ---- the wb slot table: this thread AS A SENDER --------------------------------------------
    // Maps ready-mask bit -> the client it names. Owned and mutated ONLY by this thread; producers
    // never touch it -- they read the slot index off the Client and set a bit.
    static constexpr uint32_t kNoWbSlot = UINT32_MAX;

    uint32_t assign_wb_slot(Client* c) {
        uint32_t s;
        if (!free_slots_.empty()) {
            s = free_slots_.back();
            free_slots_.pop_back();
        } else if (slots_.size() < ReadyMask::kSlots) {
            s = static_cast<uint32_t>(slots_.size());
            slots_.push_back(nullptr);
            slot_words_ = static_cast<uint32_t>((slots_.size() + 63) / 64);
        } else
            return kNoWbSlot;  // table full: caller stays on the channel path
        slots_[s] = c;
        return s;
    }
    bool reserve_wb_slots(uint32_t incoming) {
        const size_t wanted = std::min<size_t>(ReadyMask::kSlots, slots_.size() + incoming);
        try {
            slots_.reserve(wanted);
            free_slots_.reserve(ReadyMask::kSlots);
            return true;
        } catch (...) {
            return false;
        }
    }
    void release_wb_slot(uint32_t s) {
        if (s == kNoWbSlot || s >= slots_.size()) return;
        ready_.clear(s);
        slots_[s] = nullptr;
        free_slots_.push_back(s);
    }
    Client* wb_slot_client(uint32_t s) { return s < slots_.size() ? slots_[s] : nullptr; }

    // Exact sender-private high-water word. Assignment alone grows slots_; reserve changes
    // capacity, and release/reuse never shrink the high water. Thus even a late notification
    // for a released slot is drained, while no producer can name a word above this bound.
    uint32_t wb_slot_words() const { return slot_words_; }

    ReadyMask& ready() { return ready_; }

    // Producer side of the park protocol for ready and inbound-channel edges.
    // The caller publishes the payload and notify bit before checking this word;
    // arm_blocked's fence and full inbound recheck retain the original handshake.
    void wake_if_parked(Ring& my_ring, LoopSignals& sig) {
        Ring* peer = ring();
        if (peer && parked_.load(std::memory_order_acquire)) {
            my_ring.msg_to(*peer, ur_tag(UrKind::Wake, nullptr));
            sig.wakes_sent++;
        }
    }

    // Park predicates must match what the current loop can actually drain. A generic union of all
    // channel families turns one misrouted/stale entry into a permanent busy-spin: the loop sees
    // work forever, but none of its drain functions can consume that family.
    bool any_io_inbound() const {
        if (ready_.any()) return true;
        if (client_notify_.any() || transfer_notify_.any()) return true;
        return cold_inbound_depth(client_pending_, client_in_) ||
               cold_inbound_depth(transfer_pending_, transfer_in_);
    }
    // Quantum readiness needs actual debt: notification bits may be stale after
    // an unmasked sweep. Inspect lane depths without consuming or entering the kernel.
    bool long_yield_inbound_ready(bool fused = false) const {
        if (fused && ready_.any()) return true;
        if (cold_inbound_depth(release_pending_, release_in_) ||
            (fused && (cold_inbound_depth(client_pending_, client_in_) ||
                       cold_inbound_depth(transfer_pending_, transfer_in_)))) return true;
        for (uint32_t i = 0; i < nchan_; ++i)
            if (task_in_->depth(i)) return true;
        return false;
    }
    bool any_ex_inbound() const {
        if (task_notify_.any() || release_notify_.any()) return true;
        if (cold_inbound_depth(release_pending_, release_in_)) return true;
        for (uint32_t i = 0; i < nchan_; i++)
            if (task_in_->depth(i)) return true;
        return false;
    }
    bool any_fused_inbound() const {
        if (ready_.any() || task_notify_.any() || client_notify_.any() || release_notify_.any() ||
            transfer_notify_.any())
            return true;
        if (cold_inbound_depth(client_pending_, client_in_) ||
            cold_inbound_depth(release_pending_, release_in_) ||
            cold_inbound_depth(transfer_pending_, transfer_in_)) return true;
        for (uint32_t i = 0; i < nchan_; i++)
            if (task_in_->depth(i)) return true;
        return false;
    }
    bool ex_inbound_quiesced() const {
        for (uint32_t i = 0; i < nchan_; i++)
            if (!task_in_->quiesced(i) || !release_in_[i].quiesced()) return false;
        return true;
    }
    bool client_transfers_quiesced() const {
        for (uint32_t i = 0; i < nchan_; i++)
            if (!transfer_in_[i].quiesced()) return false;
        return true;
    }
    bool io_inbound_quiesced() const {
        if (ready_.any()) return false;
        for (uint32_t i = 0; i < nchan_; i++)
            if (!client_in_[i].quiesced() || !transfer_in_[i].quiesced()) return false;
        return true;
    }

    std::atomic<bool>& stop_flag() { return stop_; }

private:
    // A nonzero reservation still checks actual queue depths: it may precede the
    // tail publication. Zero skips only a proven-empty cold channel family. The
    // independent task audit and the post-arm fence/recheck remain mandatory.
    template <typename Channels>
    bool cold_inbound_depth(const std::atomic<uint32_t>& pending, const Channels& lanes) const {
        if (!pending.load(std::memory_order_acquire)) return false;
        for (uint32_t i = 0; i < nchan_; ++i)
            if (lanes[i].depth()) return true;
        return false;
    }
    friend struct ThreadCtxLayoutLock;
    uint32_t id_ = 0;
    std::atomic<Role> role_{Role::Idle};
    std::atomic<Role> ready_role_{Role::Idle};
    std::atomic<bool> stop_{false};
    bool snapshot_writer_bound_ = false;  // Owner-private snapshot writer binding.
    std::atomic<Ring*> ring_{nullptr};
    void* io_role_context_ = nullptr;
    RolePrepareFn io_role_prepare_ = nullptr;
    RoleCancelFn io_role_cancel_ = nullptr;
    ClientRegistrationPrepareFn client_registration_prepare_ = nullptr;
    ClientRegistrationCancelFn client_registration_cancel_ = nullptr;
    ClientCapacityPrepareFn client_capacity_prepare_ = nullptr;
    int cpu_ = -1;
    uint32_t domain_ = kNoDomain;

    std::unique_ptr<TaskInbox> task_in_;
    LazyArray<ClientChan> client_in_;
    LazyArray<ReleaseChan> release_in_;
    LazyArray<TransferChan> transfer_in_;
    std::unique_ptr<std::atomic<uint64_t>[]> command_counts_;
    uint32_t command_count_size_ = 0;
    // Peer producers read task_in_ through transfer_in_ when posting work. This line
    // holds the exceptional scan-hold counter, so ordinary command accounting does
    // not write the line those producers need. Keep this cache-line separation.
    uint64_t atomic_scan_holds_ = 0;
#if TOMO_SPLIT_BUILD
    FlipFingerprintWriter flip_fingerprint_;
#else
    // The FLIP fingerprint writer is compiled out (tomokv-split only). Its 264 bytes stay as inert
    // padding: they keep the transport pointers above and the owner-written accounting below on
    // their own cache lines, so every ThreadCtx member keeps its offset (layout 1408).
    alignas(8) unsigned char flip_fingerprint_storage_[264];
#endif
    uint64_t atomic_groups_ = 0;
    uint64_t atomic_localfast_ = 0;
    // total_commands_ shares owner-written accounting/fingerprint storage, separate
    // from transport pointers. The flip controller still samples this count, so
    // separation removes transport sharing rather than all peer reads.
    std::atomic<uint64_t> total_commands_{0};
    AtomicAdmissionState atomic_admission_state_;
    ReadyMask ready_;             // as a sender: which of my clients completed work
    std::vector<Client*> slots_;  // slot -> client, sender-owned
    std::vector<uint32_t> free_slots_;
    std::atomic<bool> parked_{false};
    NotifyMask task_notify_;      // "which producers have ops for me"
    NotifyMask client_notify_;    // "which producers have clients for me"
    NotifyMask release_notify_;   // "which producers returned store borrows to me"
    NotifyMask transfer_notify_;  // "which IO producers handed connection ownership to me"
    uint32_t nchan_ = 0;
    // Existing notification-line padding: borrowed GET replies can publish this
    // on every request. Do not add their stores to the age-sampling/owner tail.
    std::atomic<uint32_t> release_pending_{0};
    uint64_t depth_sample_next_us_ = 0;

    // IO-only cold path. A nullptr in client_in is the notification token; payload ownership
    // moves through this queue and is retired by the destination IoLoop.
    std::mutex pubsub_mu_;
    std::deque<PubSubEvent*> pubsub_events_;
    bool pubsub_notified_ = false;

    std::vector<Shard*> shards_;
    std::vector<Client*> clients_;
    std::atomic<uint32_t> client_count_{0};
    // Former owner-private padding; keep cold-channel producer RMWs elsewhere.
    uint32_t slot_words_ = 0;
    LoopSignals sig_;
    // Cold writeback-engine publication; keep it separate from the hot transport fields.
    std::atomic<WbEngine*> wb_engine_{nullptr};
    // Fused executor callbacks occupy the cold tail, outside split-mode transport state.
    void* fused_executor_context_ = nullptr;
    ExecutorProgressFn executor_progress_ = nullptr;
    SnapshotStartFn snapshot_start_ = nullptr;
    static constexpr uint64_t kReadLocalParkedBit = uint64_t{1} << 63;
    // Optional read-local state uses one owning tail pointer; ThreadCtx stays 1408 bytes
    // regardless of whether read-local is enabled.
    std::unique_ptr<ReadLocalThreadState> read_local_state_;
    // Cold channel occupancy uses former tail padding. Counts include accepted
    // pushes not yet published and callbacks not yet retired; task traffic and
    // ready-mask completions never modify this line.
    std::atomic<uint32_t> client_pending_{0}, transfer_pending_{0};
};

struct ThreadCtxLayoutLock {
    static constexpr size_t task_in_offset = offsetof(ThreadCtx, task_in_);
    static constexpr size_t transfer_in_offset = offsetof(ThreadCtx, transfer_in_);
    static constexpr size_t scan_holds_offset = offsetof(ThreadCtx, atomic_scan_holds_);
    static constexpr size_t total_commands_offset = offsetof(ThreadCtx, total_commands_);
    static constexpr size_t slot_words_offset = offsetof(ThreadCtx, slot_words_);
    static constexpr size_t release_pending_offset = offsetof(ThreadCtx, release_pending_);
};

// Offset assertions lock transport/accounting cache-line separation as well as size.
// ThreadCtx is cache-line aligned, so these offsets identify the shared lines.
static_assert(alignof(ThreadCtx) == 64);
static_assert(ThreadCtxLayoutLock::task_in_offset == 72);
static_assert(ThreadCtxLayoutLock::transfer_in_offset == 96);
static_assert(ThreadCtxLayoutLock::scan_holds_offset == 120);
static_assert(ThreadCtxLayoutLock::total_commands_offset == 408);
static_assert(ThreadCtxLayoutLock::slot_words_offset == 956);
static_assert(ThreadCtxLayoutLock::release_pending_offset == 764);
static_assert(ThreadCtxLayoutLock::slot_words_offset / 64 !=
              ThreadCtxLayoutLock::release_pending_offset / 64);
static_assert(sizeof(ThreadCtx) == 1408,
              "read-local state must stay out of the baseline ThreadCtx allocation");
#if TOMO_SPLIT_BUILD
static_assert(sizeof(FlipFingerprintWriter) == 264 && alignof(FlipFingerprintWriter) == 8,
              "the default build pads ThreadCtx with exactly the compiled-out fingerprint writer");
#endif

}  // namespace tomo
