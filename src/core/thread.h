// Physical worker state, runtime role and inbound transports, shared by server.h and
// the IO/executor loops. There is no fixed inclusion point. A role is runtime state:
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
// A door goes up behind every item (docs/design/sleep-and-wakeup.md). Private state follows the physical worker
// across roles.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>
#include "../base/geometry.h"
#include "shard.h"
#include "signal.h"
#include "fused_drain_budget.h"
#include "../net/rob.h"  // ReadLocalArmStats: the armed lane's cold arm-on-demand counters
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

static_assert(kMaxThreads == NotifyMask::kBits && kMaxThreads < Router::kNoOwner);
static_assert(kMaxShards <= kNumBuckets);
static_assert(task_lane_slots(kMaxThreads, UINT8_MAX + 1u) > 0,
              "the maximum boot geometry must fit the local uint16 ring");

enum class Role : uint8_t { Idle = 0, Ifid = 1 };

// Owned by the physical connection-serving thread, independent of shard ownership: its part of the
// open multi-key work (atomic_admission.h). The first and the last group update
// Server::atomic_activity_. This fixed cache line owns no allocations or blocking operations.
struct alignas(64) AtomicAdmissionState {
    // Groups opened here and not yet retired. Read by Server::atomic_inflight, written by the owner.
    std::atomic<uint32_t> active{0};
    atomic_window::Visit visit = atomic_window::Visit::None;
    bool turn = false;
    // Set by script_window_resume when a connection still holds a frame the window refused. Cleared
    // before every pre-park sweep, which recomputes it.
    bool credit_wait = false;
    std::atomic<uint32_t> reads{0};  // reads with room, for INFO only
    atomic_window::Line queued;
    OwnerCounter deferred_examined{};
    OwnerCounter deferred_examined_max{};
    OwnerCounter deferred_waiting_hwm{};
    // Waiting EXECs still own their receipts. Their total is no longer bounded by the limit.
    uint64_t keys = 0;  // keys of all receipts, including reads
    std::atomic<uint64_t> window_stalls{0};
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
    // Shards are 0..255. Negative values carry the default or a
    // complemented parser rank. Keep the full range of both, with a
    // separate epoch so a stale queue sample cannot mimic a recent one.
    int16_t shard = -1;
    mutable uint16_t enqueue_epoch = 0;
    mutable uint32_t enqueue_us_low = 0;
    ScatterState* scatter = nullptr;

    void stamp(uint64_t us) {
        enqueue_epoch = uint16_t(us >> 32);
        enqueue_us_low = uint32_t(us);
    }
    uint64_t enqueue_us() const { return (uint64_t(enqueue_epoch) << 32) | enqueue_us_low; }

    // After queue age is accounted, only the private task copy reuses the
    // low word. A retry keeps its original start.
    void consumed() { stamp(0); }
    bool cost_resumed() const { return enqueue_us_low != 0; }
    void mark_cost_started() const { enqueue_us_low = 1; }
    // The epoch then counts in how many passes a parked one was looked at again (ExLoop::tell_wait).
    void look() const { enqueue_epoch += enqueue_epoch != UINT16_MAX; }
    uint32_t looks() const { return enqueue_epoch; }

    Task() = default;
    Task(Client* c, uint64_t id, int32_t sid, ScatterState* state)
        : client(c), op_id(id), shard(sid), scatter(state) {
        if (shard != sid) std::abort();
    }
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

// A default-constructed deque allocates a map and a data block even with
// lending disabled. Use that same footprint for an inline FIFO and spill
// only while a real lane is full. Emptying the FIFO frees every spill node.
class ReleaseBacklog {
    using Spill = std::list<BorrowRelease>;
    static constexpr size_t slots =
        (sizeof(std::deque<BorrowRelease>) - sizeof(Spill) - 2 * sizeof(uint32_t)) /
        sizeof(BorrowRelease);
    static_assert(slots > 0);
    BorrowRelease local_[slots];
    uint32_t head_ = 0, size_ = 0;
    Spill spill_;

public:
    bool empty() const { return size_ == 0; }
    const BorrowRelease& front() const { return local_[head_]; }
    void push_back(BorrowRelease item) {
        if (size_ == slots)
            spill_.push_back(item);
        else
            local_[(head_ + size_++) % slots] = item;
    }
    void pop_front() {
        if (spill_.empty())
            --size_;
        else {
            local_[head_] = spill_.front();
            spill_.pop_front();
        }
        head_ = (head_ + 1) % slots;
    }
    bool names(int32_t shard) const {
        const auto match = [shard](const BorrowRelease& item) { return item.shard == shard; };
        for (uint32_t i = 0; i < size_; ++i)
            if (match(local_[(head_ + i) % slots])) return true;
        return std::any_of(spill_.begin(), spill_.end(), match);
    }
};
static_assert(sizeof(ReleaseBacklog) == sizeof(std::deque<BorrowRelease>));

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

#include "task_room.inc"
using ClientChan = Channel<Client*, kChannelSlots>;
using ReleaseChan = Channel<BorrowRelease, kChannelSlots>;
using TransferChan = Channel<ClientTransfer, kChannelSlots>;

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
    OrderFence,  // retired reason, keep the slot for layout compatibility
    HashView,    // tagged peek succeeded, but the captured hash no longer has a matching view
};

// Read-local telemetry belongs to one physical worker in either mode. That worker alone
// increments these plain fields; INFO uses the exceptional cross-thread snapshot shape
// of LoopSignals. This struct supplies no atomic publication, so a general race-free
// concurrent snapshot is not established here. No allocation or back-pressure occurs.
struct ReadLocalStats {
    // Command-level aggregate across locally completed reads. Local keyspace accounting is
    // separate and lookup-based, just like Shard::note_keyspace_read: one MGET contributes one
    // command hit here and one hit or miss per returned element below.
    OwnerCounter hits{};
    OwnerCounter keyspace_hits{};
    OwnerCounter keyspace_misses{};
    OwnerCounter fallback_multi{};
    OwnerCounter fallback_watch{};
    // Context aggregate plus exhaustive sub-reasons. INFO consumers can compute the
    // fallback total from the aggregate without summing its sub-reasons again.
    OwnerCounter fallback_context{};
    OwnerCounter fallback_context_owner_key{};
    OwnerCounter fallback_context_connection_state{};
    OwnerCounter fallback_context_route{};
    OwnerCounter fallback_context_keymiss_notify{};
    OwnerCounter fallback_inflight_write{};
    // Reads demoted because the connection carries writes published before local-read
    // arming. The RYOW ring does not record those writes. The transient lasts at most
    // one ROB drain and is counted separately from a precise in-flight key conflict.
    OwnerCounter fallback_arm_transient{};
    OwnerCounter fallback_atomic_pending{};
    OwnerCounter fallback_missing{};
    OwnerCounter fallback_typed{};
    OwnerCounter fallback_expired{};
    OwnerCounter fallback_seq_churn{};
    OwnerCounter fallback_generation{};
    // Reads sent to the owner only to keep the connection's reads in program order: an older
    // read of the same connection was owner-routed and unfinished, or a demotion wave took every
    // still-pending lane read of the connection with it (rlorder). Occupies the former inert slot,
    // so every telemetry offset stays fixed. Part of fallbacks(); MGETs are not split out.
    OwnerCounter fallback_order_fence{};
    // A full local handle lane defers the unconsumed frame on this IO.
    // Keep the former quota counter at zero for the existing INFO layout.
    OwnerCounter defer_lane_full{};
    OwnerCounter defer_quota{};

    // Command-level MGET telemetry. A local MGET is one hit regardless of its key count. The
    // reason counters are a subset of the aggregate fallback counters above; Missing is absent
    // deliberately because a stable MGET miss is a locally served nil element, not a fallback.
    OwnerCounter mget_local_hits{};
    OwnerCounter mget_fallback_multi{};
    OwnerCounter mget_fallback_watch{};
    OwnerCounter mget_fallback_context{};
    OwnerCounter mget_fallback_context_owner_key{};
    OwnerCounter mget_fallback_context_connection_state{};
    OwnerCounter mget_fallback_context_route{};
    OwnerCounter mget_fallback_context_keymiss_notify{};
    OwnerCounter mget_fallback_inflight_write{};
    OwnerCounter mget_fallback_arm_transient{};
    OwnerCounter mget_fallback_atomic_pending{};
    OwnerCounter mget_fallback_typed{};
    OwnerCounter mget_fallback_expired{};
    OwnerCounter mget_fallback_seq_churn{};
    OwnerCounter mget_fallback_generation{};
    // Order-fence decisions (rlorder): a demotion wave that moved at least one read for order
    // only, or a parse-time fenced read whose connection's previous op was not itself fenced at
    // parse time. An upper bound on fence episodes. Occupies the former inert slot.
    OwnerCounter order_fence_opens{};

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
    enum Reason : uint8_t {
        View,
        Typed,
        Expired,
        AtomicPending,
        SeqChurn,
        OrderFence,
        InflightWrite,
        Other,
        Count
    };
    std::atomic<uint64_t> fallback[Count]{};
    void note_fallback(ReadLocalFallbackReason reason) {
        Reason target = Other;
        switch (reason) {
            case ReadLocalFallbackReason::HashView:
                target = View;
                break;
            case ReadLocalFallbackReason::Typed:
                target = Typed;
                break;
            case ReadLocalFallbackReason::Expired:
                target = Expired;
                break;
            case ReadLocalFallbackReason::AtomicPending:
                target = AtomicPending;
                break;
            case ReadLocalFallbackReason::SeqChurn:
                target = SeqChurn;
                break;
            case ReadLocalFallbackReason::OrderFence:
                target = OrderFence;
                break;
            case ReadLocalFallbackReason::InflightWrite:
                target = InflightWrite;
                break;
            default:
                break;
        }
        fallback[target].fetch_add(1, std::memory_order_relaxed);
    }
};

// Only this reader updates its counters. INFO samples them independently.
// Bytes are private reply bytes actually copied, before discard or Done.
struct ReadLocalCaptureStats {
    struct Result {
        std::atomic<uint64_t> commands{0}, bytes{0};
    };
    Result accepted, pending, generation, topology, expired, typed, view, scratch, keymiss;
    std::atomic<size_t> live_bytes{0}, peak_bytes{0};

    static void note(Result& result, size_t bytes) {
        constexpr auto relaxed = std::memory_order_relaxed;
        result.commands.store(result.commands.load(relaxed) + 1, relaxed);
        result.bytes.store(result.bytes.load(relaxed) + bytes, relaxed);
    }
    Result& declined(ReadLocalFallbackReason reason) {
        using R = ReadLocalFallbackReason;
        switch (reason) {
            case R::AtomicPending:
                return pending;
            case R::Generation:
                return generation;
            case R::SeqChurn:
                return topology;
            case R::Expired:
                return expired;
            case R::Typed:
                return typed;
            case R::HashView:
                return view;
            case R::ContextRoute:
                return scratch;
            case R::ContextKeymissNotify:
                return keymiss;
            default:
                std::abort();
        }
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
    ReadLocalCaptureStats capture_stats{};
};
static_assert(offsetof(ReadLocalThreadState, lane_active) == 368,
              "resize retirement adds two cold sink hooks to the optional sidecar");
static_assert(sizeof(ReadLocalThreadState) ==
                  376 + sizeof(ReadLocalHashStats) + sizeof(ReadLocalCaptureStats),
              "capture diagnostics live only in the optional sidecar");

// The doors of a worker: every place where another worker leaves work for it (docs/design/sleep-and-wakeup.md).
// Whoever adds one names its word in ThreadCtx::door_of(); the look before sleeping then sees it.
enum class Door : uint8_t {
    Ready,     // replies that are complete, one bit per connection
    Task,      // commands for the shards of this worker
    Client,    // connections: completions, accepted sockets, a marker for the pub/sub inbox
    Release,   // values that a reply had borrowed
    Transfer,  // connections that change their worker
    Owner,     // a transaction moved on, or a read ran here without a task
    Room,      // a channel that had refused something has room again
    Count
};
// What became of an item. Kept: it was refused and still belongs to the caller.
enum class [[nodiscard]] Posted : bool { Kept, Yes };
template <Door D>
struct DoorItemOf;  // the doors that ThreadCtx::post() serves so far
template <>
struct DoorItemOf<Door::Client> {
    using type = Client*;
};
template <>
struct DoorItemOf<Door::Release> {
    using type = BorrowRelease;
};
template <Door D>
using DoorItem = typename DoorItemOf<D>::type;

// Owns one physical worker's inbox allocations, notification masks and private vectors;
// Shard/Client/ring/callback pointers are borrowed. Boot initializes storage; each
// producer posts only through its own SPSC lane, and the physical owner drains it.
// Shard membership and retire sinks move together under the Server transfer fence.
// Bounded posts return false on a full producer lane and leave the item with the caller.
// Callers retain/retry, spin, or reserve capacity first: post_task_reserved_quiet returns
// void, and a client-transfer push failure after preflight aborts. post_pubsub_event differs:
// it always queues the event; true assigns the nullptr wake marker, false must not retry it.
// Allocation helpers may return false or throw as their signatures/bodies specify. Ordinary
// methods do not synchronize private vectors; remote access requires a drained owner.
class /* TOMO_TOOL_BIND ThreadCtx */ ThreadCtx {
    friend struct FusedDrainTest;
    friend struct ListenerState;
    friend uint32_t xshard_flush_snapshot_progress(Server&, ThreadCtx&);

public:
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
    void init(uint32_t id, Role r, uint32_t nthreads, uint32_t age_sample_rate,
              bool wire_loans = true) {
        id_ = id;
        exec1s_counters[id_] = {};
        role_.store(r, std::memory_order_relaxed);
        nchan_ = nthreads;
        client_in_ = make_lazy_array<ClientChan>(nthreads);
        if (wire_loans) release_in_ = make_lazy_array<ReleaseChan>(nthreads);
        transfer_in_.reset();
        sig_.configure_age_sampling(age_sample_rate);
    }

private:
    // Only initial provisioning, producer setup and cold memory snapshots
    // synchronize here. Once installed the array lives until worker teardown.
    // A producer releases the pending count before publishing the channel and
    // the notify bit. Consumers acquire one of these before accessing lanes.
    static std::mutex& transfer_setup_mutex() {
        static std::mutex mutex;
        return mutex;
    }
    const TransferChan* transfer_mapping() const {
        std::lock_guard lock(transfer_setup_mutex());
        return transfer_in_.get();
    }
    TransferChan* prepare_transfer_mapping() {
        std::lock_guard lock(transfer_setup_mutex());
        if (!transfer_in_) {
            try {
                transfer_in_ = make_lazy_array<TransferChan>(nchan_);
            } catch (const std::bad_alloc&) {
                return nullptr;
            }
        }
        return transfer_in_.get();
    }

public:
    // CONFIG installs before the first owner can lend, and removes only
    // after every owner stopped and returned its final reference. A channel
    // consumer holds release_pending_ until the callback and lane retire.
    // Only cold snapshots may touch an idle mapping outside that lifetime.
    bool releases_pending() const { return release_pending_.load(std::memory_order_acquire) != 0; }
    void install_release_mapping(LazyArray<ReleaseChan> prepared) {
        std::lock_guard guard(release_mapping_mutex());
        release_in_ = std::move(prepared);
    }
    static std::mutex& release_mapping_mutex() {
        static std::mutex mutex;
        return mutex;
    }
    size_t mesh_reserved_bytes() const {
        std::lock_guard guard(release_mapping_mutex());
        return mapping_bytes(nchan_ * sizeof(ClientChan)) +
               (release_in_ ? mapping_bytes(nchan_ * sizeof(ReleaseChan)) : 0) +
               (transfer_mapping() ? mapping_bytes(nchan_ * sizeof(TransferChan)) : 0) +
               (task_in_ ? task_in_->reserved_bytes() : 0);
    }
    size_t mesh_touched_bytes() const {
        std::lock_guard guard(release_mapping_mutex());
        return mapping_resident_bytes(client_in_.get(), nchan_ * sizeof(ClientChan)) +
               mapping_resident_bytes(release_in_.get(), nchan_ * sizeof(ReleaseChan)) +
               mapping_resident_bytes(transfer_mapping(), nchan_ * sizeof(TransferChan)) +
               (task_in_ ? task_in_->touched_bytes() : 0);
    }

    uint32_t task_capacity(uint32_t from) const { return task_in_ ? task_in_->capacity(from) : 0; }
    TaskInbox& task_line() { return *task_in_; }
    bool task_room_changed() const {
        return task_in_ && task_in_->changed.load(std::memory_order_acquire);
    }
    bool take_task_room() {
        return task_room_changed() && task_in_->changed.exchange(false, std::memory_order_acquire);
    }
    void want_task_room(ThreadCtx& source, uint32_t n) {
        auto& interest = task_in_->interests[source.id()];
        const auto previous = interest.wanted.load(std::memory_order_relaxed);
        if (!previous || previous > n) {
            interest.source.store(&source, std::memory_order_relaxed);
            interest.wanted.store(n, std::memory_order_release);
        }
    }
    void clear_task_room(uint32_t from) {
        task_in_->interests[from].wanted.store(0, std::memory_order_release);
    }
    // Only the consumer calls this, after publishing the complete visit and
    // fencing. Observe demand before checking parked. The durable edge also
    // covers a producer which arms after the conditional wake.
    void publish_task_room(uint32_t from) {
        auto& interest = task_in_->interests[from];
        const auto n = interest.wanted.load(std::memory_order_acquire);
        if (!n || n > task_in_->capacity(from) ||
            task_in_->depth(from) > task_in_->capacity(from) - n)
            return;
        // Consume this request. A concurrent re-arm either observes physical
        // room or gets this edge and subscribes again after a competing post.
        auto expected = n;
        if (!interest.wanted.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) {
            if (!expected) return;
            // A concurrent smaller request must still see this release.
        }
        auto* source = interest.source.load(std::memory_order_relaxed);
        source->signal_task_room(this);
    }
    // For a door behind which no item lies: the news is already published where the owner looks for
    // it. Always an exchange. A load first could see the bell of an older news that the owner is
    // just taking down, and a plain store would hide the news of the producer before it.
    // True: raised here, and the owner was told if it sleeps.
    template <Door D>
    bool raise(ThreadCtx& from) {
        if (door<D>().exchange(true, std::memory_order_seq_cst)) return false;
        if (this != &from)
            if (Ring* mine = from.ring()) wake_if_parked(*mine, from.sig_);
        return true;
    }
    void signal_task_room(ThreadCtx* sender) { (void)raise<Door::Room>(sender ? *sender : *this); }
    // A reply is complete. Item and door are the same bit.
    void post_ready(ThreadCtx& from, Ring& my_ring, uint32_t slot) {
        if (ready_.set(slot)) wake_if_parked(my_ring, from.sig_);
    }
    // The replies of a batch: all doors first, then one message for each worker whose door went up.
    class ReadyBatch {
        static constexpr uint32_t kWords = (kMaxThreads + 63) / 64;
        uint64_t raised_[kWords] = {};

    public:
        // `id` is `io`'s, which the caller has at hand: the line it lies on need not be fetched.
        void post(ThreadCtx& io, uint32_t id, uint32_t slot) {
            if (io.ready_.set(slot)) raised_[id >> 6] |= uint64_t{1} << (id & 63);
        }
        template <typename At>
        void ring(ThreadCtx& from, Ring& my_ring, At&& worker) {
            for (uint32_t w = 0; w < kWords; w++)
                for (uint64_t bits = raised_[w]; bits; bits &= bits - 1)
                    worker(w * 64 + static_cast<uint32_t>(__builtin_ctzll(bits)))
                        .wake_if_parked(my_ring, from.sig_);
        }
    };
    // For news that lies behind a word of its own, which this worker reads before it sleeps: the retry
    // lane, keys that became ready, notes of blocked clients, the end of slow work, a strict sleeper's
    // flag. The caller has written the word with one seq_cst step, always, without reading it first.
    // The look at whether this worker sleeps comes after that. The list of these words is
    // IoLoop::idle_work_pending; whoever adds one names it in tests/v13_wakerule_model.py.
    void tell(ThreadCtx& from, Ring& my_ring) {
        if (this != &from) wake_if_parked(my_ring, from.sig_);
    }
    // For news that this worker has to act on also when it is busy, or in a word that the look before
    // sleeping does not read (phases of a save, configuration, the log's frontier): the message goes out in
    // any case, so no order between the word and a sleep matters.
    void knock(ThreadCtx& from, Ring& my_ring) {
        if (this != &from) send_wake(my_ring, from.sig_, ring());
    }
    // The wish for room goes through the door of the full channel, as an item does. The visit
    // looks for it after it has emptied the channel, so neither side needs a second look. A wish that
    // still stands is not repeated: that visit is still to come.
    template <Door D>
    [[gnu::cold, gnu::noinline]] void want_lane_room(ThreadCtx& from, Ring& my_ring) {
        if (!task_in_) return;
        constexpr uint32_t bit = 1u << static_cast<uint32_t>(D);
        auto& interest = task_in_->interests[from.id_];
        if (interest.lanes.load(std::memory_order_relaxed) & bit) return;
        interest.source.store(&from, std::memory_order_relaxed);
        interest.lanes.fetch_or(bit, std::memory_order_release);
        if (door<D>().publish(from.id_)) wake_if_parked(my_ring, from.sig_);
    }
    template <Door D>
    void grant_lane_room(uint32_t from) {
        constexpr uint32_t bit = 1u << static_cast<uint32_t>(D);
        if (!task_in_) return;
        auto& interest = task_in_->interests[from];
        if (__builtin_expect(!(interest.lanes.load(std::memory_order_relaxed) & bit), true)) return;
        interest.lanes.fetch_and(~bit,
                                 std::memory_order_acq_rel);  // before the news: a new wish stays
        interest.source.load(std::memory_order_relaxed)->template raise<Door::Room>(*this);
    }
    void retire_task(uint32_t from) {
        task_in_->retire(from);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        publish_task_room(from);
    }
    uint32_t fresh_task_slots(ThreadCtx& dst) const {
        const auto free = dst.task_free_slots(id_);
        const uint32_t floor = task_in_->floor(dst.id());
        return free > floor ? free - floor : 0;
    }
    // Subscribe before the store/load fence and repeat the physical check.
    // No tail, credit or claim is changed by a refusal.
    bool await_task_room(ThreadCtx& dst, uint32_t n) {
        if (n > dst.task_in_->capacity(id_)) std::abort();
        dst.want_task_room(*this, n);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return dst.task_free_slots(id_) >= n;
    }
    // Called by an IO retry after complete participant enumeration. Preserve
    // the first physical shortage through the next IO phase without a credit.
    bool retry_task_room(ThreadCtx& dst, const uint32_t* needed) {
        const auto n = needed[dst.id()];
        if (dst.task_free_slots(id_) >= n || await_task_room(dst, n)) return true;
        if (task_in_->retry.empty()) task_in_->retry.assign(needed, nchan_);
        task_in_->retry_blocked = true;
        return false;
    }
    bool init_task_inbox_local(const std::vector<uint32_t>& io, const std::vector<uint32_t>& ex) {
        std::unique_ptr<TaskInbox> inbox(new (std::nothrow) TaskInbox);
        if (!inbox || !inbox->init_local(nchan_, kInboxSlots, io, ex)) return false;
        inbox->consumer = this;
        task_in_ = std::move(inbox);
        return true;
    }
    bool init_task_inbox_local_fused(uint32_t slots = kInboxSlots) {
        std::unique_ptr<TaskInbox> inbox(new (std::nothrow) TaskInbox);
        if (!inbox || !inbox->init_local_fused(nchan_, slots)) return false;
        inbox->consumer = this;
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
    Role ready_role() const { return ready_role_.load(std::memory_order_acquire); }
    void publish_ready_role(Role role) { ready_role_.store(role, std::memory_order_release); }

    void bind_io_context(void* context) { io_role_context_ = context; }
    void bind_client_registration_hooks(ClientRegistrationPrepareFn prepare,
                                        ClientRegistrationCancelFn cancel) {
        client_registration_prepare_ = prepare;
        client_registration_cancel_ = cancel;
    }
    void bind_client_capacity_hook(ClientCapacityPrepareFn prepare) {
        client_capacity_prepare_ = prepare;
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
    // One turn as an owner for a worker that waits inside a command (a save waits for its cut, a script
    // for a library). The turn sends what lies in the executor's ring. What it has said to sleeping workers
    // lies in this one, which the loop sends otherwise, and the loop does not come before the wait is over.
    // For the same reason the turn looks for the message that a save begins. That save waits until every
    // owner has read it, and it can be the one that this worker waits for: SAVE lets a log rewrite finish.
    uint32_t progress_fused_executor() {
        uint32_t work = executor_progress_ ? executor_progress_(fused_executor_context_) : 0;
        if (Ring* mine = ring()) {
            if (mine->unsent() || mine->long_yield_completion_ready()) mine->submit_and_reap();
            work += mine->for_each_cqe_filtered([&](io_uring_cqe* cqe) {
                if (ur_kind(cqe->user_data) != UrKind::SnapshotStart) return false;
                begin_fused_snapshot(ur_ptr<SnapshotManager>(cqe->user_data));
                return true;
            });
        }
        return work;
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
    void note_atomic_group() { atomic_groups_++; }
    uint64_t atomic_groups() const { return atomic_groups_; }
    // A command enters the window (atomic_admission.h).
    void note_window_entry(uint32_t keys, bool first_of_batch) {
        window_keys_ += keys;
        window_commands_++;
        if (first_of_batch) window_batches_++;
    }
    void note_window_hung() { window_hung_++; }
    uint64_t window_hung() const { return window_hung_; }
    std::atomic<uint64_t>& capacity_waits() { return capacity_waits_; }
    const std::atomic<uint64_t>& capacity_waits() const { return capacity_waits_; }
    atomic_window::Patience& window_patience() { return window_patience_; }
    const atomic_window::Patience& window_patience() const { return window_patience_; }
    void add_window_totals(atomic_window::Totals& all) const {
        const uint64_t commands = window_commands_;
        all.keys += window_keys_;
        all.commands += commands;
        all.batches += window_batches_;
        all.others += total_commands() - std::min(total_commands(), commands);
        // An owner inbox or a group barrier can cause a join at either limit.
        all.refused += atomic_admission_state_.window_stalls.load(std::memory_order_relaxed);
#if TOMO_STRICT_BUILD
        all.refused += capacity_waits_.load(std::memory_order_relaxed);
#endif
        all.idle_ns += __atomic_load_n(&sig_.idle_ns, __ATOMIC_RELAXED);
    }
    void note_atomic_localfast() { atomic_localfast_++; }
    uint64_t atomic_localfast() const { return atomic_localfast_; }
    ReadLocalCaptureStats& read_local_capture_stats() {
        if (!read_local_state_) std::abort();
        return read_local_state_->capture_stats;
    }
    const ReadLocalCaptureStats& read_local_capture_stats() const {
        if (!read_local_state_) std::abort();
        return read_local_state_->capture_stats;
    }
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
                ? task_in_->push_prepared(from, t, sig,
                                          [&](Task& queued) { queued.stamp(sig.next_age_stamp()); })
                : task_in_->push(from, t, sig);
        if (!pushed) return false;
        // The door after the item, and the message only from the producer that raised it.
        if (task_notify_.publish(from)) wake_if_parked(my_ring, sig);
        return true;
    }

    // Batch dispatch pushes quietly, then flushes once per producer/consumer pair per
    // parse pass. A consumer may decide to sleep between push and flush, so its pre-park
    // inbound check examines queue depths as well as notification masks. A successful
    // quiet push must eventually be followed by the producer's flush.
    // Keep a freshly constructed task in registers until the queue store.
    // Only a sampled lane needs a mutable copy and its countdown still
    // advances inside push_prepared, after the physical capacity check.
    [[gnu::always_inline]] bool post_task_quiet(uint32_t from, const Task& t, LoopSignals& sig) {
        if (__builtin_expect(sig.age_sample_rate != 0, false))
            return post_sampled_task_quiet(from, t, sig);
        return task_in_->push(from, t, sig);
    }

private:
    [[gnu::noinline]] bool post_sampled_task_quiet(uint32_t from, const Task& t, LoopSignals& sig) {
        return task_in_->push_prepared(from, t, sig,
                                       [&](Task& queued) { queued.stamp(sig.next_age_stamp()); });
    }

public:
    bool post_tasks_quiet(uint32_t from, const Task* tasks, uint32_t count, LoopSignals& sig) {
        if (!sig.age_sample_rate) return task_in_->push_batch(from, tasks, count, sig);
        return task_in_->push_batch_prepared(
            from, tasks, count, sig, [&](Task& queued) { queued.stamp(sig.next_age_stamp()); });
    }
    uint32_t task_free_slots(uint32_t from) const { return task_in_->producer_free_slots(from); }
    // The private aliases use the same physical mask and credits, including self.
    uint32_t iofused_task_free_slots(uint32_t from) const { return task_free_slots(from); }
    bool post_iofused_task_quiet(uint32_t from, const Task& task, LoopSignals& sig) {
        if (!sig.age_sample_rate) return task_in_->push(from, task, sig);
        return task_in_->push_prepared(from, task, sig,
                                       [&](Task& queued) { queued.stamp(sig.next_age_stamp()); });
    }
    bool post_iofused_task(uint32_t from, const Task& task, Ring& my_ring, LoopSignals& sig) {
        if (!post_iofused_task_quiet(from, task, sig)) return false;
        if (task_notify_.publish(from)) wake_if_parked(my_ring, sig);
        return true;
    }
    bool post_iofused_tasks_quiet(uint32_t from, const Task* tasks, uint32_t count,
                                  LoopSignals& sig) {
        if (!sig.age_sample_rate) return task_in_->push_batch(from, tasks, count, sig);
        return task_in_->push_batch_prepared(
            from, tasks, count, sig, [&](Task& queued) { queued.stamp(sig.next_age_stamp()); });
    }
    [[gnu::always_inline]] bool reserve_fresh_task(ThreadCtx& dst) const {
        return dst.task_in_->reserve_fresh(id_, task_in_->floor(dst.id()));
    }
    bool reserve_task_slots(uint32_t from, uint32_t count) {
        return task_in_->reserve(from, count);
    }
    void cancel_task_reservation(uint32_t from, uint32_t count) {
        task_in_->cancel_reservation(from, count);
    }
    [[gnu::always_inline]] void post_task_reserved_quiet(uint32_t from, const Task& task,
                                                         LoopSignals& sig) {
        if (!sig.age_sample_rate) {
            task_in_->push_reserved(from, task);
            return;
        }
        task_in_->push_reserved_prepared(from, task,
                                         [&](Task& queued) { queued.stamp(sig.next_age_stamp()); });
    }
    [[gnu::always_inline]] void flush_task_notify(uint32_t from, Ring& my_ring, LoopSignals& sig) {
        if (task_notify_.publish(from)) wake_if_parked(my_ring, sig);
    }
    // Hands `item` to this worker: write it, then the door, always and without reading the door
    // first (a stale bit could hide a later item). Whoever raises the door sends the message.
    // Kept: the channel is full, the item still belongs to the caller. The refusal has already asked
    // for room: when this worker has emptied the channel, the door Room of `from` goes up. So the
    // caller tries again after that and may sleep until then.
    template <Door D>
    Posted post(ThreadCtx& from, Ring& my_ring, DoorItem<D> item) {
        const uint32_t p = from.id_;
        bool pushed;
        if constexpr (D == Door::Client)
            pushed = client_in_[p].push_prepared(item, from.sig_, [&](auto&) {
                client_pending_.fetch_add(1, std::memory_order_relaxed);
            });
        else
            pushed = release_in_[p].push_prepared(item, from.sig_, [&](auto&) {
                release_pending_.fetch_add(1, std::memory_order_release);
            });
        if (!pushed) {
            want_lane_room<D>(from, my_ring);
            return Posted::Kept;
        }
        if (door<D>().publish(p)) wake_if_parked(my_ring, from.sig_);
        return Posted::Yes;
    }
    // Read only by the worker publishing its *own* offer to the balancer.
    void* client_io_context() const { return io_role_context_; }
    bool post_client_transfer(uint32_t from, const ClientTransfer& transfer, Ring& my_ring,
                              LoopSignals& sig) {
        TransferChan* lanes = prepare_transfer_mapping();
        if (!lanes || !lanes[from].push_prepared(transfer, sig, [&](auto&) {
                transfer_pending_.fetch_add(1, std::memory_order_release);
            }))
            return false;
        if (transfer_notify_.publish(from)) wake_if_parked(my_ring, sig);
        return true;
    }
    uint32_t client_transfer_free_slots(uint32_t from) {
        TransferChan* lanes = prepare_transfer_mapping();
        return lanes ? lanes[from].producer_free_slots() : 0;
    }
    // Room for one more connection from `from`? If not, the refusal has asked for it, as in post().
    // Without memory for the channels nobody answers: the deadline of the move ends it.
    bool client_transfer_room(ThreadCtx& from, Ring& my_ring) {
        TransferChan* lanes = prepare_transfer_mapping();
        if (!lanes) return false;
        if (lanes[from.id_].producer_free_slots()) return true;
        want_lane_room<Door::Transfer>(from, my_ring);
        return false;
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
    bool post_pubsub_event_nonblocking(ThreadCtx& from, PubSubEvent* event, Ring& producer_ring) {
        std::lock_guard<std::mutex> lock(pubsub_mu_);
        if (!pubsub_notified_) {
            if (post<Door::Client>(from, producer_ring, nullptr) == Posted::Kept) return false;
            pubsub_notified_ = true;
        }
        pubsub_events_.push_back(event);
        return true;
    }

    // Ask the IO to invalidate every client cache it serves. The request is a flag beside the
    // inbox, so storing it cannot fail. False when the marker lane is full and no marker is on
    // its way: the caller asks again, or posts the marker later.
    bool post_tracking_flush(ThreadCtx& from, Ring& producer_ring) {
        std::lock_guard<std::mutex> lock(pubsub_mu_);
        tracking_flush_ = true;
        if (!pubsub_notified_)
            pubsub_notified_ = post<Door::Client>(from, producer_ring, nullptr) == Posted::Yes;
        return pubsub_notified_;
    }

    // Returns whether a flush was asked for since the last take.
    bool take_pubsub_events(std::deque<PubSubEvent*>& out) {
        std::lock_guard<std::mutex> lock(pubsub_mu_);
        out.swap(pubsub_events_);
        pubsub_notified_ = false;
        return std::exchange(tracking_flush_, false);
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
                        return task_in_->pop_unretired(p, t);
                    else
                        return task_in_->recv(p, t);
                };
                while (recv()) {
                    uint64_t age = 0;
                    if (t.enqueue_us_low && sig_.observe_queue_delay(t.enqueue_us(), age))
                        sig_.observe_oldest_age(age);
                    t.consumed();
                    fn(t);
                    retire_task(p);
                    n++;
                }
            }
        }
        return n;
    }

    template <bool IofusedPrivateQueue = false, typename Fn, typename Clock,
              typename Progress = std::nullptr_t>
    uint32_t drain_tasks_budgeted(FusedDrainBudget& budget, Fn&& fn, bool unmasked, Clock&& clock,
                                  Progress&& progress = nullptr) {
        static_assert(std::is_trivially_copyable_v<Task> && std::is_trivially_destructible_v<Task>);
        alignas(Task) std::byte storage[sizeof(Task) * kGenthreadExBatchOps];
        auto& batch = *reinterpret_cast<Task(*)[kGenthreadExBatchOps]>(storage);
        auto recv = [&](uint32_t p, uint32_t slot) {
            Task task;
            const bool received = [&] {
                if constexpr (IofusedPrivateQueue)
                    return task_in_->pop_unretired(p, task);
                else
                    return task_in_->recv(p, task);
            }();
            if (!received) return false;
            uint64_t age = 0;
            if (task.enqueue_us_low && sig_.observe_queue_delay(task.enqueue_us(), age))
                sig_.observe_oldest_age(age);
            task.consumed();
            std::construct_at(&batch[slot], task);
            return true;
        };
        return budget.drain(
            task_notify_, *task_in_, nchan_, unmasked, recv,
            [&](uint32_t n) {
                using Service = FusedDrainBudget::Service;
                if constexpr (std::is_void_v<decltype(fn(batch, n))>) {
                    fn(batch, n);
                    return Service{0, n};  // unclassified callback
                } else
                    return fn(batch, n);
            },
            clock, progress, batch);
    }

    // Snapshot drains take at most LaneCap tasks per producer per call. A capped
    // producer's flag is restored so its remainder is visible on the next owner pass.
    // Separate templates keep the unbounded drain
    // instantiations independent; ExLoop::drain_tasks_snapshot uses the capped forms.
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
                        return task_in_->pop_unretired(p, t);
                    else
                        return task_in_->recv(p, t);
                };
                uint32_t taken = 0;
                while (recv()) {
                    uint64_t age = 0;
                    if (t.enqueue_us_low && sig_.observe_queue_delay(t.enqueue_us(), age))
                        sig_.observe_oldest_age(age);
                    t.consumed();
                    fn(t);
                    retire_task(p);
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
        for (uint32_t word = 0; word < NotifyMask::kWords; ++word) (void)task_notify_.take(word);
        static_assert(LaneCap != 0);
        uint32_t n = 0;
        Task t;
        for (uint32_t p = 0; p < nchan_; p++) {
            auto recv = [&] {
                if constexpr (IofusedPrivateQueue)
                    return task_in_->pop_unretired(p, t);
                else
                    return task_in_->recv(p, t);
            };
            uint32_t taken = 0;
            while (recv()) {
                uint64_t age = 0;
                if (t.enqueue_us_low && sig_.observe_queue_delay(t.enqueue_us(), age))
                    sig_.observe_oldest_age(age);
                t.consumed();
                fn(t);
                retire_task(p);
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
            uint64_t bits = door<Door::Client>().take(w);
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
                grant_lane_room<Door::Client>(p);
            }
        }
        if (n) client_pending_.fetch_sub(n, std::memory_order_release);
        return n;
    }

    template <typename Fn>
    uint32_t drain_releases(Fn&& fn) {
        uint32_t n = 0;
        for (uint32_t w = 0; w < NotifyMask::kWords; w++) {
            uint64_t bits = door<Door::Release>().take(w);
            while (bits) {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                const uint32_t p = w * 64 + b;
                if (p >= nchan_) continue;
                // Unmasked consumption may leave a stale bit past CONFIG off.
                if (release_pending_.load(std::memory_order_acquire)) {
                    BorrowRelease r;
                    while (release_in_[p].recv(r)) {
                        fn(r);
                        release_in_[p].retire();
                        n++;
                    }
                }
                grant_lane_room<Door::Release>(p);
            }
        }
        if (n) release_pending_.fetch_sub(n, std::memory_order_release);
        return n;
    }

    template <typename Fn>
    uint32_t drain_client_transfers(Fn&& fn) {
        uint32_t n = 0;
        for (uint32_t w = 0; w < NotifyMask::kWords; w++) {
            uint64_t bits = door<Door::Transfer>().take(w);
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
                grant_lane_room<Door::Transfer>(p);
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
        if (!client->homed())
            clients_roaming_.store(clients_roaming() + 1, std::memory_order_relaxed);
    }
    // Those of them without a home (Client::homed).
    uint32_t clients_roaming() const { return clients_roaming_.load(std::memory_order_relaxed); }
    bool remove_client(Client* client) {
        auto found = std::find(clients_.begin(), clients_.end(), client);
        if (found == clients_.end()) return false;
        *found = clients_.back();
        clients_.pop_back();
        exec1s_counters[id_].clients_live = clients_.size();
        (void)tomokv_accounting::take_off(client_count_, 1, "connections of a worker",
                                          std::memory_order_release);
        if (!client->homed())
            clients_roaming_.store(clients_roaming() - 1, std::memory_order_relaxed);
        return true;
    }

    // One reporting surface with common units across loop roles, so controller folds
    // compare the same quantities rather than treating CPU time as productive work.
    LoopSignals& sig() { return sig_; }
    const LoopSignals& sig() const { return sig_; }

    // IO-only INFO surface. Published for each IO tenure when IoLoop binds its send engine; INFO then
    // sums the engine's single-writer counters with the same exceptional cross-thread read shape
    // used for sig(). Executor threads leave this null because they do not send.
    void set_wb_engine(WbEngine* engine) { wb_engine_.store(engine, std::memory_order_release); }
    WbEngine* wb_engine() const { return wb_engine_.load(std::memory_order_acquire); }

    // Sample inbound pressure by the pass's cached clock, so that depth_sum/depth_samples have a time
    // basis rather than weighting thousands of idle iterations as separate samples. A sample looks at a
    // lane of every worker, each a line that another core has written: 0.3 us with 20 workers, several
    // with 128. So it is measured, and may take a thousandth of the time (the next one is due after as many
    // microseconds as this one took nanoseconds), at most ten thousand times a second.
    // Every loop calls this with the time it already has. Keep the two clock
    // readings, register saves and scratch masks behind the deadline test.
    // The due edge can tail-call the scan. The usual edge needs no frame.
    [[gnu::noinline]] bool /* TOMO_TOOL_BIND sample_depth */ sample_depth(uint64_t cached_now_us) {
        sig_.cached_now_us = cached_now_us;
        if (cached_now_us < depth_sample_next_us_) return false;
        return sample_depth_due(cached_now_us);
    }

private:
    [[gnu::noinline]] bool sample_depth_due(uint64_t cached_now_us) {
        const uint64_t began_ns = now_ns();
        uint64_t d = 0;
        uint64_t inbox_age_us = 0;
        bool inbox_age_observed = false;
        // A fused IO also consumes tasks. Parked transactions can keep its loop busy,
        // so an idle-only unmasked drain cannot guarantee progress; the periodic sweep
        // repairs task notifications while it is busy too.
        const bool task_consumer = fused_executor_context_;
        const bool sample_inbox_age = sig_.age_sample_rate && task_consumer;
        uint64_t task_bits[NotifyMask::kWords]{};
        for (uint32_t i = 0; i < nchan_; i++) {
            const uint32_t task_depth = task_in_->sample_depth(i);
            d += task_depth;
            // An empty lane has no age sample. Its retired slot may still carry the previous
            // enqueue stamp, so consulting newest_nonzero() here would feed stale/sentinel age
            // into the EWMA after the queue drained.
            if (!task_depth) continue;
            // Restore the summary bit for each nonempty queue. Before parking,
            // drain_tasks_unmasked checks again without trusting the summary.
            // See docs/design/sleep-and-wakeup.md.
            if (task_consumer) task_bits[i >> 6] |= uint64_t{1} << (i & 63);
            if (sample_inbox_age) {
                const uint64_t stamp =
                    task_in_->newest_nonzero(i, [](const Task& task) { return task.enqueue_us(); });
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
        depth_sample_next_us_ = cached_now_us + std::max<uint64_t>(100, now_ns() - began_ns);
        return true;
    }

public:
    // All inbound families share this physical worker's existing park word.
    // Publish once instead of writing 3N channel flags. The queue-depth audits,
    // notify publication and fence are unchanged. ALWAYS re-check after arming:
    // a producer that pushed just before the flag was set would not have woken us.
    void arm_blocked() {
        rung_.store(0, std::memory_order_relaxed);
        parked_.store(true, std::memory_order_release);
        // The other half of the Dekker pair: publishing blocked intent is a store, and
        // the role-specific inbound recheck is a load of a different location. Without
        // this fence, the load can precede the store, letting a producer see unblocked
        // while the consumer sees no work. This fence runs only on the sleep path.
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    void clear_blocked() { parked_.store(false, std::memory_order_release); }
    // After a sleep: how long ago the last message for it was sent, in ns. 0: none was.
    uint32_t since_rung() const {
        const uint32_t rung = rung_.load(std::memory_order_relaxed);
        return rung ? static_cast<uint32_t>(now_ns()) - rung : 0;
    }
    // If an empty recheck orders the consumer fence before the publisher's SC
    // RMW, a stale SC parked read would have to precede that same fence.
    bool parked() const { return parked_.load(std::memory_order_seq_cst); }

    // One SC word describes both the foreign window and its epoch. A quiescent
    // participant can keep doing owner work and can retain graced cache blocks.
    void publish_read_local_quiescent(uint64_t tick) {
        if (!read_local_state_ || (tick & kReadLocalParkedBit)) std::abort();
        read_local_state_->tick.store(tick | kReadLocalParkedBit, std::memory_order_seq_cst);
    }
    void require_read_local_quiescent() const {
        if (!read_local_publication_parked(read_local_publication())) std::abort();
    }
    void require_read_local_capture() const {
        if (!read_local_state_ ||
            read_local_publication_parked(read_local_state_->tick.load(std::memory_order_relaxed)))
            std::abort();
    }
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
        publish_read_local_quiescent(tick);
    }
    // Opens a foreign window. The first store makes this reader visible with the tick it left with,
    // which can only hold back more than needed, and orders it before the look at the epoch: an owner
    // whose scan missed the reader has unlinked before that scan, and the look sees its epoch and
    // so its unlinks (tests/v13_reader_window_litmus.py). The newer tick needs no order of its own:
    // it stands for unlinks this reader has already synchronized with.
    uint64_t resume_read_local_tick(const std::atomic<uint64_t>& epoch) {
        if (!read_local_state_) std::abort();
        auto& word = read_local_state_->tick;
        const uint64_t publication = word.load(std::memory_order_relaxed);
        if (!(publication & kReadLocalParkedBit)) std::abort();
        const uint64_t left = publication & ~kReadLocalParkedBit;
        word.store(left, std::memory_order_seq_cst);
        const uint64_t tick = epoch.load(std::memory_order_seq_cst);
        if (tick != left) word.store(tick, std::memory_order_release);
        return tick;
    }
    void refresh_read_local_quiescence(uint64_t tick) {
        if (tick & kReadLocalParkedBit) std::abort();
        if (!read_local_state_) std::abort();
        // A persistence progress call cannot advance an in-flight capture.
        require_read_local_quiescent();
        publish_read_local_quiescent(tick);
    }
    uint64_t read_local_publication() const {
        if (!read_local_state_) std::abort();
        return read_local_state_->tick.load(std::memory_order_seq_cst);
    }
    // The same physical IO tenure drives every armed mutation, including
    // reentrant dispatch and script work. Nest with the existing WATCH guard.
    inline static thread_local bool saved_word_suppression_ = false;
    void set_read_local_lane_active(bool active) {
        if (!read_local_state_ || !read_local_state_->retire_sink.defer) std::abort();
        if (active == read_local_lane_active()) std::abort();
        if (active) {
            saved_word_suppression_ = word_publish_suppressed;
            word_publish_suppressed = true;
        } else {
            word_publish_suppressed = saved_word_suppression_;
        }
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
                   ? sink->block_cache->counters[counter].load(std::memory_order_relaxed)
                   : 0;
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
        for (uint32_t word = 0; word < NotifyMask::kWords; ++word) (void)task_notify_.take(word);
        uint32_t n = 0;
        Task t;
        for (uint32_t p = 0; p < nchan_; p++) {
            auto recv = [&] {
                if constexpr (IofusedPrivateQueue)
                    return task_in_->pop_unretired(p, t);
                else
                    return task_in_->recv(p, t);
            };
            while (recv()) {
                uint64_t age = 0;
                if (t.enqueue_us_low && sig_.observe_queue_delay(t.enqueue_us(), age))
                    sig_.observe_oldest_age(age);
                t.consumed();
                fn(t);
                retire_task(p);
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
    // A fused worker asks this between two slices of long work, so it looks only into the lanes that
    // the mask names: every post is announced there, and a drain that leaves something behind puts the
    // flag back. All lanes would be one line per sender, 128 of them on a large machine, every time.
    bool long_yield_inbound_ready(bool fused = false) const {
        if (fused && ready_.any()) return true;
        if (cold_inbound_depth(release_pending_, release_in_) ||
            (fused && (cold_inbound_depth(client_pending_, client_in_) ||
                       cold_inbound_depth(transfer_pending_, transfer_in_))))
            return true;
        if (fused) {
            for (uint32_t word = 0; word < NotifyMask::kWords; ++word)
                for (uint64_t bits = task_notify_.peek(word); bits; bits &= bits - 1)
                    if (task_in_->depth(word * 64 + static_cast<uint32_t>(std::countr_zero(bits))))
                        return true;
            return false;
        }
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
    // The look before sleeping. It goes through the whole list of doors: one that is added to the
    // list without door_up() knowing it does not compile.
    // `tasks`: false while the owner takes nothing from its task inbox (the log has no room for
    // what it would stage, ExLoop::storage_holds_intake). What waits there is then no reason to stay
    // awake: the writer wakes this thread when it can go on.
    template <size_t... I>
    bool any_door_up(bool tasks, std::index_sequence<I...>) const {
        return (
            ((tasks || static_cast<Door>(I) != Door::Task) && door_up<static_cast<Door>(I)>()) ||
            ...);
    }
    bool any_door_up(bool tasks = true) const {
        return any_door_up(tasks, std::make_index_sequence<static_cast<size_t>(Door::Count)>{});
    }
    bool any_fused_inbound(bool tasks = true) const {
        if (any_door_up(tasks)) return true;
        if (cold_inbound_depth(client_pending_, client_in_) ||
            cold_inbound_depth(release_pending_, release_in_) ||
            cold_inbound_depth(transfer_pending_, transfer_in_))
            return true;
        if (!tasks) return false;
        for (uint32_t i = 0; i < nchan_; i++)
            if (task_in_->depth(i)) return true;
        return false;
    }
    // A part of a command over several shards waits in the inbox, and others wait for it. Consumer only, and
    // only for a held owner (ExLoop::storage_holds_intake): this looks at every task that waits.
    bool inbound_part() const {
        for (uint32_t i = 0; i < nchan_; i++)
            for (uint32_t n = task_in_->depth(i), k = 0; k < n; k++)
                if (task_in_->peek(i, k).scatter) return true;
        return false;
    }
    bool ex_inbound_quiesced() const {
        for (uint32_t i = 0; i < nchan_; i++)
            if (!task_in_->quiesced(i) || (releases_pending() && !release_in_[i].quiesced()))
                return false;
        return true;
    }
    // What one producer has posted here so far, and whether this owner has finished it (a task
    // counts once it has run or has been parked). A shard handoff waits for this prefix only.
    // The return channels exist while loans are on, and a CONFIG can map or remove them while
    // nothing is pending. This owner is the only one who ends a pending release, so it looks at
    // that first, and touches the channels only if there is something in them.
    static constexpr uint64_t kNothingPosted = UINT64_MAX;
    void inbound_posted(uint32_t from, uint32_t& tasks, uint64_t& releases) const {
        tasks = task_in_->posted(from);
        releases = releases_pending() ? release_in_[from].posted() : kNothingPosted;
    }
    // How many tasks this worker has yet to work off up to that position.
    uint32_t inbound_left(uint32_t from, uint32_t tasks) const {
        return task_in_->left(from, tasks);
    }
    bool inbound_finished(uint32_t from, uint32_t tasks, uint64_t releases) const {
        return task_in_->finished(from, tasks) &&
               (releases == kNothingPosted || !releases_pending() ||
                release_in_[from].finished(static_cast<uint32_t>(releases)));
    }
    bool client_transfers_quiesced() const {
        // Each reservation precedes tail publication, and the consumer
        // releases it only after the callback and channel retirement.
        return !transfer_pending_.load(std::memory_order_acquire);
    }
    bool io_inbound_quiesced() const {
        if (ready_.any() || !client_transfers_quiesced()) return false;
        for (uint32_t i = 0; i < nchan_; i++)
            if (!client_in_[i].quiesced()) return false;
        return true;
    }

    std::atomic<bool>& stop_flag() { return stop_; }

private:
    // The message of a producer that has just raised a door here. arm_blocked's fence and the look at all
    // doors are the other half: either that look sees the door, or this sees the worker asleep.
    // Private, so that nobody can write an item and forget the door, or ring without either.
    void wake_if_parked(Ring& my_ring, LoopSignals& sig) {
        Ring* peer = ring();
        if (!peer || !parked()) return;
        rung_.store(static_cast<uint32_t>(now_ns()) | 1, std::memory_order_relaxed);
        send_wake(my_ring, sig, peer);
    }
    // The one place that says which word is which door. Posts, visits and the look use it.
    template <Door D, class Self>
    static auto& door_of(Self& self) {
        if constexpr (D == Door::Ready)
            return self.ready_;
        else if constexpr (D == Door::Task)
            return self.task_notify_;
        else if constexpr (D == Door::Client)
            return self.client_notify_;
        else if constexpr (D == Door::Release)
            return self.release_notify_;
        else if constexpr (D == Door::Transfer)
            return self.transfer_notify_;
        else if constexpr (D == Door::Owner)
            return fused_owner_bells[self.id_].runnable;
        else {
            static_assert(D == Door::Room, "name the word of the new door here");
            return self.task_in_->changed;
        }
    }
    template <Door D>
    auto& door() {
        return door_of<D>(*this);
    }
    template <Door D>
    bool door_up() const {
        if constexpr (D == Door::Room)
            return task_room_changed();
        else if constexpr (D == Door::Owner)
            return door_of<D>(*this).load(std::memory_order_relaxed);
        else
            return door_of<D>(*this).any();
    }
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
    friend struct CoreConcurrencyTest;
    friend struct ThreadCtxLayoutLock;
    uint32_t id_ = 0;
    std::atomic<Role> role_{Role::Idle};
    std::atomic<Role> ready_role_{Role::Idle};
    std::atomic<bool> stop_{false};
    bool snapshot_writer_bound_ = false;  // Owner-private snapshot writer binding.
    std::atomic<Ring*> ring_{nullptr};
    void* io_role_context_ = nullptr;
    alignas(void*) unsigned char reserved_io_hooks_[2 * sizeof(void*)];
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
    OwnerCounter atomic_scan_holds_{};
    // padding: they keep the transport pointers above and the owner-written accounting below on
    // their own cache lines, so every ThreadCtx member keeps its offset (layout 1408).
    alignas(8) unsigned char boundary_fingerprint_storage_[184];
    // Joins under observed capacity pressure (IoLoop::capacity_wait_join), read by INFO
    // and the climb. Use the gap so the wider key sum still fits on the admission line.
    std::atomic<uint64_t> capacity_waits_{0};
    // What this worker has let into the window of open groups, and what hangs in it.
    OwnerCounter window_keys_{};
    OwnerCounter window_commands_{};
    OwnerCounter window_batches_{};
    OwnerCounter window_hung_{};
    atomic_window::Patience window_patience_;
    OwnerCounter atomic_groups_{};
    OwnerCounter atomic_localfast_{};
    // total_commands_ shares owner-written accounting/fingerprint storage, separate
    // separation removes transport sharing rather than all peer reads.
    std::atomic<uint64_t> total_commands_{0};
    AtomicAdmissionState atomic_admission_state_;
    ReadyMask ready_;             // as a sender: which of my clients completed work
    std::vector<Client*> slots_;  // slot -> client, sender-owned
    std::vector<uint32_t> free_slots_;
    std::atomic<bool> parked_{false};
    // When a producer last sent this sleeper a message (low bits of now_ns(), never 0). It writes the
    // door beside it anyway, and this uses its padding.
    std::atomic<uint32_t> rung_{0};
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
    bool tracking_flush_ = false;  // former padding
    std::atomic<uint32_t> clients_roaming_{0};  // former padding; written by its IO only

    std::vector<Shard*> shards_;
    std::vector<Client*> clients_;
    std::atomic<uint32_t> client_count_{0};
    // Former owner-private padding; keep cold-channel producer RMWs elsewhere.
    uint32_t slot_words_ = 0;
    LoopSignals sig_;
    // Cold writeback-engine publication; keep it separate from the hot transport fields.
    std::atomic<WbEngine*> wb_engine_{nullptr};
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

inline void TaskInbox::released(const rounds::Shares& shares) {
    // One store -> load fence for the whole release, including when nobody
    // was interested before the pop. A speculative empty test loses a wake.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    for (unsigned i = 0; i < shares.used; ++i) consumer->publish_task_room(shares.parts[i].lane);
}

}  // namespace tomo
