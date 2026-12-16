// Armed runtime selection, held inbox admission and generated role bodies.
// This translation unit isolates their compiler budget from the FIFO loops.
// Held inbox debt prevents shard/role hand-off; admission stays in connection
// order. tests/r7shadow_sync.py owns the protected envelopes,
// including the fused boot copied from genthread.cc; edit their source methods.
#include "genthread.h"
#include "fused_boot_gate.h"
#include "boot_support.h"
#include "shutdown_report.h"
#include "../net/unix_listener.h"
#include "ex_loop.h"
#include "io_loop.h"
#include "reorder.h"

namespace tomo {
// A cold capability predicate also supplies the exact-layout kind-A PAD control.
// Only boot and INFO call it. The PAD changes this body to return false.
__attribute__((noipa)) bool /* TOMO_TOOL_BIND reorder_available */ reorder_available() {
    return true;
}
namespace /* TOMO_TOOL_BIND r7 */ r7 {
// Keep the per-command stamp in the parser under the locked TU inliner budget.
// Its rare shape/hazard arms may call helpers; the agreeing-shape core must not.
__attribute__((always_inline)) inline void parser_stamp(
    Task&, const CommandSpec&, const Op&, const ReorderLearn&);
__attribute__((noipa)) bool /* TOMO_TOOL_BIND shadow_available */ shadow_available() {
    return true;
}
}

// INFO caller borrows nthreads live atomic counter rows, or passes nullptr for
// an empty inventory. Relaxed loads report totals without a coherent snapshot;
// append to the caller's string, aborting if the fixed row buffer truncates.
void append_reorder_info(std::string& body, const ModeScheduleStats* stats, uint32_t nthreads,
                         const r7::HeldOwner* held) {
    TOMO_R7_PATH();
    uint64_t batches = 0, multi_client_runs = 0, permutations = 0;
    uint32_t largest_batch = 0;
    if (stats)
        for (uint32_t tid = 0; tid < nthreads; tid++) {
            const auto& thread_stats = stats[tid];
            batches += thread_stats.reorder_batches.load(std::memory_order_relaxed);
            multi_client_runs +=
                thread_stats.reorder_multi_client_runs.load(std::memory_order_relaxed);
            permutations += thread_stats.reorder_permuted_runs.load(std::memory_order_relaxed);
            largest_batch = std::max(
                largest_batch, thread_stats.reorder_max_batch.load(std::memory_order_relaxed));
        }
    uint64_t admissions = 0, peak = 0;
    if (held)
        for (uint32_t tid = 0; tid < nthreads; ++tid) {
            admissions += held[tid].snapshot[r7::HeldAdmissions].load(std::memory_order_relaxed);
            peak += held[tid].snapshot[r7::HeldPeak].load(std::memory_order_relaxed);
        }
    char row_buffer[512];
    const int row_length = std::snprintf(
        row_buffer, sizeof(row_buffer),
        "reorder_batches:%llu\r\nreorder_multi_client_runs:%llu\r\n"
        "reorder_permuted_runs:%llu\r\nreorder_max_batch:%u\r\nreorder_shadow:%u\r\n"
        "reorder_held_admissions:%llu\r\nreorder_held_peak:%llu\r\n",
        static_cast<unsigned long long>(batches),
        static_cast<unsigned long long>(multi_client_runs),
        static_cast<unsigned long long>(permutations), largest_batch, r7::shadow_available(),
        static_cast<unsigned long long>(admissions), static_cast<unsigned long long>(peak));
    if (row_length < 0 || static_cast<size_t>(row_length) >= sizeof(row_buffer)) std::abort();
    body.append(row_buffer, static_cast<size_t>(row_length));
}

template <bool Fused>
template <uint32_t BatchOps, bool IofusedPrivateQueue>
__attribute__((noinline)) uint32_t ExLoopT<Fused>::r7_drain_tasks(bool unmasked) {
    TOMO_R7_PATH();
    if (!r7::priority_enabled(srv_->cfg().reorder)) {
        return drain_tasks<BatchOps, IofusedPrivateQueue>(unmasked);
    }
    if (!r7::shadow_available()) return drain_tasks<BatchOps, IofusedPrivateQueue>(unmasked);
    // Gather in this entry body: no capability-specialized wrapper between the
    // armed drain and ordinary batch admission. No held debt is flushed here.
    // Match the ordinary drain: empty polls initialize no Task slots.
    static_assert(std::is_trivially_copyable_v<Task> && std::is_trivially_destructible_v<Task>);
    alignas(Task) std::byte storage[sizeof(Task) * BatchOps];
    auto& batch = *reinterpret_cast<Task(*)[BatchOps]>(storage);
    uint32_t gathered = 0;
    r7::HeldBatchFold fold;
    auto take = [&](const Task& task) {
        // Fold the stamped word while copying the task already loaded by drain.
        std::construct_at(&batch[gathered++], task);
        fold.add(batch, gathered);
        if (gathered == BatchOps) {
            held_batch<IofusedPrivateQueue>(batch, gathered, fold.ranks, fold.multi);
            gathered = 0; fold = {};
        }
    };
    const uint32_t n = unmasked ? self_->drain_tasks_unmasked<IofusedPrivateQueue>(take)
                                : self_->drain_tasks<IofusedPrivateQueue>(take);
    if (gathered) held_batch<IofusedPrivateQueue>(batch, gathered, fold.ranks, fold.multi);
    self_->sig().ops += n;
    return n;
}

// Admission transfers ownership before execution; never inspect a Task's ROB after
// the ordinary path has run it. A refusal and all younger work use existing queues.
template <bool Fused>
template <bool IofusedPrivateQueue>
void ExLoopT<Fused>::held_admit_one(unsigned at, r7::HeldCounter reason, bool slot) {
    auto& held = *srv_->held_owner(self_->id());
    const auto entry = slot ? held.take_slot(at) : held.take(at);
    if (reason < r7::HeldCounters) ++held.counts[reason];
    const uint64_t start = held_clock();
    held.counts[r7::HeldWaitMaxNs] = std::max(held.counts[r7::HeldWaitMaxNs], start - entry.since);
    if (!ordered_deferred_.empty()
#ifdef TOMO_HELD_UNIT
        && held_test_control_ != 30
#endif
    ) {
        ordered_deferred_.push_back(entry.task);
        ++held.counts[r7::OrderedAdmissions];
    } else if (snapshot_owner_state_ != SnapshotOwnerState::None)
        schedule_snapshot_task<IofusedPrivateQueue>(entry.task);
    else learn_exec_batch_prefetched<IofusedPrivateQueue>(&entry.task, 1);
    held.counts[r7::UnitMaxNs] = std::max(held.counts[r7::UnitMaxNs], held_clock() - start);
}

template <bool Fused>
void ExLoopT<Fused>::held_admit_unit(uint64_t start) {
    // Revision 19: consecutive short followers form one ordinary batch.
    auto& held = *srv_->held_owner(self_->id());
    if (held.entry(0).task.shard != ~int32_t{1} ||
        snapshot_owner_state_ != SnapshotOwnerState::None) {
        held_admit_one(0, r7::HeldAdmissions);
        return;
    }
    Task tasks[kExecBatch];
    unsigned count = 0;
    while (held.size && count < kExecBatch) {
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ != 19)
#endif
        if (held.entry(0).task.shard != ~int32_t{1}) break;
        const auto entry = held.take(0);
        tasks[count++] = entry.task;
        held.counts[r7::HeldWaitMaxNs] = std::max(held.counts[r7::HeldWaitMaxNs], start - entry.since);
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ == 18) break;
#endif
    }
    held.counts[r7::HeldAdmissions] += count;
    ++held.counts[r7::FollowerBatches];
    held.counts[r7::FollowerBatchTasks] += count;
#if TOMO_HELD_INFO
    held.info.follower_batch(count);
#endif
    // Ordinary prefetch sweeps, sampling individual commands, never the run.
    // Full run time is charged to the existing service budget.
    learn_exec_batch_prefetched(tasks, count);
}

template <bool Fused>
template <bool IofusedPrivateQueue>
void ExLoopT<Fused>::held_admit_all(r7::HeldCounter reason, Client* client) {
    auto* held = srv_->held_owner(self_->id());
    if (!held) return;
    const auto before = held->counts[r7::BarrierAdmissions];
    while (held->size && (!client || held->contains(client))) {
#ifdef TOMO_HELD_UNIT
        if (client && held_test_control_ == 32) {
            unsigned i = held->head;
            while (held->queue[i].task.client != client) {
                ++held->counts[r7::AdmissionTouches]; i = held->queue[i].next;
            }
            held_admit_one<IofusedPrivateQueue>(i, reason, true);
            continue;
        }
#endif
        if (client) held_admit_one<IofusedPrivateQueue>(held->first(client), reason, true);
        else held_admit_one<IofusedPrivateQueue>(0, reason);
    }
    if (reason == r7::BarrierAdmissions)
        held->counts[client ? r7::BarrierConnectionAdmissions : r7::BarrierAllAdmissions] +=
            held->counts[r7::BarrierAdmissions] - before;
    held->publish();
}

template <bool Fused>
template <bool IofusedPrivateQueue>
void ExLoopT<Fused>::held_admit_special(const Task& task) {
    // Connection barriers never impose an order between unrelated clients.
    auto& held = *srv_->held_owner(self_->id());
    Client* client = nullptr;
    if (!held.size) return;
#ifdef TOMO_HELD_UNIT
    ++held_test_barrier_classifications_;
#endif
    // Resolve scope before membership lookup or walking held entries.
    if (task.client && task.op_id != UINT64_MAX) {
        constexpr uint32_t global = CmdFlags::Admin | CmdFlags::AllShards |
            CmdFlags::ConfigRoute | CmdFlags::PubSub | CmdFlags::FlipAsync;
        const bool tagged = multi_task_tagged(task);
        const auto* spec = tagged ? nullptr : task.client->rob().at(task.op_id).spec;
        const bool connection = tagged ? multi_task_connection_barrier(task) :
            spec && !(spec->flags & global);
        if (connection) {
            if (!held.contains(task.client)) {
                ++held.counts[r7::BarrierEmptySpecials];
                return;
            }
            client = task.client;
        }
    }
#if defined(TOMO_HELD_REMOVE_CONNECTION_BARRIER)
    if (client) return;
#endif
#if defined(TOMO_HELD_REMOVE_ALL_BARRIER)
    if (!client) return;
#endif
    held_admit_all<IofusedPrivateQueue>(r7::BarrierAdmissions, client);
}

template <bool Fused>
template <bool IofusedPrivateQueue>
void ExLoopT<Fused>::held_batch(const Task* batch, uint32_t n, uint32_t ranks, bool multi) {
    auto& held = *srv_->held_owner(self_->id());
#ifdef TOMO_HELD_UNIT
    if (held_test_control_ == 16) ranks = UINT32_MAX;
#endif
    // Callers outside the ordinary armed drain (read-local interleave and units)
    // fold task words here. The ordinary drain supplies the fold with its copy.
    if (ranks == UINT32_MAX) {
        ranks = 0;
        for (unsigned i = 0; i < n; ++i) {
#ifdef TOMO_HELD_UNIT
            ++held_test_scans_;
#endif
            ranks |= batch[i].shard < 0 ? static_cast<uint32_t>(~batch[i].shard) : 0;
            multi |= batch[i].client != batch[0].client;
        }
    }
    ReorderResult evidence{static_cast<uint32_t>(multi), 0};
    auto note = [&] { srv_->mode_schedule_stats(self_->id()).note_reorder(n, evidence); };
    auto ordinary = [&](const Task* tasks, unsigned count) {
#ifdef TOMO_HELD_UNIT
        ++held_test_calls_;
#endif
        if (owner_prefetch_enabled(count)) prefetch_owner_batch(tasks, count);
        learn_exec_batch_prefetched<IofusedPrivateQueue>(tasks, count);
    };
    // Revision 13: constant batch decision after the gather-time task-word fold.
    // Empty uniform-short batches never inspect Ops, memberships or a clock.
    if (!held.size) {
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ == 8)
            for (unsigned i = 0; i < n; ++i) { uint8_t rank; r7::candidate(batch[i], rank); }
#endif
        const bool short_rank = ranks & 1u;
        const bool long_rank = ranks & 2u;
        bool protect = false;
        if (long_rank) protect = held.protected_now();
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ == 12) protect = true;
#endif
        if (!long_rank || (!protect && !short_rank)) {
            if (!long_rank) {
                ++held.counts[r7::UniformBatches];
                held.snapshot[r7::UniformBatches].store(held.counts[r7::UniformBatches], std::memory_order_relaxed);
            }
            if (short_rank) held.last_short_ns = held.rotation_ns;
            if (long_rank) {
                // Only stamped longs have the high bit. Unknown tasks contribute zero.
                unsigned longs = 0;
                for (unsigned i = 0; i < n; ++i)
                    longs += batch[i].shard < 0 &&
                        (static_cast<uint32_t>(~batch[i].shard) & 3) == 2;
                held.counts[r7::UnprotectedRuns] += longs;
                held.snapshot[r7::UnprotectedRuns].store(held.counts[r7::UnprotectedRuns], std::memory_order_relaxed);
            }
            ordinary(batch, n); note(); return;
        }
    }
    unsigned run = 0, count = 0;
    auto flush = [&] {
        if (count) ordinary(batch + run, count);
        count = 0;
    };
    auto runnable = [&](unsigned i) {
        if (!count) run = i;
        ++count;
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ == 7) flush();
#endif
    };
    for (unsigned i = 0; i < n; ++i) {
        const Task task = batch[i];
        uint8_t rank = 0;
        const bool candidate = !multi_task_tagged(task) && r7::candidate(task, rank);
        if (!candidate) {
            flush();
#ifdef TOMO_HELD_UNIT
            if (held_test_control_ != 3)
#endif
            held_admit_special<IofusedPrivateQueue>(task);
            ordinary(&task, 1);
            continue;
        }
        const Op& op = task.client->rob().at(task.op_id);
        const bool holdable = (op.spec->flags & CmdFlags::Readonly) &&
            !(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) && !op.atomic_hazard();
        const bool follower = held.contains(task.client);
        bool protect = held.protected_now() || held.size || follower;
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ == 12) protect = true;
#endif
        if (holdable && ((rank == 2 && protect) || follower)) {
            flush(); // runnable spans must not include this held task
            if (!held.make_room()) {
                held_admit_one<IofusedPrivateQueue>(0, r7::HeldCounters);
            }
            if (!held.size && (!long_yield_pending_ || long_yield_pending_->empty()))
                long_yield_restart(held.service_end, held_clock());
            if (follower) ++held.counts[r7::FollowerHolds];
#if TOMO_HELD_INFO
            held.info.hold(rank, held.protected_now());
#endif
            held.push(task, held_clock());
        } else {
            if (holdable && rank == 2 && !protect) ++held.counts[r7::UnprotectedRuns];
#ifdef TOMO_HELD_UNIT
            if (held_test_control_ != 2)
#endif
            if (follower) {
                flush();
                held_admit_all<IofusedPrivateQueue>(r7::ForcedAdmissions, task.client);
            }
            if (held.size) {
                ++held.counts[r7::ShortPassHeld];
                evidence.permuted_runs = 1;
            }
            if (rank != 2) held.last_short_ns = held.rotation_ns;
            runnable(i);
        }
    }
    flush();
#ifdef TOMO_HELD_UNIT
    if (held_test_control_ == 1) held_admit_all<IofusedPrivateQueue>(r7::HeldAdmissions);
#endif
    held.publish();
    note();
}

template <bool Fused>
uint32_t ExLoopT<Fused>::held_owner_service(bool (*ready)(void*), IoLoop* context, Ring* prepared
#ifdef TOMO_SIGNALACCT_WITNESS
    , void (*submitted)(void*), void* witness
#endif
) {
#ifdef TOMO_HELD_UNIT
    if (held_test_control_ == 5) return 0;
#endif
    auto& held = *srv_->held_owner(self_->id());
    auto pending = [&] { return held.size || (long_yield_pending_ && !long_yield_pending_->empty()); };
    if (!pending()) {
        if (held.deep_active) { held.end_deep(held.service_end); held.publish(); }
        if (held.capacity > r7::kHeldCap) { held.release_empty(); held.publish(); }
#if TOMO_HELD_INFO
        // Publish fast-path/idle state at most once per millisecond, using the rotation clock.
        // Do not advance the deep policy here: that would change release scheduling.
        if (held.rotation_ns - held.info.counts[r7::HeldInfo::SnapshotNs] >= 1000000 &&
            held.rotation_ns > held.info.counts[r7::HeldInfo::SnapshotNs]) held.publish();
#endif
        return 0;
    }
    // Late arrivals can race the planner's held snapshot. Reach the IO
    // control tail before starting a non-preemptible unit in a shard drain.
    // The debt still vetoes EX acknowledgement until the attempt expires.
    if (lb_controller_armed_ && srv_->lb_dispatch_paused()) return 1;
    auto& diagnostics = long_yield_diagnostics;
    ++diagnostics.calls;
    if (!diagnostics.rotation_serviced && diagnostics.rotation_pending) ++diagnostics.serviced;
    diagnostics.rotation_serviced = true;
    held.service_end = std::max(held.service_end, long_yield_service_end_);
    const uint64_t now = held_clock();
    if (long_yield_freeze(held.service_end, held.was_frozen, now, snapshot_blocks_tasks())) {
#if TOMO_HELD_INFO
        ++held.info.counts[r7::HeldInfo::ServiceFrozen];
        held.publish();
#endif
        ++diagnostics.frozen; return 1;
    }
    if (!held.service_end) held.service_end = long_yield_service_end_ ? long_yield_service_end_ : now;
    // Armed held units and continuations share one budget: no early kernel entry.
    // At 70% load the extra entry raised busy share 72->77% and GET p99
    // 0.69-0.79->0.79-3.58 ms; leave submission to the ordinary IO phase.
    (void)prepared;
#ifdef TOMO_SIGNALACCT_WITNESS
    (void)submitted; (void)witness;
#endif
    bool deep = held.size >= r7::kHeldDeep;
#ifdef TOMO_HELD_UNIT
    if (held_test_control_ == 6) deep = false;
#endif
    const uint32_t rule = deep ? 0 : kLongYieldRule;
    if (deep) ++held.counts[r7::DeepServices];
    unsigned multiplier = held.deep_multiplier(now);
#ifdef TOMO_HELD_UNIT
    if (held_test_control_ == 9 || held_test_control_ == 10) multiplier = 1;
#endif
    // Deep rule A uses only multiplier*Q, independent of short-phase time. Saturate
    // the cold extreme rather than allowing a wrapped budget to starve service.
    auto scale = [multiplier](uint64_t value) {
        return value > UINT64_MAX / multiplier ? UINT64_MAX : value * multiplier;
    };
#if TOMO_HELD_INFO
    bool spending_spare = false;
    ++held.info.counts[r7::HeldInfo::ServiceCalls];
    if (!deep) ++held.info.counts[r7::HeldInfo::ShallowServices];
    held.info.counts[r7::HeldInfo::ShortPhaseLastNs] = now - held.service_end;
    held.info.counts[r7::HeldInfo::BudgetLastNs] =
        std::max(deep ? 0 : scale(now - held.service_end), scale(long_yield_quantum_ns_));
#endif
    const auto service = long_yield_service(
#ifdef TOMO_HELD_UNIT
        deep && held_test_control_ != 11 ? 0 : scale(now - held.service_end),
#else
        deep ? 0 : scale(now - held.service_end),
#endif
        scale(long_yield_quantum_ns_),
        [&] { return held_clock(); }, [&] {
            if (self_->stop_flag().load(std::memory_order_relaxed)) return false;
#if TOMO_HELD_INFO
            if (spending_spare) ++held.info.counts[r7::HeldInfo::SpareUnits];
#endif
            const uint64_t started = held_clock();
            if (held.size && (!held.continuation_turn || !long_yield_pending_ || long_yield_pending_->empty())) {
                held_admit_unit(started);
                held.continuation_turn = true;
            } else {
#if TOMO_HELD_INFO
                ++held.info.counts[r7::HeldInfo::ContinuationUnits];
#endif
                learn_long_yield_rotation(false, true);
                held.continuation_turn = false;
            }
            held.counts[r7::UnitMaxNs] = std::max(held.counts[r7::UnitMaxNs], held_clock() - started);
            return true;
        }, pending, [&] { return ready ? ready(context) : self_->long_yield_inbound_ready(); }, rule,
        [&] {
            // Beyond the budget, spend idle time only when we can check
            // for new work before each unit. Nested snapshot progress has no
            // IO probe and epoll cannot see new socket input without polling.
            // Return for the millisecond maintenance beat even on a quiet ring.
            if (!held.size || !ready || ready(context) || (context && context->r7_held_io_busy()) ||
                held_clock() - now >= 1000000 || srv_->placement_transition_active() ||
                snapshot_owner_state_ != SnapshotOwnerState::None || !stale_tasks_.empty() ||
                !stale_releases_.empty() || !multi_retries_.empty() || !atomic_deferred_.empty() ||
                !xshard_retries_.empty() || !ordered_deferred_.empty()) return false;
#if TOMO_STRICT_BUILD
            if (strict_has_gated()) return false;
#endif
            if constexpr (Fused)
                if (fused_owner_ready() || (read_local_enabled() && read_local_impl().lane_count))
                    return false;
#if TOMO_HELD_INFO
            spending_spare = true;
#endif
            return true;
        });
#if TOMO_HELD_INFO
    held.info.counts[r7::HeldInfo::ServiceUnits] += service.slices;
    held.info.counts[r7::HeldInfo::ServiceElapsedNs] += service.elapsed;
    held.info.counts[r7::HeldInfo::ServiceMaxNs] =
        std::max(held.info.counts[r7::HeldInfo::ServiceMaxNs], service.elapsed);
    held.info.counts[r7::HeldInfo::ServiceGaveWay] += service.gave_way;
    held.info.counts[r7::HeldInfo::ServiceTimed] += service.timed;
    held.info.counts[r7::HeldInfo::ServiceDrained] += service.drained;
#endif
    held.release_empty();
    if (deep) held.counts[r7::DeepUnits] += service.slices;
    held.service_end = long_yield_service_end_ = held_clock();
    if (held.deep_active)
        held.counts[r7::DeepEpisodeMaxNs] = std::max(held.counts[r7::DeepEpisodeMaxNs],
                                                 held.service_end - held.deep_since);
    diagnostics.gave_way += service.gave_way;
    if (service.slices) ++diagnostics.ran;
    else if (self_->stop_flag().load(std::memory_order_relaxed)) ++diagnostics.stopped;
    auto& stats = srv_->long_yield_service_stats(self_->id());
    stats.rule_slices[rule].fetch_add(service.slices, std::memory_order_relaxed);
    stats.slices.fetch_add(service.slices, std::memory_order_relaxed);
    stats.timed.fetch_add(service.timed, std::memory_order_relaxed);
    stats.drained.fetch_add(service.drained, std::memory_order_relaxed);
    if (service.elapsed > stats.max_ns.load(std::memory_order_relaxed))
        stats.max_ns.store(service.elapsed, std::memory_order_relaxed);
    held.publish();
    return service.slices + pending();
}

// The armed boot's snapshot progress hook. Snapshot wait loops (SAVE behind an AOF rewrite,
// shutdown cancellation, save coordination) drive this owner on the waiting IO thread, so its
// rotation and the held service it calls do not run. The pass alone holds protected long reads
// and never admits them: they waited for the whole rewrite (stall11, AUD-D D-S1-1). Each call
// now gets what one IO rotation gets: one pass, then the held service under its own budget
// (at least one unit, at most max(S, Q), yielding to inbound work after min(S, Q)).
template <bool Fused>
uint32_t ExLoopT<Fused>::r7_fused_progress_pass() {
    const uint32_t did = r7_fused_baseline_pass();
    return did + held_owner_service();
}


// splitout residue: the split executor (ExLoopT<false>) instance stays in the default objects
// (and strict-configured unit fixtures) because unit programs use ExLoop as their harness; no
// tomokv path reaches it. The strict engine linked into tomokv carries none of it.
#if TOMO_SPLIT_BUILD || !TOMO_STRICT_BUILD || defined(TOMO_MDBQSBR_TEST)
template void ExLoopT<false>::held_admit_all<false>(r7::HeldCounter, Client*);
#endif
template void ExLoopT<true>::held_admit_all<false>(r7::HeldCounter, Client*);
template void ExLoopT<true>::held_admit_all<true>(r7::HeldCounter, Client*);

// clang-format off
// BEGIN R7 GENERATED ENVELOPES
namespace wb_rule {
struct HeldPhase2 {
template <bool HasTls, bool kEp, class Loop, bool Coded = true, bool Strict = false>
    __attribute__((always_inline)) static inline uint32_t serve(Loop& loop) {
        using ServerType = std::remove_pointer_t<decltype(loop.srv_)>;
        uint32_t work = 0;
        uint32_t served = 0;
        // Recompute over this captured FIFO, including the pre-park sweep. A
        // completed, served or dead connection must not leave a stale deadline.
        loop.wb_clock_.park_wait_us = UINT32_MAX;
        if (wblat::local) {
            // Event-driven callers poll BEFORE their AOF fence, so a busy-owner
            // or lost-notice event cannot populate this FIFO after the fence.
            if constexpr (!requires { loop.wb_group_poll(); }) {
                wblat::local->held_replies = 0;
                if constexpr (requires { loop.wb_group_routes(); }) loop.wb_group_routes();
                wblat::local->snapshot_busy();
            }
        }
        const size_t ready_now = loop.pending_serve_.size();
        const size_t serve_budget = ready_now;
        size_t visits = 0;
        while (served < serve_budget && visits < ready_now && !loop.pending_serve_.empty()) {
            Client* c = loop.pending_serve_.front();
            loop.pending_serve_.pop_front();
            ++visits;
            if constexpr (requires { loop.wb_group_begin(*c); }) loop.wb_group_begin(*c);
            // Freeze the acquired Done prefix before WB can observe additional completions.
            // Only the strict instantiation samples the visibility frontier.
            uint64_t strict_limit = 0;
            if constexpr (Strict) {
                if (!c->dead()) {
                    strict_limit = loop.strict_retire_limit(*c);
                    if (strict_limit == c->rob().flush_id() && !c->rob().quiesced() &&
                        c->rob().at(strict_limit).state.load(std::memory_order_acquire) == OpState::Done) {
                        loop.wb_group_end(*c);
                        loop.pending_serve_.push_back(c); // keep FIFO lifetime pin, never go dormant
#if !TOMO_STRICT_BUILD
                        ++work; // v1 default body retained for binary identity
#endif
                        continue;
                    }
                }
            }
            auto visit = [&]<bool Marked>() __attribute__((always_inline)) {
                [[maybe_unused]] auto cleanup = [&] { if constexpr (Marked) return HeldRetireMarks(*c); else return 0; }();
                Reason reason = Reason::Other;
                const bool held = !c->dead() && ([&] { if constexpr (Marked) return held_defer(*c, loop.wb_config_, &reason, loop.wb_clock_); else return defer(*c, loop.wb_config_, &reason, loop.wb_clock_); }());
                if constexpr (requires { loop.wb_group_end(*c); }) loop.wb_group_end(*c);
                if (!c->dead()) {
                    if constexpr (requires { loop.wb_note_reason(reason); }) loop.wb_note_reason(reason);
                }
                if (held) {
                    // defer records the earliest finite deadline without reporting
                    // useful work. The IO loop may park until it or a wake arrives.
                    // Keep the lifetime pin; a younger eligible connection may pass this head.
                    if constexpr (requires { loop.wb_group_hold(*c); }) {
                        if (loop.wb_config_.policy == 2) { loop.wb_group_hold(*c); return; }
                    }
                    loop.pending_serve_.push_back(c);
                    return;
                }
                c->wb_wait_clear();  // served or dead: leaving the FIFO
                c->set_serve_pending(false);
                // Closing conns MUST still be served -- their ROB has to drain before quiesce can let
                // loop.close_client finish. Only corpses (freed-pending) are skippable.
                if (c->dead()) return;
                served++;
                wblat::SendScope wb_group_cut(*c, loop.wb_config_.policy == 2);
                [[maybe_unused]] auto visibility_cut = [&] {
                    if constexpr (Strict) {
                        struct Scope {
                            RobDrainCut saved;
                            Scope(Client& client, uint64_t limit) : saved(rob_drain_cut) {
                                if (saved.rob == &client.rob()) limit = std::min(limit, saved.end);
                                rob_drain_cut = {&client.rob(), limit};
                            }
                            ~Scope() { rob_drain_cut = saved; }
                        };
                        return Scope(*c, strict_limit);
                    } else return 0;
                }();
                // Strict prefix cuts, like unfinished groups, must stay reachable
                // in every policy even when their Done notices
                // were consumed before this bounded drain. This scope also covers
                // suppressed replies and transport-specific early exits.
                struct GroupPending {
                    Loop& loop; Client* client;
                    ~GroupPending() {
                        if ((Strict || loop.wb_config_.policy == 2) && !client->dead() &&
                            !client->rob().quiesced() && !client->serve_pending()) {
                            client->set_serve_pending(true);
                            loop.pending_serve_.push_back(client);
                        }
                    }
                } group_pending{loop, c};
                // CLIENT REPLY OFF/SKIP. ONE predicted-false test per SERVED CONNECTION -- not per
                // operation: a p32 batch amortises it over 32 replies. The suppressed drain lives in
                // the cold object and discards bytes instead of staging them.
                if (__builtin_expect((loop.climon_armed_cached_ &
                                      (ServerType::kClimonReply | ServerType::kClimonTracking)) != 0,
                                     false) &&
                    loop.climon_reply_suppressed(c)) {
                    work += loop.climon_serve_suppressed(c);
                    if constexpr (kEp)
                        if (loop.wb_.take_send_failure()) loop.epoll_close_now(c);
                    return;
                }
                if constexpr (HasTls) {
                    if (auto* tls = loop.tls_engine(c)) {
                        if (loop.wb_.template serve_tls<kEp, false, Coded>(*c, *tls)) work++;
                        if (tls->socket_userspace() && tls->has_pinned_plain())
                            loop.template arm_tls_socket_poll<kEp>(c, tls->wanted());
                        if (tls->failed())
                            loop.close_client(c, tls->output_pending() || c->send_inflight());
                    } else if (auto* slot = loop.tls_slot_conn(c); slot && slot->ktls()) {
                        if (loop.wb_.template serve_ktls<kEp, false, Coded>(*c)) work++;
                    } else if (loop.wb_.template serve<kEp, false, Coded>(*c)) {
                        work++;
                    }
                } else if (loop.wb_.template serve<kEp, false, Coded>(*c)) {
                    work++;
                }
                // A synchronous send has no CQE to report a fatal errno through, so the engine latches
                // it and the decision to tear the connection down is taken here instead. Consuming it
                // per served connection is deliberate: a bit left set would close the NEXT one.
                if constexpr (kEp)
                    if (loop.wb_.take_send_failure()) loop.epoll_close_now(c);
            };
            if (__builtin_expect(c->reorder_long_slots() != 0, false)) visit.template operator()<true>();
            else visit.template operator()<false>();
        }
        work += served;
        return work;
    }
};
}

class IoLoop::r7_ReadLocalDemotionPlan {
    private:
        enum class ReadKind : uint8_t { Ordinary, Scatter, Error };

        // Scratch owned by one demotion plan. ids/reasons/kinds/scatter/scatter_tasks are
        // initialized for the whole selected set. A partial plan shrinks count_ to the prepared
        // prefix; commit_reads still reads suffix ids/reasons in
        // [partial_begin_, partial_begin_ + partial_count_). owners/remaining are valid below
        // nowners_. Scatter pointers own unpublished states until commit or discard; arrays are
        // worker-private and rely on the enclosing ROB/window bounds, with no atomic publication.
        struct Storage {
            uint64_t ids[kRobWindow];
            ScatterState* scatter[kRobWindow];
            uint16_t scatter_tasks[kRobWindow];
            ReadKind kinds[kRobWindow];
            ReadLocalFallbackReason reasons[kRobWindow];
            uint32_t owners[kMaxThreads];
            uint32_t remaining[kMaxThreads];
        };

    public:
        r7_ReadLocalDemotionPlan() = default;
        ~r7_ReadLocalDemotionPlan() { cancel(); }
        r7_ReadLocalDemotionPlan(const r7_ReadLocalDemotionPlan&) = delete;
        r7_ReadLocalDemotionPlan& operator=(const r7_ReadLocalDemotionPlan&) = delete;

        // Prepare on the client's IO/fused worker with an inactive plan and valid fallback
        // arrays/reason. Select overlapping pending reads, close MGET overlap transitively,
        // and reserve every destination's producer credits before any hook can commit.
        // Returns true for no work, a complete plan, or a partial older-read prefix; callers
        // must inspect partial(). False cancels prepared resources for retry. Invalid argument
        // combinations abort. No task or ROB completion is published here.
        bool prepare(IoLoop& loop, Client* client, uint64_t hash, bool require_hash_match,
                     int32_t reserve_shard = -1,
                     ReadLocalFallbackReason reason = ReadLocalFallbackReason::ContextOwnerKey,
                     bool reserve_current_without_reads = false,
                     const uint64_t* fallback_ids = nullptr,
                     const ReadLocalFallbackReason* fallback_reasons = nullptr,
                     uint32_t fallback_count = 0, const Op* intersect_command = nullptr,
                     bool intersect_filter_miss = false) {
            // Phase 1: validate the request and refine precise write hazards before early exits.
            if (loop_ || !client) std::abort();
            if (reason == ReadLocalFallbackReason::None) std::abort();
            if ((fallback_ids == nullptr) != (fallback_reasons == nullptr) ||
                (fallback_count != 0) != (fallback_ids != nullptr) ||
                (fallback_count && intersect_command) ||
                (intersect_filter_miss && !intersect_command))
                std::abort();
            Rob<kRobWindow>& rob = client->rob();
            // The variadic registry routes even one-key DEL/UNLINK here,
            // after mark_current_write() staged a conservative generation. Refine
            // this already-taken broad-write edge before either early-out: younger
            // reads need the point hash even when there are no pending older reads.
            // Ordinary GET/SET never enter this classification. The executor/scatter
            // route uses xshard_prepare, which handles argc==2.
            if (reason == ReadLocalFallbackReason::InflightWrite && !require_hash_match &&
                reserve_shard < 0 && !fallback_count && !intersect_command) {
                Op& write = rob.at(rob.dispatch_id());
                if (write.spec && (write.spec->flags & CmdFlags::MultiShard) && write.argc() == 2 &&
                    (write.cmd_name().eq_icase("del") || write.cmd_name().eq_icase("unlink")) &&
                    loop.fused_executor_->read_local_point_writes_precise()) {
                    hash = FlatStore::hash_key(write.arg(1));
                    (void)rob.refine_current_write_hash(hash);
                    write.mark_read_local_precise_write();
                    require_hash_match = true;
                }
            }
            const bool reserve_current = reserve_current_without_reads && reserve_shard >= 0;
            // A caller that already walked a complete precise keyset may pass its authoritative
            // pending-filter miss. Consume it before reloading the same filter; hit/unknown remains
            // false and takes the exact-selection path below.
            if (!reserve_current && !fallback_count && intersect_filter_miss)
                return true;
            // Current intersect callers also passed a known hit when they reach the exact path.
            // Unknown remains safe without this shortcut: collecting an empty set returns below.
            if (!intersect_command && !rob.has_pending_read_local() && !reserve_current)
                return true;
            // Superset pre-check (ReadLocalPendingFilter, rob.h): the filter holds every key hash
            // any still-pending local read of this connection can touch, so a miss PROVES that no
            // pending read shares the point hash / any declared key of the exact command. The
            // ordinary disjoint write returns here without allocating or walking anything; a hit
            // runs the exact plan below. EX seeds are selected by id, and a reserved
            // current op needs the plan regardless of reads, so neither consults the filter.
            if (!reserve_current && !fallback_count && !intersect_command && require_hash_match &&
                !rob.read_local_pending_may_touch(hash)) {
                if (reason != ReadLocalFallbackReason::InflightWrite)
                    loop.note_read_local_key_kept(rob);
                return true;
            }
            // Select on the stack; Storage is only paid for once a read is actually demoted or
            // the current op must be reserved.
            // Phase 2: select pending reads and close transitive key overlap.
            uint64_t ids[kRobWindow];
            ReadLocalFallbackReason reasons[kRobWindow];
            bool selected[kRobWindow] = {};
            const uint32_t pending = rob.collect_pending_read_local(0, false, ids, kRobWindow);
            for (uint32_t i = 0; i < pending; i++) reasons[i] = reason;
            bool selective = false;
            bool any_selected = false;
            // The key-walking modes visit every pending read, so they also recompute the exact
            // pending-key filter and hand it back: false hits never accumulate.
            ReadLocalPendingFilter exact;
            bool exact_known = false;
            if (pending && fallback_count) {
                selective = true;
                for (uint32_t seed = 0; seed < fallback_count; seed++) {
                    if (fallback_reasons[seed] == ReadLocalFallbackReason::None) continue;
                    bool found = false;
                    for (uint32_t i = 0; i < pending; i++) {
                        if (ids[i] != fallback_ids[seed]) continue;
                        selected[i] = true;
                        any_selected = true;
                        reasons[i] = fallback_reasons[seed];
                        found = true;
                        break;
                    }
                    if (!found) std::abort();
                }
            } else if (pending && intersect_command) {
                selective = true;
                exact_known = true;
                for (uint32_t i = 0; i < pending; i++) {
                    selected[i] = read_local_commands_overlap_precise_keyset_collect(
                        rob.at(ids[i]), *intersect_command, exact);
#ifdef TOMO_RLKEY_NC_PLAN
                    selected[i] = false;
#endif
                    any_selected |= selected[i];
                }
            } else if (pending && require_hash_match) {
                selective = true;
                exact_known = true;
                for (uint32_t i = 0; i < pending; i++) {
                    selected[i] =
                        read_local_command_touches_hash_collect(rob.at(ids[i]), hash, exact);
#ifdef TOMO_RLKEY_NC_PLAN
                    selected[i] = false;
#endif
                    any_selected |= selected[i];
                }
            }
            if (exact_known) rob.reset_read_local_pending_filter(exact);
            if (selective && any_selected) {
                // MGET makes key overlap a graph rather than a single hash. Close every selective
                // parser or EX seed transitively: if a selected MGET touches an otherwise unrelated
                // key, its older/later local read of that key must join the same owner wave too.
                // With nothing selected the closure is the identity, so it is skipped.
                bool changed;
                do {
                    changed = false;
                    for (uint32_t i = 0; i < pending; i++) {
                        if (selected[i]) continue;
                        const Op& candidate = rob.at(ids[i]);
                        for (uint32_t prior = 0; prior < pending; prior++) {
                            if (!selected[prior] ||
                                !read_local_commands_overlap(candidate, rob.at(ids[prior])))
                                continue;
                            selected[i] = true;
                            reasons[i] = ReadLocalFallbackReason::ContextOwnerKey;
                            changed = true;
                            break;
                        }
                    }
                } while (changed);
            }
            // Only the transitive key closure leaves the lane. Disjoint pending reads
            // remain local; ROB retirement still preserves reply order.
            if (selective &&
                (any_selected || (!fallback_count && reason != ReadLocalFallbackReason::InflightWrite)))
                loop.note_read_local_key_kept(rob, selected, pending);
            uint32_t count = pending;
            if (selective) {
                uint32_t out = 0;
                for (uint32_t i = 0; i < pending; i++) {
                    if (!selected[i]) continue;
                    ids[out] = ids[i];
                    reasons[out] = reasons[i];
                    out++;
                }
                count = out;
            }
            if (!count && !reserve_current) return true;
            // Phase 3: prepare scatter state for the selected prefix and count owner demand.
            storage_.reset(new (std::nothrow) Storage);
            if (!storage_) return false;
            count_ = count;
            for (uint32_t i = 0; i < count_; i++) {
                storage_->ids[i] = ids[i];
                storage_->reasons[i] = reasons[i];
            }

            loop_ = &loop;
            client_ = client;
            for (uint32_t i = 0; i < count_; i++) {
                storage_->kinds[i] = ReadKind::Ordinary;
                storage_->scatter[i] = nullptr;
                storage_->scatter_tasks[i] = 0;
            }
            for (uint32_t i = 0; i < count_; i++) {
                Op& op = rob.at(storage_->ids[i]);
                if (read_local_mget(op)) {
                    read_local_clear_reply(op);
                    ScatterDispatch dispatch;
                    const ScatterPrepare prepared =
                        xshard_prepare(*loop.srv_, op, loop.scatter_pool_, loop.self_->id(),
                                       client->id(), dispatch, false, client);
                    if (prepared == ScatterPrepare::Backpressure) {
                        // A local run can contain more cross-shard reads than the
                        // snapshot window admits concurrently. Publish the already prepared ROB
                        // prefix as one ordered wave and leave this op plus the exact selected
                        // remainder tagged in the local lane. The next EX pass demotes only entries
                        // that overlap the unfinished owner wave; parser callers reparse their
                        // unconsumed current frame after the same prefix commit.
                        if (i) {
                            const uint32_t selected_count = count_;
                            partial_begin_ = i;
                            partial_count_ = selected_count - i;
                            count_ = i;
                            partial_ = true;
                            break;
                        }
                        cancel();
                        return false;
                    }
                    if (prepared == ScatterPrepare::Error) {
                        storage_->kinds[i] = ReadKind::Error;
                        continue;
                    }
                    if (prepared == ScatterPrepare::Ready) {
                        storage_->kinds[i] = ReadKind::Scatter;
                        storage_->scatter[i] = dispatch.state;
                        storage_->scatter_tasks[i] = dispatch.nshards;
                        for (uint32_t task = 0; task < dispatch.nshards; task++) {
                            const int32_t shard = xshard_dispatch_shard(dispatch, task);
                            if (shard < 0) std::abort();
                            add_owner(loop.srv_->worker_of_shard(shard));
                        }
                        continue;
                    }
                }
                if (op.shard < 0) std::abort();
                add_owner(loop.srv_->worker_of_shard(op.shard));
            }
            if (!partial_ && reserve_shard >= 0) {
                reserved_current_worker_ =
                    static_cast<int32_t>(loop.srv_->worker_of_shard(reserve_shard));
                add_owner(static_cast<uint32_t>(reserved_current_worker_));
            }

            // Phase 4: reserve all producer credits, rolling back every partial reservation on refusal.
            uint32_t reserved = 0;
            for (; reserved < nowners_; reserved++) {
                if (!loop.srv_->thread(storage_->owners[reserved])
                         .reserve_task_slots(loop.self_->id(), storage_->remaining[reserved]))
                    break;
            }
            if (reserved != nowners_) {
                for (uint32_t i = 0; i < reserved; i++)
                    loop.srv_->thread(storage_->owners[i])
                        .cancel_task_reservation(loop.self_->id(), storage_->remaining[i]);
                discard_prepared_reads();
                clear();
                return false;
            }
            reservations_live_ = true;
            return true;
        }

        bool active() const { return loop_ != nullptr; }
        bool current_reserved() const { return reserved_current_worker_ >= 0; }
        bool partial() const { return partial_; }
        uint32_t read_count() const { return count_; }

        // Commit a prepared plan on the same IO/fused worker after its admission gates pass.
        // The selected local reads already occupy published ROB slots. Transfer scatter ownership
        // to those Ops and release-post tasks using reserved credits; release-store Done for
        // local errors. Preserve fallback tags on an uncommitted suffix. This consumes the read
        // prefix once, retaining a current-operation reservation if needed; invalid accounting
        // aborts, and this phase has no queue-capacity refusal.
        void commit_reads() {
            if (!loop_) return;
            Rob<kRobWindow>& rob = client_->rob();
            bool completed_locally = false;
            for (uint32_t i = 0; i < count_; i++) {
                Op& op = rob.at(storage_->ids[i]);
                if (loop_->wb_group_policy()) op.wb_owners_lo = op.wb_owners_hi = 0;
                if (storage_->kinds[i] == ReadKind::Error) {
                    rob.complete_pending_read_local(storage_->ids[i]);
                    op.state.store(OpState::Done, std::memory_order_release);
                    completed_locally = true;
                    continue;
                }
                if (storage_->kinds[i] == ReadKind::Scatter) {
                    ScatterState* state = storage_->scatter[i];
                    if (!state || !storage_->scatter_tasks[i]) std::abort();
                    ScatterDispatch dispatch;
                    dispatch.state = state;
                    dispatch.nshards = storage_->scatter_tasks[i];
                    op.attach_scatter_state(state);
                    storage_->scatter[i] = nullptr;  // the Op/IO retirement path owns it now
                    loop_->self_->note_command(op.spec->id);
                    for (uint32_t task = 0; task < dispatch.nshards; task++) {
                        const int32_t shard = xshard_dispatch_shard(dispatch, task);
                        const uint32_t worker = loop_->srv_->worker_of_shard(shard);
                        if (loop_->wb_group_policy()) wblat::route(*client_, op, storage_->ids[i], worker, true);
                        loop_->srv_->thread(worker).post_task_reserved_quiet(
                            loop_->self_->id(), Task{client_, storage_->ids[i], shard, state},
                            loop_->self_->sig());
                        consume(worker);
                        loop_->touch_worker(worker);
                    }
                } else {
                    const uint32_t worker = loop_->srv_->worker_of_shard(op.shard);
                    if (loop_->wb_group_policy()) wblat::route(*client_, op, storage_->ids[i], worker);
                    loop_->srv_->thread(worker).post_task_reserved_quiet(
                        loop_->self_->id(), r7::learn_stamped(Task{client_, storage_->ids[i], -1, nullptr}, loop_->srv_->reorder_learning()),
                        loop_->self_->sig());
                    consume(worker);
                    loop_->touch_worker(worker);
                }
                rob.publish_pending_read_local_to_owner(storage_->ids[i]);
            }
            // A partial plan's suffix is still local. Publish its exact fallback tags only after
            // the prepared prefix is irrevocable; cancel/backpressure before commit must leave the
            // lane untouched so a later EX pass can probe it normally.
            for (uint32_t i = 0; i < partial_count_; i++) {
                const uint32_t pending = partial_begin_ + i;
                loop_->fused_executor_->preserve_local_read_fallback(
                    client_, storage_->ids[pending], storage_->reasons[pending]);
            }
            if (count_) {
                ReadLocalStats& stats = loop_->self_->read_local_stats();
                for (uint32_t i = 0; i < count_; i++) {
                    loop_->fused_executor_->note_local_read_demoted(rob.at(storage_->ids[i]));
                    stats.note_fallback(storage_->reasons[i],
                                        read_local_mget(rob.at(storage_->ids[i])));
                    if (rob.at(storage_->ids[i]).spec->flags & CmdFlags::ReadLocalHash)
                        loop_->self_->read_local_hash_stats().note_fallback(storage_->reasons[i]);
                }
            }
            if (completed_locally) {
                // Error lowering can finish an MGET locally; release its fence through the
                // ordinary completion wake in both O1 modes.
                loop_->fused_executor_completion(client_);
            }
            count_ = 0;  // every prepared scatter/marker is now owned by its published Op
            if (reserved_current_worker_ < 0) {
                for (uint32_t i = 0; i < nowners_; i++)
                    if (storage_->remaining[i]) std::abort();
                clear();
            }
        }

        void post_current(const Task& task, uint32_t worker) {
            if (!loop_ || reserved_current_worker_ != static_cast<int32_t>(worker)) std::abort();
            if (loop_->wb_group_policy())
                wblat::route(*client_, client_->rob().at(task.op_id), task.op_id, worker, task.scatter != nullptr);
            loop_->srv_->thread(worker).post_task_reserved_quiet(loop_->self_->id(), task,
                                                                 loop_->self_->sig());
            consume(worker);
            loop_->touch_worker(worker);
            for (uint32_t i = 0; i < nowners_; i++)
                if (storage_->remaining[i]) std::abort();
            clear();
        }

    private:
        void add_owner(uint32_t worker) {
            uint32_t at = 0;
            while (at != nowners_ && storage_->owners[at] != worker) at++;
            if (at == nowners_) {
                if (nowners_ == kMaxThreads) std::abort();
                storage_->owners[nowners_] = worker;
                storage_->remaining[nowners_] = 0;
                nowners_++;
            }
            storage_->remaining[at]++;
        }

        void consume(uint32_t worker) {
            uint32_t at = 0;
            while (at != nowners_ && storage_->owners[at] != worker) at++;
            if (at == nowners_ || !storage_->remaining[at]) std::abort();
            storage_->remaining[at]--;
        }

        void discard_prepared_reads() {
            if (!loop_ || !client_) return;
            Rob<kRobWindow>& rob = client_->rob();
            for (uint32_t i = 0; i < count_; i++) {
                Op& op = rob.at(storage_->ids[i]);
                if (storage_->scatter[i]) {
                    xshard_abandon_unpublished(storage_->scatter[i], loop_->scatter_pool_,
                                               loop_->self_->id());
                    storage_->scatter[i] = nullptr;
                }
                if (read_local_mget(op)) read_local_clear_reply(op);
            }
        }

        void cancel() {
            if (!loop_) return;
            if (reservations_live_)
                for (uint32_t i = 0; i < nowners_; i++)
                    if (storage_->remaining[i])
                        loop_->srv_->thread(storage_->owners[i])
                            .cancel_task_reservation(loop_->self_->id(), storage_->remaining[i]);
            discard_prepared_reads();
            clear();
        }

        void clear() {
            loop_ = nullptr;
            client_ = nullptr;
            count_ = nowners_ = 0;
            partial_begin_ = partial_count_ = 0;
            reserved_current_worker_ = -1;
            reservations_live_ = false;
            partial_ = false;
            storage_.reset();
        }

        IoLoop* loop_ = nullptr;
        Client* client_ = nullptr;
        std::unique_ptr<Storage> storage_;
        uint32_t count_ = 0;
        uint32_t nowners_ = 0;
        uint32_t partial_begin_ = 0;
        uint32_t partial_count_ = 0;
        int32_t reserved_current_worker_ = -1;
        bool reservations_live_ = false;
        bool partial_ = false;
    };

template <bool Fused>
 template <bool IofusedPrivateQueue>
 void ExLoopT<Fused>::learn_exec_batch_prefetched(const Task* batch, uint32_t n) {
    auto dispatch = [&](const Task* tasks, uint32_t count) {
#ifdef TOMO_HELD_UNIT
        ++held_test_exec_spans_;
#endif
        exec_batch_prefetched<IofusedPrivateQueue>(tasks, count);
    };
    learning_ = srv_->reorder_learning();
    auto& worker = learning_->workers[self_->id()];
    if (!ordered_deferred_.empty()) {
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ != 30)
#endif
        {
            for (unsigned i = 0; i < n; ++i) ordered_deferred_.push_back(batch[i]);
            if (auto* held = srv_->held_owner(self_->id()))
                held->counts[r7::OrderedAdmissions] += n;
            return;
        }
    }
    if (worker.countdown >= n) {
        worker.countdown -= n;
        dispatch(batch, n);
        return;
    }
    const unsigned prefix = worker.countdown;
    worker.countdown = 0;
    if (prefix) dispatch(batch, prefix);
    auto ticket = r7_learning_sample(batch[prefix]);
    if (!ticket.worker) {
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ != 33 && held_test_control_ != 36)
#endif
        {
            if (auto* held = srv_->held_owner(self_->id()))
                ++held->counts[r7::UnsampledBatches];
            worker.countdown -= std::min<uint64_t>(worker.countdown, n - prefix - 1);
            dispatch(batch + prefix, n - prefix);
            return;
        }
    }
    auto sample_clock = [this] {
#ifdef TOMO_HELD_UNIT
        return held_clock();
#else
        return now_ns();
#endif
    };
    if (ticket.worker) ticket.start(*ticket.worker, ticket.cell, sample_clock);
    dispatch(batch + prefix, 1);
    ticket.finish(xshard_retries_.empty(), sample_clock);
    if (prefix + 1 < n) {
        worker.countdown -= std::min<uint64_t>(worker.countdown, n - prefix - 1);
        dispatch(batch + prefix + 1, n - prefix - 1);
    }
 }


template <bool Fused>
uint32_t ExLoopT<Fused>::learn_long_yield_rotation(bool abandon, bool oldest) {
    if (abandon) held_admit_all(r7::BarrierAdmissions);
    if (!long_yield_pending_) return 0;
    if (long_yield_pending_->empty()) {
        if (abandon) { delete long_yield_pending_; long_yield_pending_ = nullptr; }
        return 0;
    }
    Server::ClientWorkScope work(*srv_, self_->id());
    uint32_t n = 0;
    for (auto it = long_yield_pending_->begin(); it != long_yield_pending_->end();) {
        auto& p = *it;
        auto& stats = p.scan ? srv_->long_yield_scan_stats(self_->id())
                             : srv_->long_yield_stats(self_->id());
        if (!abandon && !oldest && p.rotation == long_yield_rotation_id_) { ++it; continue; }
        // BITCOUNT owns immutable bytes; SCAN must wait through a snapshot's
        // task freeze before consulting the live table again.
        if (!abandon && snapshot_blocks_tasks() && (oldest || p.scan)) {
            if (oldest) {
                long_yield_freeze(long_yield_service_end_, long_yield_was_frozen_,
                                  now_ns(), true);
                return n;
            }
            ++it; continue;
        }
        if (!abandon) {
            const uint64_t stamp = now_ns();
            auto& d = long_yield_diagnostics;
            const uint64_t gap = stamp - p.last_slice_ns;
            if (p.resumed) {
            d.gap_max_ns = std::max(d.gap_max_ns, gap);
            d.gap_max_rotations = std::max(d.gap_max_rotations,
                                          long_yield_rotation_id_ - p.last_slice_rotation);
            unsigned bucket = 0;
            for (uint64_t limit = 1000; bucket < 5 && gap > limit; limit *= 10) ++bucket;
            ++d.gap_hist[bucket];
            }
            p.resumed = true;
            p.last_slice_ns = stamp;
            p.last_slice_rotation = long_yield_rotation_id_;
        }
        p.rotation = long_yield_rotation_id_;
        ++n;
        // ExDrain cannot hand off a store until this sidecar is empty.
        if (srv_->worker_of_shard(p.task.shard) != self_->id()) std::abort();
        auto sample = abandon ? r7::LearnTicket{} : r7_learning_sample(p.task);
        if (sample.worker) sample.start(*sample.worker, sample.cell, [] { return now_ns(); });
        const uint64_t started = p.arm.latency_tracking ? latency_tracking_start() : 0;
        bool finished = abandon;
        auto wb_slow = wb_slow_scope(!abandon);
        if (!abandon) {
            stats.resumptions.fetch_add(1, std::memory_order_relaxed);
            stats.slices.fetch_add(1, std::memory_order_relaxed);
#ifndef TOMO_LONG_YIELD_NO_PROGRESS
            if (p.scan) {
#ifndef TOMO_SCAN_YIELD_NO_PROGRESS
                Shard& sh = srv_->shard(p.task.shard);
                sh.set_cached_now_ms(cached_now_ms_, cached_lru_clock_);
                finished = long_yield_scan_step(sh,
                    p.task.client->rob().at(p.task.op_id), p.scan_state);
                sh.publish_size();
#endif
            } else finished = long_yield_step(p);
#endif
        }
        sample.finish(!abandon, [] { return now_ns(); });
        if (p.arm.latency_tracking && !abandon)
            latency_tracking_part(self_->id(), p.task.client->rob().at(p.task.op_id), started);
        if (!finished) {
            if (oldest) return n;
            ++it; continue;
        }
        Op& op = p.task.client->rob().at(p.task.op_id);
        if (abandon) reply_err(op.sink(), "ERR server shutting down");
        else if (p.scan) long_yield_scan_reply(op, p.scan_state);
        else reply_int(op.sink(), p.count);
        if (p.pin) {
            p.store->unborrow(p.pin);
            stats.pins.fetch_sub(1, std::memory_order_relaxed);
        }
        if (p.arm.armed())
            slowlog_record(self_->id(), p.task.client->id(), op, now_ns() - p.started,
                           p.now_ms, p.arm, true, p.started);
        if (p.arm.latency_tracking) {
            if (abandon) latency_tracking_forget(op);
            else latency_tracking_retire(self_->id(), op);
        }
        Client* client = p.task.client;
        const bool scan = p.scan;
        // Erase all borrowed state before Done permits the IO owner to retire.
        it = long_yield_pending_->erase(it);
        long_yield_diagnostics.pending = long_yield_pending_->size();
        if (scan && !abandon && aof_manager_ && aof_manager_->defer_completion(self_->id(), op, client)) {
            if (oldest) return n;
            continue;
        }
        op.state.store(OpState::Done, std::memory_order_release);
        notify_sender(client);
        if (oldest) return n;
    }
    if (abandon) { delete long_yield_pending_; long_yield_pending_ = nullptr; }
    return n;
}

template <bool Fused>
template <bool IofusedPrivateQueue>
    uint32_t ExLoopT<Fused>::r7_drain_tasks_read_local_interleaved(bool unmasked, bool& owner_work_remains) {
        // A byte array supplies implicit-lifetime array storage in C++20.
        // Only received slots contain Tasks; their trivial lifetime may be
        // replaced when a full batch is reused. Empty polls initialize nothing.
        static_assert(std::is_trivially_copyable_v<Task> && std::is_trivially_destructible_v<Task>);
        alignas(Task) std::byte storage[sizeof(Task) * kReadLocalOwnerTaskChunkOps];
        auto& batch = *reinterpret_cast<Task(*)[kReadLocalOwnerTaskChunkOps]>(storage);
        uint32_t held = 0;
        r7::HeldBatchFold fold;
        uint32_t local_work = 0;
        auto take = [&](const Task& task) {
            std::construct_at(&batch[held++], task);
            fold.add(batch, held);
            if (held != kReadLocalOwnerTaskChunkOps) return false;
            held_batch<IofusedPrivateQueue>(batch, held, fold.ranks, fold.multi);
            held = 0; fold = {};
            return true;
        };
        auto local_turn = [&] {
            // A local read must not run between a last-owner install and this batch's epoch
            // publication. This boundary still batches every group in the preceding owner chunk.
            flush_xshard_commits();
            local_work += drain_local_read_owner_boundary();
        };
        const uint32_t n = self_->drain_task_producer_chunks<IofusedPrivateQueue>(
            kReadLocalOwnerTaskChunkOps, take, local_turn, unmasked);
        if (held) {
            held_batch<IofusedPrivateQueue>(batch, held, fold.ranks, fold.multi);
            local_turn();
        }
        owner_work_remains =
            self_->notified_task_depth_capped(1) != 0 || fairlane_owner_debt_pending();
        self_->sig().ops += n;
        return n + local_work;
    }

template <bool Fused>
uint32_t  ExLoopT<Fused>::/* TOMO_TOOL_BIND r7_fused_baseline_pass */r7_fused_baseline_pass() {
    if (auto* held = srv_->held_owner(self_->id())) ++held->counts[r7::ProgressPasses];
    TOMO_R7_PATH();
        static_assert(Fused);
        if (read_local_enabled()) return /* TOMO_TOOL_BIND r7_fused_pass_impl */r7_fused_pass_impl<kGenthreadExBatchOps, true, false, true>();
        return r7_fused_pass_impl<kGenthreadExBatchOps, true>();
    }

template <bool Fused>
template <uint32_t BatchOps, bool ConsumeTasks, bool IofusedPrivateQueue,
              bool InterleaveLocalReads>
    uint32_t  ExLoopT<Fused>::r7_fused_pass_impl() {
    TOMO_R7_PATH();
#if TOMO_STRICT_BUILD
        order::ExecutionScope ord_pass_scope(self_->id(), nullptr);
        srv_->ord_poll(self_->id());
#endif
        // Phase 1: bind the rotation lifetime, refresh clocks, and check ownership barriers.
        ++exec1s_counters[self_->id()].owner_passes;
        Server::ClientWorkScope client_work(*srv_, self_->id());
        // Borrows this thread/server until scope exit and seq_cst-publishes quiescence only
        // after nested drains have consumed every foreign capture; no Client lifetime is owned.
        struct RotationBoundary {
            bool enabled;
            ThreadCtx* self;
            Server* server;
            ~RotationBoundary() {
                if (enabled) self->publish_read_local_tick(server->read_local_epoch());
            }
        } rotation_boundary{read_local_enabled(), self_, srv_};
        cached_now_ms_ = realtime_ms();
        // LB can change this owner's shard vector. Retirement sinks must follow that ownership
        // before any work. Server::adopt_read_local_retire_sink binds at the ownership edge;
        // this pass reaffirms the binding. lb_control_pass also rebinds notification sinks.
        if (lb_rebind_pending_ && srv_->lb_stage() != LbStage::ExDrain)
            read_local_rebind_owned_shards_after_lb();
#ifdef TOMO_RL_CACHE_DEBUG
        if constexpr (Fused)
            if (read_local_enabled())
                srv_->debug_assert_read_local_sinks_follow_ownership(self_->id());
#endif
        const bool lb_frozen = lb_controller_armed_ && srv_->lb_stage() == LbStage::ExDrain;
        if (!lb_frozen) refresh_live_config();
        if (maxmemory_enabled_)
            cached_lru_clock_ = static_cast<uint8_t>(
                (static_cast<uint64_t>(cached_now_ms_ / 1000) >> kLruClockShift) & 0x1f);

        [[maybe_unused]] bool owner_work_remains = false;
        bool fairlane_turn = false;
        if constexpr (InterleaveLocalReads) {
            static_assert(Fused && ConsumeTasks);
            static_assert(BatchOps == kReadLocalOwnerTaskChunkOps);
            if (!read_local_enabled()) std::abort();
            // Retry, migration and snapshot debt keep their required order. Only a turn free
            // of that debt caps fresh owner work before writeback.
            fairlane_turn = !lb_frozen && !fairlane_owner_debt_pending();
            if (fairlane_turn) {
                compact_local_read_tombstones();
                fairlane_turn = read_local_impl().lane_count != 0;
            }
        }
        // Phase 2: drain local captures, then service frozen or runnable owner work in order.
        uint32_t did = 0;
        if (fairlane_turn) {
            // EARLY: reads parsed by the preceding IFID phase get the first execution/reply slots.
            did += drain_local_reads_bounded(kReadLocalDrainChunkOps);
        } else {
            // Consume every local capture before owner work or the rotation's QSBR tick.
            did += drain_local_reads();
        }
        if (lb_frozen) {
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
                             r7_drain_tasks<BatchOps,
                                                                         IofusedPrivateQueue>(true);
                    }
                flush_xshard_commits();
                did += aof_flush_pass();
                did += drain_notify_keyless(self_->sig());
            }
#if TOMO_STRICT_BUILD
            if (srv_->lb_acked(self_->id())) strict_suspend_wake();
#endif
            did += ring_.for_each_cqe([&](io_uring_cqe* cqe) { on_cqe(cqe); });
            did += lb_control_pass();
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
                        if (snapshot_owner_state_ == SnapshotOwnerState::None) {
                            if (fairlane_turn)
                                did +=
                                    r7_drain_tasks_read_local_interleaved<IofusedPrivateQueue>(
                                        false, owner_work_remains);
                            else
                                did += r7_drain_tasks<BatchOps, IofusedPrivateQueue>();
                        } else {
                            did += drain_tasks_snapshot<BatchOps, IofusedPrivateQueue>();
                        }
                    }
            }
#if TOMO_STRICT_BUILD
            if (snapshot_blocks_tasks()) strict_suspend_wake();
#endif
            flush_xshard_commits();
            if (__builtin_expect(srv_->blocking_waiters() != 0, false) &&
                !shutdown_snapshot_blocks_tasks() && cached_now_ms_ >= blocking_beat_ms_) {
                did += blocking_owner_cycle(*srv_, *self_, ring_, cached_now_ms_, true);
                blocking_beat_ms_ = cached_now_ms_ + 10;
            }
            did += aof_flush_pass();
            did += ring_.for_each_cqe([&](io_uring_cqe* cqe) { on_cqe(cqe); });
        }
        // Phase 3: finish local tails and reclamation, then run the control tail outside an
        // LB freeze. An LB-frozen pass may already have acknowledged above and touches no shard here.
        if (fairlane_turn) {
            owner_work_remains |= fairlane_owner_debt_pending();
            if (!owner_work_remains) did += drain_local_read_tail();
            // Parser-created tombstones must not cross the WB corpse-grace boundary.
            compact_local_read_tombstones();
        }
        if (read_local_enabled()) {
            did += read_local_impl().deferred.drain_ready();
            note_rl_drain_turn();
            // One rotation of the lane-admission pressure window has elapsed.
            if (__builtin_expect(read_local_impl().lane_pressure != 0, false))
                read_local_impl().lane_pressure--;
            // Adopt the debug cap with one relaxed load per rotation, storing only on change.
            // Admission reads the thread-local uint16. Zero derives the physical lane capacity.
            const uint32_t cap = srv_->debug_read_local_lane_cap();
            const uint16_t want = cap == 0
                                      ? static_cast<uint16_t>(kInboxSlots)
                                      : static_cast<uint16_t>(std::min<uint32_t>(cap, kInboxSlots));
            if (__builtin_expect(read_local_impl().lane_admit_cap != want, false))
                read_local_impl().lane_admit_cap = want;
        }
        if (!lb_frozen) did += owner_control_tail();
        // Incoming deferred task work and outstanding IO do not require any
        // owner task to have progressed first. Keep the fused loop active until
        // those CQEs can be reaped on its next pass.
        if (ring_.completion_service_needed()) {
            ring_.submit_and_reap();
            ++did;
        }
        // Phase 4: account for progress, then audit queue state after bounded idle spinning.
        if (did) {
            fused_idle_spins_ = 0;
            return did;
        }
        if constexpr (!ConsumeTasks) return 0;
        if (lb_frozen) return 0;
        if (idle_spin_again(fused_idle_spins_, srv_->idle_stats(self_->id()))) return 0;
        fused_idle_spins_ = 0;
        if constexpr (InterleaveLocalReads) {
            did = fairlane_turn ? /* TOMO_TOOL_BIND r7_sweep */r7_sweep<BatchOps, ConsumeTasks, IofusedPrivateQueue, true>()
                                : r7_sweep<BatchOps, ConsumeTasks, IofusedPrivateQueue>();
        } else {
            did = r7_sweep<BatchOps, ConsumeTasks, IofusedPrivateQueue>();
        }
        if (ring_.completion_service_needed()) {
            ring_.submit_and_reap();
            ++did;
        }
        return did;
    }

template <bool Fused>
uint32_t  ExLoopT<Fused>::/* TOMO_TOOL_BIND r7_fused_baseline_sweep */r7_fused_baseline_sweep() {
    TOMO_R7_PATH();
        static_assert(Fused);
        if (read_local_enabled())
            return /* TOMO_TOOL_BIND r7_fused_sweep_impl */r7_fused_sweep_impl<kGenthreadExBatchOps, true, false, true>();
        return r7_fused_sweep_impl<kGenthreadExBatchOps, true>();
    }

template <bool Fused>
template <uint32_t BatchOps, bool ConsumeTasks, bool IofusedPrivateQueue,
              bool InterleaveLocalReads>
    uint32_t  ExLoopT<Fused>::r7_fused_sweep_impl() {
    TOMO_R7_PATH();
#if TOMO_STRICT_BUILD
        order::ExecutionScope ord_pass_scope(self_->id(), nullptr);
        srv_->ord_poll(self_->id());
#endif
        ++exec1s_counters[self_->id()].owner_passes;
        if (lb_controller_armed_ && srv_->lb_dispatch_paused())
            return r7_fused_pass_impl<BatchOps, ConsumeTasks, IofusedPrivateQueue>();
        // Borrows this thread/server until scope exit and seq_cst-publishes quiescence only
        // after nested drains have consumed every foreign capture; no Client lifetime is owned.
        struct RotationBoundary {
            bool enabled;
            ThreadCtx* self;
            Server* server;
            ~RotationBoundary() {
                if (enabled) self->publish_read_local_tick(server->read_local_epoch());
            }
        } rotation_boundary{read_local_enabled(), self_, srv_};
        cached_now_ms_ = realtime_ms();
        if (lb_rebind_pending_) read_local_rebind_owned_shards_after_lb();
        uint32_t did = 0;
        if constexpr (InterleaveLocalReads) {
            if (!read_local_enabled()) std::abort();
            if (fairlane_owner_debt_pending()) {
                did += drain_local_reads() + r7_sweep<BatchOps, ConsumeTasks, IofusedPrivateQueue>();
            } else {
                compact_local_read_tombstones();
                if (read_local_impl().lane_count) {
                    did += drain_local_reads_bounded(kReadLocalDrainChunkOps);
                    did += r7_sweep<BatchOps, ConsumeTasks, IofusedPrivateQueue, true>();
                } else {
                    did += r7_sweep<BatchOps, ConsumeTasks, IofusedPrivateQueue>();
                }
            }
        } else {
            did += drain_local_reads() + r7_sweep<BatchOps, ConsumeTasks, IofusedPrivateQueue>();
        }
        if (read_local_enabled()) {
            did += read_local_impl().deferred.drain_ready();
            note_rl_drain_turn();
        }
        if (ring_.completion_service_needed()) {
            ring_.submit_and_reap();
            ++did;
        }
        return did;
    }

template <bool Fused>
template <uint32_t BatchOps, bool ConsumeTasks,
              bool IofusedPrivateQueue, bool InterleaveLocalReads>
    uint32_t  ExLoopT<Fused>::r7_sweep() {
    TOMO_R7_PATH();
        Server::ClientWorkScope client_work(*srv_, self_->id());
        [[maybe_unused]] bool owner_work_remains = false;
        uint32_t n = snapshot_control_pass<BatchOps, IofusedPrivateQueue>() +
                     service_stale_forwards<BatchOps, IofusedPrivateQueue>() + drain_releases(true);
        if (__builtin_expect(notify_retries_pending(), false)) n += service_notify_retries();
        if (!snapshot_blocks_tasks()) {
            n += service_multi_retries<IofusedPrivateQueue>();
            n += service_atomic_deferred<IofusedPrivateQueue>();
            n += service_xshard_retries<IofusedPrivateQueue>();
            if (xshard_retries_.empty())
                n += service_ordered_deferred<BatchOps, IofusedPrivateQueue>();
            if constexpr (ConsumeTasks)
                if (xshard_retries_.empty() && ordered_deferred_.empty()) {
                    if (snapshot_owner_state_ == SnapshotOwnerState::None) {
                        if constexpr (InterleaveLocalReads)
                            n += r7_drain_tasks_read_local_interleaved<IofusedPrivateQueue>(
                                true, owner_work_remains);
                        else
                            n += r7_drain_tasks<BatchOps, IofusedPrivateQueue>(true);
                    } else {
                        n += drain_tasks_snapshot<BatchOps, IofusedPrivateQueue>(true);
                    }
                }
        }
        if constexpr (InterleaveLocalReads) {
            owner_work_remains |= fairlane_owner_debt_pending();
            if (!owner_work_remains) n += drain_local_read_tail();
            compact_local_read_tombstones();
        }
        flush_xshard_commits();
        n += active_expire_cycle() + atomic_cleanup_cycle(64);
        n += drain_notify_keyless(self_->sig(), /*force=*/true);
        if (__builtin_expect(srv_->blocking_waiters() != 0, false) &&
            !shutdown_snapshot_blocks_tasks())
            n += blocking_owner_cycle(*srv_, *self_, ring_, cached_now_ms_, true);
        n += aof_flush_pass();
        // Normally flush_xshard_commits empties the queue synchronously. The DEBUG hold can
        // retain it across passes; both split and fused idle paths consult this sweep before
        // parking, so keep polling until the control connection releases the latch.
        if (__builtin_expect(xshard_commit_pending_, false)) n++;
        return n;
    }

template <bool HasUnix, bool HasTls, bool kEp, bool Fused>
    void  IoLoop::/* TOMO_TOOL_BIND r7_run_loop */r7_run_loop() {
    TOMO_R7_PATH();
#if TOMO_STRICT_BUILD
        order::ExecutionScope ord_loop_scope(self_->id(), nullptr);
#endif
        struct BusyBinding {
            BusyBinding(IoLoop* loop) {
                script_bind_busy_pass(loop, [](void* raw, Op* op, bool function, uint64_t generation) {
                    static_cast<IoLoop*>(raw)->script_busy_connections<kEp>(op, function, generation);
                });
            }
            ~BusyBinding() { script_bind_busy_pass(nullptr, nullptr); }
        } busy_binding(this);
        // Phase 1: bind tenure state, read-local publication, and listener receives.
        LoopSignals& sig = self_->sig();
        IoTenure tenure(sig);
    // Bind once at armed fused IO role entry.
    if constexpr (Fused) if (fused_executor_ && srv_->read_local_enabled() && r7::shadow_available())
        fused_executor_->bind_read_local_demotion(this,
            [](void* p, Client* client, const uint64_t* probed,
               const ReadLocalFallbackReason* fallbacks, uint32_t count, uint32_t& demoted) {
                return static_cast<IoLoop*>(p)->/* TOMO_TOOL_BIND r7_fused_demote_local_read_batch */r7_fused_demote_local_read_batch(
                    client, probed, fallbacks, count, demoted);
            });

        Ring::RegisteredFd registered_io(Fused ? &ring_ : nullptr);
        Ring::RegisteredFd registered_ex(
            Fused && fused_executor_ ? &fused_executor_->ring() : nullptr);
        // Thread identity is fixed for this run. Hoist hint addressing out of
        // both boundaries rather than rediscovering it through the executor.
        const auto* const owner_bell = &fused_owner_bells[self_->id()];
        wb_rule::IdleWindow wb_idle;
        wb_rule::LatencyWindow wb_latency;
        auto* const wb_groups = srv_->wb_group_thread(self_->id());
        wblat::Binding wb_binding(wb_groups);
        wb_group_bind();
        Server::DebugSleepWorker sleep_worker(srv_->debug_sleep_coordinator(), self_->id());
        if constexpr (Fused) {
            if (srv_->read_local_enabled()) {
                // Resume BEFORE sampling the epoch, as at the network-wait boundary.
                if (ThreadCtx::read_local_publication_parked(self_->read_local_publication()))
                    self_->resume_read_local_tick();
                self_->publish_read_local_tick(srv_->read_local_epoch());
                self_->set_read_local_lane_active(true);
            }
        }
        if constexpr (!kEp) {
            if (listen_fd_ >= 0) arm_accept(UrKind::Accept);
            if constexpr (HasTls) arm_accept(UrKind::TlsAccept);
            if constexpr (HasUnix)
                if (unix_listen_fd_ >= 0) arm_accept(UrKind::UnixAccept);
        }
        while (!self_->stop_flag().load(std::memory_order_relaxed) && self_->role() == Role::Ifid) {
            PassRequestWindow request_window;
            // Phase 2: snapshot pass controls and reclaim clients past their grace steps.
            srv_->debug_sleep_poll(self_->id());
            const uint64_t pass_ns = tenure.pass();
            if constexpr (Fused) if (fused_executor_) fused_executor_->r7_learning_beat(pass_ns);
            if (wb_groups) wb_groups->pass(pass_ns);
            wb_clock_ = {pass_ns / 1000, wb_groups ? uint16_t{0} : wb_latency.bound_us(), false, UINT32_MAX,
                         wb_config_.policy == 1 && wb_config_.complete_wait_us < 0 ? &wb_latency : nullptr};
            Server::DatabaseWorkScope database_work(*srv_, self_->id());
#ifdef TOMO_MDBQSBR_TEST
            if (DatabaseMapTestHooks::loop_pass) {
                DatabaseMapTestHooks::loop_pass(*srv_, *self_, 1);
                continue;
            }
#endif

            lb_pass_begin();    // one shared pause snapshot before any connection parsing
            flip_pass_begin();  // one acquire before any parser or cron in this IO pass
            refresh_notify_config();
            // One relaxed (unordered) load of the shared feature mask per IO batch;
            // per-operation hooks use the cached armed decision.
            if (__builtin_expect(srv_->climon_armed() != climon_armed_cached_, false))
                climon_refresh_armed();
            const bool pause_armed = climon_pause_armed();
            const bool client_cron_armed = !flip_dispatch_paused() && srv_->client_cron_armed();
            const bool client_lb_signal_armed = client_lb_signal_armed_;
            // The elected IO checks periodic saves on the one-second beat and signal stops
            // every pass, so a signal request does not wait for the next save-cron deadline.
            // Election is private: never read Placement's mutable vectors on a hot pass.
            const bool save_cron_armed = !flip_dispatch_paused() && save_cron_writer_;
            const bool client_cron_newly_armed = client_cron_armed && !client_cron_was_armed_;
            if (!client_cron_armed && __builtin_expect(client_cron_was_armed_, false)) {
                // Turning the last client cron consumer off also retires output accounting once.
                // The disabled write-back specialization then has no per-serve cleanup branch.
                for (Client* c : self_->clients()) c->stop_obuf_tracking();
            }
            client_cron_was_armed_ = client_cron_armed;
            sig.iterations++;
            if constexpr (Fused) if (fused_executor_) fused_executor_->long_yield_begin_rotation();
            reap_dead();  // free clients dead for a full iteration -- see close_client
            scatter_pool_.reap_deferred();

            uint32_t did = 0;
            uint32_t wb_completions = 0;
            {
                // The pass-boundary clock is already sampled. Reuse that same cut for
                // every monotonic millisecond consumer instead of issuing separate clock_gettime
                // reads for pause, cron and WAIT. A pass is microseconds; their public granularity
                // is milliseconds or seconds.
                bool pass_time_cached = pause_armed || client_cron_armed || save_cron_armed ||
                                        client_lb_signal_armed || lb_controller_armed_ ||
                                        !deferred_timers_.empty();
                if (__builtin_expect(pass_time_cached, true)) {
                    cached_now_ms_ = pass_ns / 1000000ull;
                    cached_now_s_ = static_cast<uint32_t>(cached_now_ms_ / 1000);
                }
                if (__builtin_expect(pause_armed && cached_now_ms_ >= climon_pause_deadline_ms_,
                                     false))
                    climon_release_pause();
                if (client_cron_newly_armed) {
                    for (Client* c : self_->clients()) c->set_last_interaction_s(cached_now_s_);
                    client_cron_beat_ms_ = cached_now_ms_;
                }
                if (self_->sample_depth(pass_ns / 1000)) {
                    // CLOCK_THREAD_CPUTIME_ID can require a real syscall. cpu_ns is diagnostic
                    // only (model demand uses wall-idle; physical placement uses busy/idle), so sample it
                    // on the 100us signal beat instead of every hot pass.
                    sig.cpu_ns = thread_cpu_ns();
                    refresh_age_sampling();
                    if (age_signals_armed_) sample_rob_head_age(sig.cached_now_us);
                }
                // Phase 3: drain transport, migrations, owner work, and reply retirement.
                // A dropped accept re-arm means the server stops taking connections entirely, so it
                // is retried every pass until it lands.
                if constexpr (!kEp) {
                    if (accept_pending_) fliplisten_retry_accept(UrKind::Accept);
                    if constexpr (HasTls)
                        if (tls_accept_pending_) arm_accept(UrKind::TlsAccept);
                    if constexpr (HasUnix)
                        if (unix_accept_pending_) arm_accept(UrKind::UnixAccept);
                }
                // BUGS9: frames refused for capacity retry, oldest first, before this pass's receive
                // completions parse fresh frames (capacity_wait.inc).
                if (__builtin_expect(!capacity_waiters_.empty(), false))
                    did += capacity_wait_retry([this](Client* c) {
                        if constexpr (HasTls)
                            if (c->is_tls()) return r7_parse_entry<true, Fused ? kGenthreadIfidBatchOps : 0>(c);
                        return r7_parse_entry<false, Fused ? kGenthreadIfidBatchOps : 0>(c);
                    });
                {
                    // In epoll mode this drains the doorbell mailbox instead of a CQ ring; the tag
                    // stream, and therefore this switch, is identical. See uring.h.
                    did += ring_.for_each_cqe(
                        [&](io_uring_cqe* cqe) { /* TOMO_TOOL_BIND r7_on_cqe */r7_on_cqe<HasTls, kEp, Fused>(cqe); });
                    if constexpr (!kEp) {
                        msr_publish();  // returned provided buffers, one store
                        if (recv_ring_controls[self_->id()]) msr_ring_pass(pass_ns);
                    }
                    if constexpr (kEp) did += /* TOMO_TOOL_BIND r7_epoll_pass */r7_epoll_pass<HasUnix, HasTls, Fused>(0);
                }
                did += service_client_migrations<kEp>();
                did += drain_client_transfers<kEp>();
                did += scatter_pool_.refresh_snapshot_floor(*srv_, self_->id());
                if constexpr (HasUnix) did += flush_handoffs();
                if constexpr (Fused) {
                    if (fused_executor_ && owner_bell->runnable.load(std::memory_order_relaxed))
                        did += fused_executor_->fused_owner_turn<true>();
                }
                did += multi_owner_pass_entry(*this);
                if (aof_writer_bound()) did += srv_->aof().writer_pass(*self_, ring_);
                if (snapshot_writer_bound()) did += srv_->snapshot().writer_pass(*self_, ring_);
                if (__builtin_expect(!deferred_timers_.empty(), false)) {
                    // CQ processing above may have created the first timer after the prologue.
                    if (!pass_time_cached) {
                        cached_now_ms_ = pass_ns / 1000000ull;
                        cached_now_s_ = static_cast<uint32_t>(cached_now_ms_ / 1000);
                        pass_time_cached = true;
                    }
                    did += deferred_timer_pass(cached_now_ms_);
                }
                did += flush_borrow_releases();
                if constexpr (Fused) {
                    if (__builtin_expect(!routing_forward_.empty(), false))
                        client_routing_cleanup_pass();
                    did += /* TOMO_TOOL_BIND r7_flush_ready */r7_flush_ready<HasTls, kEp, true, HasUnix, false>();
                } else {
                    wb_completions = collect_retire_work<HasUnix, kEp>();
                    did += wb_completions;
                    if (__builtin_expect(!routing_forward_.empty(), false))
                        client_routing_cleanup_pass();
                    did += r7_flush_ready<HasTls, kEp>();
                }
                if constexpr (Fused)
                    if (fused_executor_) did += fused_executor_->r7_learning_owner_service([](void* context) {
                        auto& loop = *static_cast<IoLoop*>(context);
                        return loop.self_->long_yield_inbound_ready(true) || loop.ring_.long_yield_completion_ready();
                    }, this, &ring_
#ifdef TOMO_SIGNALACCT_WITNESS
                    , [](void* witness) { static_cast<IoTenure<>*>(witness)->did_submit(); }, &tenure
#endif
                    );
                if constexpr (Fused) {
                    if (fused_executor_ && owner_bell->runnable.load(std::memory_order_relaxed))
                        did += fused_executor_->fused_owner_turn<true>();
                }
                // Phase 4: advance role/load control and deadline-driven maintenance.
                did += flip_control_pass<kEp>();
                if (__builtin_expect(
                        client_lb_signal_armed && cached_now_ms_ >= lb_client_signal_beat_ms_,
                        false)) {
                    did += lb_client_signal_pass();
                    lb_client_signal_beat_ms_ = cached_now_ms_ + 1000;
                }
                did +=  lb_control_pass();
                did += lb_wake_all_pass();
                if (__builtin_expect(client_cron_armed && cached_now_ms_ >= client_cron_beat_ms_,
                                     false)) {
                    const uint32_t hz = srv_->client_hz();
                    did += client_cron_pass(hz);
                    client_cron_beat_ms_ = cached_now_ms_ + 1000 / hz;
                }
                if (__builtin_expect(save_cron_armed && (srv_->signal_shutdown_pending() ||
                                                         cached_now_ms_ >= save_cron_beat_ms_),
                                     false)) {
                    did += srv_->save_cron_pass(*self_, ring_);
                    save_cron_beat_ms_ = cached_now_ms_ + 1000;
                }
            }
            if (wb_config_.policy == 1) wb_idle.observe(pass_ns, wb_clock_.completed);
            if constexpr (!Fused) {
                if (!did && wb_config_.policy == 1 && !pending_serve_.empty() && wb_idle.active(pass_ns))
                    did = 1;
            }
#if TOMO_STRICT_BUILD
            srv_->ord_poll(self_->id());
#endif
            // Phase 5: submit useful work, or sweep all clients before considering a park.
            // Flush prepared SQEs before looping. Recv re-arms and cross-ring wakes are
            // PREPARED during the work section but only reach the kernel on submit; taking
            // the busy path without submitting strands them in the SQ forever, and the peer
            // that is waiting on that wake never runs.
            if (did) {
                {
                    ring_.submit_and_reap();
#ifdef TOMO_SIGNALACCT_WITNESS
                    tenure.did_submit();
#endif
                }
                continue;
            }

            // Nothing to do: declare intent to block, re-check (a producer may have pushed between
            // the last drain and the flag being set), then wait.
            // Mask-independent sweep before parking. The mask is a hint for the hot path; it must
            // not be the only thing that can find queued work, or one lost bit wedges a connection
            // forever. Runs only when this thread has already concluded it has nothing to do.
            IdleStats::note(srv_->idle_stats(self_->id()).empty_passes);
            uint32_t sweep_work = 0;
            // The sweep's resume visits recompute this: true iff a connection still holds a
            // frame the global atomic window refused (script_window_resume).
            self_->atomic_admission_state().credit_wait = false;
            sweep_work = r7_sweep<HasUnix, HasTls, kEp, Fused>();
            if (sweep_work) {
                {
                    ring_.submit_and_reap();
#ifdef TOMO_SIGNALACCT_WITNESS
                    tenure.sweep_submit();
#endif
                }
                continue;
            }

            // Phase 6: publish the park, recheck every wake source, then wait and resume.
            // Idle accounting includes publication, inbound recheck,
            // epoll callbacks, the wait, and resume/clear.
            Span idle(sig.idle_ns);
            if (wb_config_.policy == 1) wb_idle.park();
#if !TOMO_STRICT_BUILD
            if (!capacity_waiters_.empty()) capacity_batch_park();
#endif
            const unsigned wait_ms = idle_timeout_ms(idle.start_ns() / 1000);
            if constexpr (Fused) {
                if (__builtin_expect(srv_->read_local_enabled(), false))
                    self_->publish_read_local_parked(srv_->read_local_epoch());
            }
            self_->arm_blocked();
#if TOMO_STRICT_BUILD
            const bool order_pending = srv_->ord_prepare_park(self_->id());
#endif
            // Paired with SlowScope's seq_cst publication before its parked
            // check. Either this recheck sees a changed owner or its wake sees us.
            const bool wb_busy_ready = wb_groups && wb_groups->busy_changed();
            const bool local_io_ready = receive_work_pending_ || ring_.buffered_completion_ready();
            // Credit-doorbell waiter: retired window credit has no inbound-channel entry.
            // Publish this IO after arm_blocked(), then recheck; a retirement's
            // Server::atomic_credit_doorbell() rings it so credit need not wait for the park timeout.
            const bool credit_room =
                __builtin_expect(self_->atomic_admission_state().credit_wait, false) &&
                srv_->atomic_credit_wait_arm(self_->id());
            // Fused owners: recheck owned shards' blocking dirty flags after the
            // arm_blocked fence, so a producer's lost conditional wake does not strand a blocked
            // client until the timeout. Cold: gated on a blocked client existing anywhere.
            [[maybe_unused]] const bool blocking_owed =
                Fused && __builtin_expect(srv_->blocking_waiters() != 0, false) &&
                blocking_owner_dirty_pending(*self_);
            // The IO retry lane is a park predicate too. Its producers CAS the head (seq_cst) and
            // then wake only a parked IO; this load after arm_blocked() is the other Dekker half,
            // so either it sees the node or the producer sees parked_ set and rings.
            const bool retry_ready = __builtin_expect(
                srv_->multi_retry_lane(self_->id()).head.load(std::memory_order_seq_cst) != nullptr,
                false);
            if (retry_ready) multi_retry_lane_note_pending();
            if constexpr (kEp) {
                // The park. Same 50ms ceiling as the ring wait, and for the same reason: the stop
                // flag is only re-read at the top of the loop, so an unbounded block would make
                // shutdown depend on a connection arriving.
                if constexpr (Fused) {
                    if (!wb_busy_ready && !local_io_ready && !credit_room && !blocking_owed && !retry_ready &&
                        !fused_executor_->fused_owner_ready() &&
                        !self_->any_fused_inbound() &&
                        (!fused_executor_ || !fused_executor_->long_yield_park_pending())
#if TOMO_STRICT_BUILD
                        && !order_pending
#endif
                        ) {
#ifdef TOMO_SIGNALACCT_WITNESS
                        tenure.park();
#endif
                        IdleStats::note(srv_->idle_stats(self_->id()).parks);
                        database_work.park();
                        r7_epoll_pass<HasUnix, HasTls, Fused>(wait_ms);
                        database_work.resume();
                    }
                } else if (!wb_busy_ready && !local_io_ready && !credit_room && !retry_ready && !self_->any_io_inbound()) {
#ifdef TOMO_SIGNALACCT_WITNESS
                    tenure.park();
#endif
                    IdleStats::note(srv_->idle_stats(self_->id()).parks);
                    database_work.park();
                    r7_epoll_pass<HasUnix, HasTls, false>(wait_ms);
                    database_work.resume();
                }
            } else {
                if constexpr (Fused) {
                    if (!wb_busy_ready && !local_io_ready && !credit_room && !blocking_owed && !retry_ready &&
                        !fused_executor_->fused_owner_ready() &&
                        !self_->any_fused_inbound() &&
                        (!fused_executor_ || !fused_executor_->long_yield_park_pending())
#if TOMO_STRICT_BUILD
                        && !order_pending
#endif
                        ) {
#ifdef TOMO_SIGNALACCT_WITNESS
                        tenure.park();
#endif
                        IdleStats::note(srv_->idle_stats(self_->id()).parks);
                        database_work.park();
                        ring_.submit_and_wait(1, wait_ms);
                        database_work.resume();
                    } else
                        ring_.submit_and_reap();
                } else {
                    if (!wb_busy_ready && !local_io_ready && !credit_room && !retry_ready && !self_->any_io_inbound()) {
#ifdef TOMO_SIGNALACCT_WITNESS
                        tenure.park();
#endif
                        IdleStats::note(srv_->idle_stats(self_->id()).parks);
                        database_work.park();
                        ring_.submit_and_wait(1, wait_ms);
                        database_work.resume();
                    } else
                        ring_.submit_and_reap();
                }
            }
            if constexpr (Fused) {
                // Become active conservatively before sampling the epoch. With the retirement RMW
                // and grace scan in the same seq-cst order, a reclaimer either sees this old tick
                // and waits or completed while we were parked; the epoch sample then acquires that
                // unlink before any later foreign slot probe.
                if (__builtin_expect(srv_->read_local_enabled(), false)) {
                    self_->resume_read_local_tick();
                    self_->publish_read_local_tick(srv_->read_local_epoch());
                }
            }
            self_->clear_blocked();
        }
        if constexpr (Fused) {
            if (fused_executor_) fused_executor_->long_yield_rotation(true);
        }
        // Phase 7: end the tenure, park read-local state, and finish deferred reclamation.
        const auto io_tenure = tenure.finish(self_->role() != Role::Ifid,
                                             self_->stop_flag().load(std::memory_order_relaxed));
        if constexpr (Fused) {
            // The read loop is over for this tenure. Teardown may take longer than another
            // owner's bounded retire queue can tolerate, but it performs no foreign store probe.
            if (srv_->read_local_enabled()) {
                self_->set_read_local_lane_active(false);
                self_->publish_read_local_parked(srv_->read_local_epoch());
            }
        }
        // Append after the read-local park: diagnostic allocation must not pin QSBR.
        srv_->record_io_tenure(self_->id(), io_tenure);
        // A close requested by the last pass's read/send path has no later flush_ready to drain it,
        // and an undrained entry would show up as a live connection in the shutdown accounting.
        if constexpr (kEp) {
            while (!epoll_closes_.empty()) {
                Client* victim = epoll_closes_.back();
                epoll_closes_.pop_back();
                epoll_close_now(victim);
            }
        }
        // The physical worker's AOF lifetime guard flushes its last owner state. The
        // writer continues draining until every physical worker has stopped posting.
        // The normal loop deliberately keeps a dead Client for two prologues so stale channel
        // entries cannot race its delete. At process shutdown all producers have observed the
        // shared stop flag and this IO owner is quiescent; finish those two deterministic grace
        // steps so TlsConn/SSL/BIO ownership is released before shutdown accounting is printed.
        reap_dead();
        reap_dead();
        wb_clock_.latency = nullptr;  // stack estimator ends with this IO tenure
    }

template <bool HasUnix, bool HasTls, bool kEp, bool Fused>
    uint32_t  IoLoop::r7_sweep() {
    TOMO_R7_PATH();
        uint32_t work = 0;
        if constexpr (HasUnix) work += flush_handoffs();
        if constexpr (Fused) {
            work += service_client_migrations<kEp>() + drain_client_transfers<kEp>(true) +
                    flush_borrow_releases() +
                    r7_flush_ready<HasTls, kEp, true, HasUnix, true>();
        } else {
            work += service_client_migrations<kEp>() + drain_client_transfers<kEp>(true) +
                    flush_borrow_releases() + collect_retire_work<HasUnix, kEp>(true) +
                    r7_flush_ready<HasTls, kEp>();
        }
        if (__builtin_expect(!routing_forward_.empty(), false)) client_routing_cleanup_pass();
        if (snapshot_writer_bound()) work += srv_->snapshot().writer_pass(*self_, ring_, true);
        if (aof_writer_bound()) work += srv_->aof().writer_pass(*self_, ring_, true);
        return work;
    }

template <bool HasTls, bool kEp, bool Fused>
    __attribute__((noinline)) uint32_t IoLoop::/* TOMO_TOOL_BIND r7_visit_active_rotating */r7_visit_active_rotating() {
    TOMO_R7_PATH();
        uint32_t work = 0;
        PassRequestTraversal<true> scan(pass_requests_local, active_.size());
        for (size_t idx = scan.start(); scan.valid(idx, active_.size());) {
            const uint64_t charged_before = scan.before(active_.size());
            Client* c = active_.at(idx);
            Client& conn = *c;
            DispatchResult dispatch_result = DispatchResult::Progress;
            TlsConn* tls = nullptr;
            if constexpr (HasTls) tls = tls_engine(c);
            if (backstop_pass_ && !c->serve_pending()) enqueue_serve(c);

            if constexpr (HasTls) {
                if (tls) {
                    // BIO_nwrite0 pins the input-ring frontier until the recv CQE commits it.
                    // SSL_write and opposite-direction BIO reads are proven safe while pinned,
                    // but SSL_read/SSL_accept consume the same direction and can move that
                    // frontier. Only the recv completion may drive inbound TLS while armed.
                    if (!c->closing() && !c->recv_armed())
                        (void)/* TOMO_TOOL_BIND r7_drive_tls */r7_drive_tls<kEp, Fused>(c);
                    else if (tls->userspace()) {
                        // A synchronous transport (socket-userspace SSL_write, epoll memory BIO)
                        // sends one plaintext unit per call and completes no CQE. Progress is work,
                        // or the loop parks with units left until the idle timeout.
                        if (wb_.pump_tls<kEp>(*c, *tls)) work++;
                        if (tls->socket_userspace() && tls->has_pinned_plain())
                            arm_tls_socket_poll<kEp>(c, tls->wanted());
                    }
                    // A successful fd handshake can switch transport under r7_drive_tls().
                    tls = tls_engine(c);
                    if constexpr (kEp)
                        if (wb_.take_send_failure()) epoll_request_close(c);
                }
            }

            // Reset only when the ROB is quiescent AND no recv is outstanding — see conn.h. Then
            // re-arm, in that order.
            if (c->scatter_barrier()) {
                broad_release_busy_escape(*c);
                if (c->blocked() && blocking_resume_move(*srv_, *self_, ring_, *c, scatter_pool_)) {
                    enqueue_serve(c);
                    work++;
                }
                // TEST HOOK (DEBUG BARRIER-HOLD) release, BEFORE the quiescence backstop so a
                // cleared latch and the backstop can both land in the same pass. Guarded on the
                // connection's own bit first, so production pays one byte test inside an arm that
                // already only runs when a barrier is set -- the server-wide load never happens.
                if (__builtin_expect(c->barrier_held_by(BarrierOwner::Debug), false) &&
                    !srv_->debug_barrier_hold_armed())
                    c->barrier_release(BarrierOwner::Debug);
                // With nothing in flight every production owner has completed by definition, so
                // this releases all of them at once. It is the backstop for the four owners
                // (WAIT, EXEC, pub/sub, CLIENT fan-out) that have no owner-scoped release site.
                if (c->rob().quiesced()) c->barrier_release_quiesced();
            }
            if (c->atomic_backpressure())
                script_window_resume(*srv_, scatter_pool_, self_->id(), *c);
            // Success, pre-commit rollback, and synchronous validation refusal all end by publishing
            // Idle. The flag travels with a migrated Client, so this runs on whichever IO owns it
            // after the FLIP and retries the still-unconsumed frame in the re-parse below.
            if (c->flip_backpressure() &&
                (!flip_dispatch_paused() ||
                 (!kSingleDatabase && multidb_dispatch_allowed(*srv_, *c))))
                c->set_flip_backpressure(false);
            // Under epoll the second half of this guard is vacuous and would be actively
            // harmful: recv_armed_ means "an edge is owed", not "the kernel holds a pointer into
            // this buffer" (nothing ever does under this engine), so testing it would make the
            // steady state -- armed and quiet -- the one state in which the append-only read
            // buffer never resets, and a long-lived connection would grow to the soft cap and
            // stall there. Quiescence alone is the real precondition, and it still holds.
            // An armed multishot recv (recv_multishot.inc) receives into provided buffers,
            // never into rbuf, so it does not pin the read buffer either.
            if (c->rob().quiesced() &&
                (kEp || !conn.recv_armed() || (__builtin_expect(msr_on_, false) && conn.msr_armed())))
                conn.reset_rbuf_at_quiescence();
            // Multishot bytes parked while the read buffer was full: deliver what fits now, before
            // the re-parse below, so they are parsed in the pass that freed the room.
            if constexpr (!kEp)
                if (__builtin_expect(msr_on_, false) && conn.msr_held() && !c->closing())
                    msr_deliver_visit(c);
            // Fill from the socket BEFORE the re-parse below, so bytes that arrived while the ROB
            // window was full are parsed in the same pass that freed the slots.
            if constexpr (kEp) {
                // A closing epoll connection owes no readiness edge. Clear recv_armed_ here because
                // there is no receive CQE to clear it; leaving it set prevents safe_to_release forever.
                // CLIENT KILL on itself uses mark_closing() to send its reply before teardown, so it
                // also needs this cleanup even when close_client() has not initiated the close.
                // io_uring needs no clear: arm_recv refuses closing clients, and the outstanding
                // receive CQE clears the flag. Cover: tests/climon.py "KILL self close-after-reply".
                if (c->closing()) c->set_recv_armed(false);
                if (!c->closing()) {
                    if constexpr (HasTls) {
                        if (tls)
                            /* TOMO_TOOL_BIND r7_arm_tls_recv */r7_arm_tls_recv<kEp, Fused>(c);
                        else
                            arm_recv<kEp>(c);
                    } else {
                        arm_recv<kEp>(c);
                    }
                    if constexpr (HasTls)
                        if (tls) {
                            (void)r7_drive_tls<kEp, Fused>(c);
                            tls = tls_engine(c);
                        }
                    if (wb_.take_send_failure()) epoll_request_close(c);
                }
            }

            // Re-parse the buffered remainder. parse_and_dispatch stops when the ROB window fills
            // and is otherwise only driven by recv completions, so a client that sent a whole
            // pipeline in ONE write would get `window` replies and then hang. Retiring frees slots,
            // which is what makes the rest parseable.
            if (!c->closing() && conn.rpos() < conn.rlen() && !c->scatter_barrier() &&
                !c->parse_backpressure()) {
                // CLIENT PAUSE leaves the parsed frame at rpos. Count progress only when the cursor
                // moves while paused, so a held frame does not spin until its deadline. Select the
                // parser using c->is_tls(): that transport property survives a kTLS handoff even when
                // the userspace TLS slot is no longer the active engine.
                if (__builtin_expect(climon_pause_armed(), false)) {
                    const uint32_t rpos_before = conn.rpos();
                    if constexpr (HasTls) {
                        if (c->is_tls())
                            dispatch_result = r7_parse_entry< true,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        else
                            dispatch_result = r7_parse_entry< false,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    } else {
                        dispatch_result = r7_parse_entry< false,
                        Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    }
                    if (conn.rpos() != rpos_before) work++;
                } else {
                    if constexpr (HasTls) {
                        if (c->is_tls())
                            dispatch_result = r7_parse_entry< true,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        else
                            dispatch_result = r7_parse_entry< false,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    } else {
                        dispatch_result = r7_parse_entry< false,
                        Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    }
                    if (__builtin_expect(dispatch_result != DispatchResult::NeedInput, true))
                        work++;
                }
            }

            if constexpr (!kEp) {
                if constexpr (HasTls) {
                    if (tls && tls->memory_bio())
                        r7_arm_tls_recv<kEp, Fused>(c);
                    else if (!tls)
                        arm_recv<kEp>(c);
                } else {
                    arm_recv<kEp>(c);
                }
            }

            // Progress marker: a full window with unparsed bytes (or an unarmed recv) means this
            // conn must stay active so later passes retry once retiring frees slots. We are our own
            // sender, so no poke protocol is needed -- the flush_ready pass IS the retry.
            const bool stuck = (conn.rpos() < conn.rlen() && c->rob().full()) ||
                               (!conn.recv_armed() && !c->closing());

            // NeedInput parks only the read side: the partial bytes stay buffered and a recv is
            // already armed. Unresolved local reads never hold parsing; conflicts reroute them.
            const bool more_input =
                conn.rpos() < conn.rlen() && dispatch_result != DispatchResult::NeedInput;
            const bool tls_output = tls && (tls->output_pending() || c->send_inflight());
            receive_work_pending_ |= more_input && !c->closing() && !c->rob().full() &&
                !c->scatter_barrier() && !c->parse_backpressure() &&
                !climon_pause_armed() && !flip_dispatch_paused();
            const bool done = c->rob().quiesced() && !more_input && !stuck && !c->serve_pending() &&
                              c->nothing_to_write() && !tls_output;
            // Completion/input/output notifications restore active membership.
            // A full ROB's buffered suffix cannot run until a completion; an
            // armed quiet receive likewise needs no parser visit each pass.
            // A blocked/barrier continuation can refuse its first resume (for
            // example, full task lanes). It still owes an IO retry even when
            // no additional owner notification will arrive.
            const bool dormant_idle = c->wb_dormant() && !c->closing() && !tls_output &&
                c->nothing_to_write() && (conn.recv_armed() || c->rob().full()) &&
                (!more_input || c->rob().full()) && !c->parse_backpressure() &&
                !c->blocked() && !c->scatter_barrier();
            // A close reached from inside the body (drive_tls, and under epoll the read/send
            // paths) may already have removed this client from the set and swapped an unvisited
            // one into its slot. Re-check identity before deciding, and do not advance past a slot
            // whose occupant changed -- the loop bound shrinks with every removal, so this
            // terminates.
            const bool still_here = idx < active_.size() && active_.at(idx) == c;
            scan.charged(idx, charged_before, still_here);
            if (!still_here) {
                scan.erased(idx, active_.size());
                continue;
            }
            if ((done || dormant_idle) && !c->closing()) {
                c->set_in_active(false);
                active_.erase_at(idx);
                scan.erased(idx, active_.size());
            } else if (c->closing() && !tls_output && closing_client_ready(c)) {
                // Both teardown fences need other workers to finish their current passes.
                // Defer in place: close_client's erase+reinsert retry would revisit this client
                // forever while this pass holds its own DatabaseWorkScope/ClientWorkScope,
                // so two closing IOs could each prevent the other's captured epoch from ending.
                if (!pubsub_disconnect_ready(c) || !client_executor_quiesced(c)) {
                    note_close_fence_wait(c);
                    idx++;
                } else {
                    c->set_in_active(false);
                    active_.erase_at(idx);
                    scan.erased(idx, active_.size());
                    close_client(c);
                }
            } else {
                if (c->closing() && !tls_output) note_close_fence_wait(c);
                idx++;
            }
        }
        return work;
    }

template <bool HasTls, bool kEp, bool Fused, bool HasUnix,
              bool SweepPass>
    uint32_t  IoLoop::r7_flush_ready() {
    TOMO_R7_PATH();
        script_busy_replay_ends();
        uint32_t work = 0;
        receive_work_pending_ = false;
        backstop_pass_ = (++flush_tick_ >= kFlushBackstopEvery);
        if (backstop_pass_) flush_tick_ = 0;

        // Phase 1: rearm and parse active connections before serving their replies.
        // Receive arming precedes send work so reply backlogs do not leave drained sockets
        // without a receive. Indexed traversal tolerates close/retry mutations of active_.
        if (kEp || !pass_requests_local || !pass_requests_local->rotating) {
            for (size_t idx = 0; idx < active_.size();) {
                Client* c = active_.at(idx);
                Client& conn = *c;
                DispatchResult dispatch_result = DispatchResult::Progress;
                TlsConn* tls = nullptr;
                if constexpr (HasTls) tls = tls_engine(c);
                if (backstop_pass_ && !c->serve_pending()) enqueue_serve(c);

                if constexpr (HasTls) {
                    if (tls) {
                        // BIO_nwrite0 pins the input-ring frontier until the recv CQE commits it.
                        // SSL_write and opposite-direction BIO reads are proven safe while pinned,
                        // but SSL_read/SSL_accept consume the same direction and can move that
                        // frontier. Only the recv completion may drive inbound TLS while armed.
                        if (!c->closing() && !c->recv_armed())
                            (void)r7_drive_tls<kEp, Fused>(c);
                        else if (tls->userspace()) {
                            // A synchronous transport (socket-userspace SSL_write, epoll memory BIO)
                            // sends one plaintext unit per call and completes no CQE. Progress is work,
                            // or the loop parks with units left until the idle timeout.
                            if (wb_.pump_tls<kEp>(*c, *tls)) work++;
                            if (tls->socket_userspace() && tls->has_pinned_plain())
                                arm_tls_socket_poll<kEp>(c, tls->wanted());
                        }
                        // A successful fd handshake can switch transport under r7_drive_tls().
                        tls = tls_engine(c);
                        if constexpr (kEp)
                            if (wb_.take_send_failure()) epoll_request_close(c);
                    }
                }

                // Reset only when the ROB is quiescent AND no recv is outstanding — see conn.h. Then
                // re-arm, in that order.
                if (c->scatter_barrier()) {
                    broad_release_busy_escape(*c);
                    if (c->blocked() && blocking_resume_move(*srv_, *self_, ring_, *c, scatter_pool_)) {
                        enqueue_serve(c);
                        work++;
                    }
                    // TEST HOOK (DEBUG BARRIER-HOLD) release, BEFORE the quiescence backstop so a
                    // cleared latch and the backstop can both land in the same pass. Guarded on the
                    // connection's own bit first, so production pays one byte test inside an arm that
                    // already only runs when a barrier is set -- the server-wide load never happens.
                    if (__builtin_expect(c->barrier_held_by(BarrierOwner::Debug), false) &&
                        !srv_->debug_barrier_hold_armed())
                        c->barrier_release(BarrierOwner::Debug);
                    // With nothing in flight every production owner has completed by definition, so
                    // this releases all of them at once. It is the backstop for the four owners
                    // (WAIT, EXEC, pub/sub, CLIENT fan-out) that have no owner-scoped release site.
                    if (c->rob().quiesced()) c->barrier_release_quiesced();
                }
                if (c->atomic_backpressure())
                    script_window_resume(*srv_, scatter_pool_, self_->id(), *c);
                // Success, pre-commit rollback, and synchronous validation refusal all end by publishing
                // Idle. The flag travels with a migrated Client, so this runs on whichever IO owns it
                // after the FLIP and retries the still-unconsumed frame in the re-parse below.
                if (c->flip_backpressure() &&
                    (!flip_dispatch_paused() ||
                     (!kSingleDatabase && multidb_dispatch_allowed(*srv_, *c))))
                    c->set_flip_backpressure(false);
                // Under epoll the second half of this guard is vacuous and would be actively
                // harmful: recv_armed_ means "an edge is owed", not "the kernel holds a pointer into
                // this buffer" (nothing ever does under this engine), so testing it would make the
                // steady state -- armed and quiet -- the one state in which the append-only read
                // buffer never resets, and a long-lived connection would grow to the soft cap and
                // stall there. Quiescence alone is the real precondition, and it still holds.
                // An armed multishot recv (recv_multishot.inc) receives into provided buffers,
                // never into rbuf, so it does not pin the read buffer either.
                if (c->rob().quiesced() &&
                    (kEp || !conn.recv_armed() || (__builtin_expect(msr_on_, false) && conn.msr_armed())))
                    conn.reset_rbuf_at_quiescence();
                // Multishot bytes parked while the read buffer was full: deliver what fits now, before
                // the re-parse below, so they are parsed in the pass that freed the room.
                if constexpr (!kEp)
                    if (__builtin_expect(msr_on_, false) && conn.msr_held() && !c->closing())
                        msr_deliver_visit(c);
                // Fill from the socket BEFORE the re-parse below, so bytes that arrived while the ROB
                // window was full are parsed in the same pass that freed the slots.
                if constexpr (kEp) {
                    // A closing epoll connection owes no readiness edge. Clear recv_armed_ here because
                    // there is no receive CQE to clear it; leaving it set prevents safe_to_release forever.
                    // CLIENT KILL on itself uses mark_closing() to send its reply before teardown, so it
                    // also needs this cleanup even when close_client() has not initiated the close.
                    // io_uring needs no clear: arm_recv refuses closing clients, and the outstanding
                    // receive CQE clears the flag. Cover: tests/climon.py "KILL self close-after-reply".
                    if (c->closing()) c->set_recv_armed(false);
                    if (!c->closing()) {
                        if constexpr (HasTls) {
                            if (tls)
                                r7_arm_tls_recv<kEp, Fused>(c);
                            else
                                arm_recv<kEp>(c);
                        } else {
                            arm_recv<kEp>(c);
                        }
                        if constexpr (HasTls)
                            if (tls) {
                                (void)r7_drive_tls<kEp, Fused>(c);
                                tls = tls_engine(c);
                            }
                        if (wb_.take_send_failure()) epoll_request_close(c);
                    }
                }

                // Re-parse the buffered remainder. parse_and_dispatch stops when the ROB window fills
                // and is otherwise only driven by recv completions, so a client that sent a whole
                // pipeline in ONE write would get `window` replies and then hang. Retiring frees slots,
                // which is what makes the rest parseable.
                if (!c->closing() && conn.rpos() < conn.rlen() && !c->scatter_barrier() &&
                    !c->parse_backpressure()) {
                    // CLIENT PAUSE leaves the parsed frame at rpos. Count progress only when the cursor
                    // moves while paused, so a held frame does not spin until its deadline. Select the
                    // parser using c->is_tls(): that transport property survives a kTLS handoff even when
                    // the userspace TLS slot is no longer the active engine.
                    if (__builtin_expect(climon_pause_armed(), false)) {
                        const uint32_t rpos_before = conn.rpos();
                        if constexpr (HasTls) {
                            if (c->is_tls())
                                dispatch_result = r7_parse_entry< true,
                                Fused ? kGenthreadIfidBatchOps : 0 > (c);
                            else
                                dispatch_result = r7_parse_entry< false,
                                Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        } else {
                            dispatch_result = r7_parse_entry< false,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        }
                        if (conn.rpos() != rpos_before) work++;
                    } else {
                        if constexpr (HasTls) {
                            if (c->is_tls())
                                dispatch_result = r7_parse_entry< true,
                                Fused ? kGenthreadIfidBatchOps : 0 > (c);
                            else
                                dispatch_result = r7_parse_entry< false,
                                Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        } else {
                            dispatch_result = r7_parse_entry< false,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        }
                        if (__builtin_expect(dispatch_result != DispatchResult::NeedInput, true))
                            work++;
                    }
                }

                if constexpr (!kEp) {
                    if constexpr (HasTls) {
                        if (tls && tls->memory_bio())
                            r7_arm_tls_recv<kEp, Fused>(c);
                        else if (!tls)
                            arm_recv<kEp>(c);
                    } else {
                        arm_recv<kEp>(c);
                    }
                }

                // Progress marker: a full window with unparsed bytes (or an unarmed recv) means this
                // conn must stay active so later passes retry once retiring frees slots. We are our own
                // sender, so no poke protocol is needed -- the flush_ready pass IS the retry.
                const bool stuck = (conn.rpos() < conn.rlen() && c->rob().full()) ||
                                   (!conn.recv_armed() && !c->closing());

                // NeedInput parks only the read side: the partial bytes stay buffered and a recv is
                // already armed. Unresolved local reads never hold parsing; conflicts reroute them.
                const bool more_input =
                    conn.rpos() < conn.rlen() && dispatch_result != DispatchResult::NeedInput;
                const bool tls_output = tls && (tls->output_pending() || c->send_inflight());
                receive_work_pending_ |= more_input && !c->closing() && !c->rob().full() &&
                    !c->scatter_barrier() && !c->parse_backpressure() &&
                    !climon_pause_armed() && !flip_dispatch_paused();
                const bool done = c->rob().quiesced() && !more_input && !stuck && !c->serve_pending() &&
                                  c->nothing_to_write() && !tls_output;
                // Completion/input/output notifications restore active membership.
                // A full ROB's buffered suffix cannot run until a completion; an
                // armed quiet receive likewise needs no parser visit each pass.
                // A blocked/barrier continuation can refuse its first resume (for
                // example, full task lanes). It still owes an IO retry even when
                // no additional owner notification will arrive.
                const bool dormant_idle = c->wb_dormant() && !c->closing() && !tls_output &&
                    c->nothing_to_write() && (conn.recv_armed() || c->rob().full()) &&
                    (!more_input || c->rob().full()) && !c->parse_backpressure() &&
                    !c->blocked() && !c->scatter_barrier();
                // A close reached from inside the body (drive_tls, and under epoll the read/send
                // paths) may already have removed this client from the set and swapped an unvisited
                // one into its slot. Re-check identity before deciding, and do not advance past a slot
                // whose occupant changed -- the loop bound shrinks with every removal, so this
                // terminates.
                if (idx >= active_.size() || active_.at(idx) != c) continue;
                if ((done || dormant_idle) && !c->closing()) {
                    c->set_in_active(false);
                    active_.erase_at(idx);
                } else if (c->closing() && !tls_output && closing_client_ready(c)) {
                    // Both teardown fences need other workers to finish their current passes.
                    // Defer in place: close_client's erase+reinsert retry would revisit this client
                    // forever while this pass holds its own DatabaseWorkScope/ClientWorkScope,
                    // so two closing IOs could each prevent the other's captured epoch from ending.
                    if (!pubsub_disconnect_ready(c) || !client_executor_quiesced(c)) {
                        note_close_fence_wait(c);
                        idx++;
                    } else {
                        c->set_in_active(false);
                        active_.erase_at(idx);
                        close_client(c);
                    }
                } else {
                    if (c->closing() && !tls_output) note_close_fence_wait(c);
                    idx++;
                }
            }
        } else {
            if constexpr (!kEp) work += r7_visit_active_rotating<HasTls, kEp, Fused>();
        }
        // Phase 2: process deferred closes outside the active-set traversal.
        // The epoll engine's deferred closes. A synchronous recv/send discovers a dead peer several
        // frames inside the walk above; closing it THERE would mutate the set under the walk, so
        // the sites queue instead and the teardown happens here, between phases, where nothing is
        // iterating. Duplicates are harmless -- close_client is idempotent on an already-dead
        // client and simply retries one whose quiescence fence has not opened yet.
        if constexpr (kEp) {
            while (!epoll_closes_.empty()) {
                Client* victim = epoll_closes_.back();
                epoll_closes_.pop_back();
                epoll_close_now(victim);
            }
        }

        // Phase 3: run one fused executor pass and collect its completions: the owner batch
        // in 1s.
        // The fused loop rotates whole streams: finish the bounded IFID phase above, execute one
        // batch, collect its local self-lane completions, then enter the write-back phase.
        if constexpr (Fused) {
            work += SweepPass ? fused_executor_->r7_fused_baseline_sweep()
                              : fused_executor_->r7_fused_baseline_pass();
            work += collect_retire_work<HasUnix, kEp>(SweepPass);
        }

        // Phase 4: flush pub/sub fanout before any subscriber serving.
        // PUB/SUB PASS BOUNDARY -- between parsing and serving, on purpose. Everything this pass
        // parsed is resolved and appended to its subscribers' buffers HERE, so the serving phase
        // (Phase 5, wb_rule::Phase2::serve) sends one coalesced write per subscriber instead of
        // one per message. Off/unarmed servers pay one
        // predicted branch on a bool; all the machinery is out-of-line and cold.
        if (__builtin_expect(pubsub_pass_pending_, false)) work += pubsub_pass_flush();

        // Phase 5: honor the AOF reply fence, then serve the captured FIFO once.
        if (wblat::local) wb_group_poll();
        if (!pending_serve_.empty()) {
            AofManager& aof = srv_->aof();
            if (__builtin_expect(aof.configured(), false)) {
                if (!aof_gate_target_) aof_gate_target_ = aof.posted_sequence();
                if (!aof.reply_gate_ready(aof_gate_target_)) {
                    aof.register_send_gate_wait(self_->id());
                    return work;
                }
            }
            aof_gate_target_ = 0;
        } else {
            aof_gate_target_ = 0;
        }
        if (__builtin_expect(strict_order_, false))
            return work + strict_serve<HasTls, kEp, Fused, true>();
        return work + wb_rule::HeldPhase2::serve<HasTls, kEp, IoLoop, Fused>(*this);
    }

template <bool kEp, bool Fused>
    void  IoLoop::/* TOMO_TOOL_BIND r7_admit_fd */r7_admit_fd(int fd, UrKind kind) {
    TOMO_R7_PATH();
        if (accepts_paused()) {
            fliplisten_retain(fd, kind);
            return;
        }
        /* TOMO_TOOL_BIND r7_admit_retained_fd */r7_admit_retained_fd<kEp, Fused>(fd, kind);
    }

template <bool kEp, bool Fused>
    __attribute__((always_inline)) void  IoLoop::r7_admit_retained_fd(
        int fd, UrKind kind, const NapiIncoming* retained) {
    TOMO_R7_PATH();
        const bool unix_socket = kind == UrKind::UnixAccept;
        const bool tls_socket = kind == UrKind::TlsAccept;
        NapiAccept placement(fd, self_->id(), !unix_socket, retained);
        self_->sig().accepts++;
        if (tls_socket)
            self_->sig().tls_accepts++;
        else
            self_->sig().plain_accepts++;
        // Redis admits exactly maxclients. IO threads accept concurrently, so the slot is
        // reserved before any other admission work and every later refusal releases it.
        if (!srv_->client_reserve()) {
            static constexpr char kErr[] = "-ERR max number of clients reached\r\n";
            if (!tls_socket) {
                const ssize_t sent =
                    ::send(fd, kErr, sizeof(kErr) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (sent > 0)
                    self_->sig().net_output_bytes.store(
                        self_->sig().net_output_bytes.load(std::memory_order_relaxed) +
                            static_cast<uint64_t>(sent),
                        std::memory_order_relaxed);
            }
            ::close(fd);
            srv_->note_rejected_conn();
            return;
        }
        if (__builtin_expect(srv_->protected_mode() && !srv_->requirepass_enabled() &&
                                 !peer_is_local(fd, unix_socket),
                             false)) {
            static constexpr char kDenied[] =
                "-DENIED Redis is running in protected mode because protected mode is enabled and no password is set for the default user. In this mode connections are only accepted from the loopback interface. If you want to connect from external computers to Redis you may adopt one of the following solutions: 1) Just disable protected mode sending the command 'CONFIG SET protected-mode no' from the loopback interface by connecting to Redis from the same host the server is running, however MAKE SURE Redis is not publicly accessible from internet if you do so. Use CONFIG REWRITE to make this change permanent. 2) Alternatively you can just disable the protected mode by editing the Redis configuration file, and setting the protected mode option to 'no', and then restarting the server. 3) If you started the server manually just for testing, restart it with the '--protected-mode no' option. 4) Set up an authentication password for the default user. NOTE: You only need to do one of the above things in order for the server to start accepting connections from the outside.\r\n";
            if (!tls_socket) {
                const ssize_t sent =
                    ::send(fd, kDenied, sizeof(kDenied) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (sent > 0)
                    self_->sig().net_output_bytes.store(
                        self_->sig().net_output_bytes.load(std::memory_order_relaxed) +
                            static_cast<uint64_t>(sent),
                        std::memory_order_relaxed);
            }
            ::close(fd);
            srv_->note_rejected_connection();
            srv_->client_reserve_cancel();
            return;
        }
        auto* c = new (std::nothrow) Client(fd);
        if (!c) {
            ::close(fd);
            self_->sig().accept_err++;
            srv_->client_reserve_cancel();
            return;
        }
        // Read-local sidecars are allocated on the first write after a local read arms the
        // connection, by its IO owner. Idle and pure-read clients need no write-ring allocation.
        // Allocation failure there uses the unarmed contract without rejecting this connection.
        if (tls_socket && !attach_tls(c)) {
            delete c;
            ::close(fd);
            self_->sig().accept_err++;
            srv_->client_reserve_cancel();
            return;
        }
        c->set_authenticated(!srv_->requirepass_enabled());
        c->set_acl_user_idx(kAclDefaultUser);
        c->set_id(srv_->next_client_id().fetch_add(1, std::memory_order_relaxed));
        if (__builtin_expect(accept_balance_ != 0, false) && !tls_socket &&
            (unix_socket || !srv_->cfg().net_incoming_cpu)) {
            const uint32_t target = accept_balance_target();
            placement.owner(target);
            c->set_ifid_thread(target);
            if (target == self_->id())
                /* TOMO_TOOL_BIND r7_adopt_client */r7_adopt_client<kEp, Fused>(c, unix_socket);
            else if (!srv_->thread(target).post_client(self_->id(), c, ring_, self_->sig()))
                pending_handoffs_.push_back(c);
        } else if (unix_socket) {
            const auto& ios = srv_->placement().ifid_threads();
            const uint32_t target = ios[unix_rr_++ % ios.size()];
            c->set_ifid_thread(target);
            if (target == self_->id())
                r7_adopt_client<kEp, Fused>(c, true);
            else if (!srv_->thread(target).post_client(self_->id(), c, ring_, self_->sig()))
                pending_handoffs_.push_back(c);
        } else {
            c->set_ifid_thread(self_->id());
            r7_adopt_client<kEp, Fused>(c, false, tls_socket);
        }
    }

template <bool kEp, bool Fused>
    void  IoLoop::r7_adopt_client(Client* c, bool unix_socket,
                                                        bool tls_socket) {
    TOMO_R7_PATH();
        // ARMED ONCE FOR THIS OWNERSHIP TENURE. Both directions are edge triggered. Normal teardown
        // still lets ::close() deregister; migration alone pre-registers destination + rollback
        // interests and removes the old tenure's original registration around the owner edge.
        // Registration belongs here rather than at accept because an AF_UNIX connection can be
        // accepted by one IO thread and owned by another.
        if constexpr (kEp) {
            if (!set_nonblocking(c->fd()) ||
                !ep_.add(c->fd(), EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET,
                         ur_tag(UrKind::Recv, c))) {
                std::fprintf(stderr, "epoll registration failed for client fd %d\n", c->fd());
                self_->sig().accept_err++;
                self_->add_client(c);
                c->set_wb_slot(self_->assign_wb_slot(c));
                wb_group_attach(*c);
                close_client(c);
                return;
            }
        }
        if (!unix_socket) {
            int one = 1;
            setsockopt(c->fd(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            const uint32_t interval = srv_->tcp_keepalive();
            if (interval) {
                setsockopt(c->fd(), SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
                const int idle = static_cast<int>(interval);
                const int intvl = std::max(1, idle / 3);
                const int count = 3;
                setsockopt(c->fd(), IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
                setsockopt(c->fd(), IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
                setsockopt(c->fd(), IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
            }
        }
        c->set_last_interaction_s(cached_now_s_ ? cached_now_s_
                                                : static_cast<uint32_t>(now_ns() / 1000000000ull));
        c->set_ifid_thread(self_->id());
        // The armed lane's cold counters belong to whichever thread owns the connection; this is
        // the one place ownership is taken (accept, AF_UNIX handoff, and migration rollback all
        // arrive here), and the migration edge re-points it for the destination.
        c->rob().set_read_local_arm_stats(self_->read_local_arm_stats_or_null());
        // The ready-mask slot is assigned immediately: WE are the sender, for life.
        c->set_wb_slot(self_->assign_wb_slot(c));
        wb_group_attach(*c);
        self_->add_client(c);
        const std::string addr = socket_address(c->fd(), unix_socket, true);
        const std::string laddr = socket_address(c->fd(), unix_socket, false);
        const uint64_t accepted_ms = cached_now_ms_ ? cached_now_ms_ : now_ns() / 1000000ull;
        command_client_connected(c, addr.c_str(), laddr.c_str(), unix_socket, accepted_ms);
        climon_track_client(c);
        if (tls_socket) {
            TlsConn* tls = tls_slot_conn(c);
            if (tls && tls->fd_handshake()) {
                (void)r7_drive_tls<kEp, Fused>(c);
                if (!c->closing() && tls->ktls())
                    arm_recv<kEp>(c);
                else if (!c->closing() && tls->memory_userspace())
                    r7_arm_tls_recv<kEp, Fused>(c);
            } else {
                r7_arm_tls_recv<kEp, Fused>(c);
            }
        } else {
            // Multishot receive: plain TCP only; TLS and AF_UNIX keep single-shot recv.
            if (__builtin_expect(msr_on_, false) && !unix_socket) c->msr_set(Client::kMsrEligible);
            arm_recv<kEp>(c);
        }
        // Keep the client reachable after SQE starvation: the active-set read phase retries
        // receive arming until it succeeds. An accepted client with no receive and no active-set
        // entry has no future event that can make it progress.
        mark_active(c);
    }

template <bool kEp, bool Fused>
    void  IoLoop::r7_arm_tls_recv(Client* c) {
    TOMO_R7_PATH();
        ScriptBusyTransportGuard busy_failure{*this, c};
        if (__builtin_expect(script_busy_active_, false) &&
            (!script_busy_eligible(c) || c->rob().full())) return;
        if (c->recv_armed() || c->closing()) return;
        TlsConn* tls = tls_engine(c);
        if (!tls || tls->input_ended || !tls->memory_bio()) return;
        // Any engine output is submitted before another socket read. This is the memory-BIO
        // flush-before-read rule that prevents WANT_READ from hiding a required write.
        if (tls->output_pending()) {
            (void)wb_.pump_tls<kEp, false>(*c, *tls);
            if (tls->output_pending()) return;
        }
        // Ciphertext or decrypted plaintext already inside the engine must be drained before a
        // new zero-copy BIO reservation is pinned. Otherwise a ROB-full pipeline can arm an empty
        // socket recv while its next complete command is already waiting in OpenSSL, deadlocking
        // a request/response client until it happens to send unrelated bytes.
        if (tls->input_pending()) return;
        char* dst = nullptr;
        const int avail = tls->reserve_input(dst, kRbufInitial);
        if (avail <= 0) return;
        if constexpr (kEp) {
            const ssize_t n = ::recv(c->fd(), dst, static_cast<size_t>(avail), MSG_DONTWAIT);
            if (n > 0) {
                self_->sig().epoll_recvs++;
                /* TOMO_TOOL_BIND r7_on_tls_recv */r7_on_tls_recv<kEp, Fused>(c, static_cast<int>(n));
                return;
            }
            tls->abandon_input();
            if (n == 0) {
                if (!tls->handshaking()) receive_tls_end(c);
                else epoll_request_close(c);
                return;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                c->set_recv_armed(true);
                return;
            }
            epoll_request_close(c);
            return;
        } else {
            io_uring_sqe* s = ring_.sqe();
            if (!s) {
                tls->abandon_input();
                self_->sig().sqe_starved++;
                receive_work_pending_ = true;
                return;
            }
            io_uring_prep_recv(s, c->fd(), dst, static_cast<unsigned>(avail), 0);
            s->user_data = ur_tag(UrKind::TlsRecv, c);
            c->set_recv_armed(true);
        }
    }

template <bool kEp, bool Fused>
    bool  IoLoop::r7_drive_tls(Client* c) {
    TOMO_R7_PATH();
        ScriptBusyTransportGuard busy_failure{*this, c};
        TlsConn* tls = tls_slot_conn(c);
        if (!tls) return false;
        if (tls->input_ended) return true;
        if (tls->ktls()) return true;

        if (tls->handshaking() && tls->fd_handshake()) {
            const TlsOp result = tls->handshake();
            if (result == TlsOp::WantRead || result == TlsOp::WantWrite) {
                if (result == TlsOp::WantRead)
                    self_->sig().tls_want_read++;
                else
                    self_->sig().tls_want_write++;
                arm_tls_socket_poll<kEp>(c, result);
                return true;
            }
            if (result == TlsOp::Progress) {
                self_->sig().tls_handshakes_completed++;
                if (tls->ktls())
                    self_->sig().tls_ktls_active++;
                else
                    self_->sig().tls_ktls_fallback++;
            } else {
                self_->sig().tls_handshakes_failed++;
                if (!tls->last_error().empty())
                    std::fprintf(stderr, "TLS client %llu: %s\n",
                                 static_cast<unsigned long long>(c->id()),
                                 tls->last_error().c_str());
                close_client(c);
                return false;
            }
            if (tls->ktls()) return true;
        }

        if (tls->socket_userspace() && tls->has_pinned_plain()) {
            (void)wb_.pump_tls<kEp, false>(*c, *tls);
            if (tls->has_pinned_plain()) {
                arm_tls_socket_poll<kEp>(c, tls->wanted());
                return true;
            }
        }

        if (tls->output_pending() || c->send_inflight()) {
            (void)wb_.pump_tls<kEp, false>(*c, *tls);
            return !tls->failed();
        }

        if (tls->handshaking()) {
            const TlsOp result = tls->handshake();
            if (result == TlsOp::WantRead)
                self_->sig().tls_want_read++;
            else if (result == TlsOp::WantWrite)
                self_->sig().tls_want_write++;
            else if (result == TlsOp::Progress) {
                self_->sig().tls_handshakes_completed++;
                self_->sig().tls_ktls_fallback++;
            }
            (void)wb_.pump_tls<kEp, false>(*c,
                                           *tls);  // alerts and handshake flights are flushed first
            if (result == TlsOp::Error || result == TlsOp::GracefulEof) {
                self_->sig().tls_handshakes_failed++;
                if (!tls->last_error().empty())
                    std::fprintf(stderr, "TLS client %llu: %s\n",
                                 static_cast<unsigned long long>(c->id()),
                                 tls->last_error().c_str());
                close_client(c, tls->output_pending() || c->send_inflight());
                return false;
            }
            if (!tls->connected() || tls->output_pending() || c->send_inflight()) return true;
        }

        [[maybe_unused]] bool decrypted = false;
        while (tls->connected()) {
            size_t avail = 0;
            bool may_grow = c->rob().quiesced();
            char* dst = c->read_space(kRbufInitial, avail, may_grow, proto_max_bulk_len_,
                                      query_buffer_limit(*c), queued_query_bytes(*c));
            if (!dst) break;
            const TlsIoResult result = tls->read_plain(dst, avail);
            if (result.op == TlsOp::Progress) {
                // Only decrypted bytes enter the RESP buffer. Ciphertext counts are committed to
                // the BIO in on_tls_recv and can never reach this cursor.
                c->commit_read(result.bytes);
                self_->sig().net_input_bytes.store(
                    self_->sig().net_input_bytes.load(std::memory_order_relaxed) + result.bytes,
                    std::memory_order_relaxed);
                c->set_last_interaction_s(cached_now_s_);
                if (query_buffer_exceeded(*c)) {
                    close_client(c);
                    return false;
                }
                self_->sig().tls_plaintext_input_bytes += result.bytes;
                decrypted = true;
                if (tls->output_pending()) {
                    (void)wb_.pump_tls<kEp, false>(*c, *tls);
                    break;
                }
                continue;
            }
            if (result.op == TlsOp::WantRead) {
                self_->sig().tls_want_read++;
                if (tls->socket_userspace()) arm_tls_socket_poll<kEp>(c, result.op);
            } else if (result.op == TlsOp::WantWrite) {
                self_->sig().tls_want_write++;
                if (tls->socket_userspace())
                    arm_tls_socket_poll<kEp>(c, result.op);
                else
                    (void)wb_.pump_tls<kEp, false>(*c, *tls);
            } else {
                // Do not send close_notify before accepted application work has drained.
                receive_tls_end(c);
            }
            break;
        }
        {
            if (decrypted || c->rpos() < c->rlen())
                r7_parse_entry<true, Fused ? kGenthreadIfidBatchOps : 0>(c);
        }
        return !tls->failed();
    }

template <bool kEp, bool Fused>
    uint32_t  IoLoop::/* TOMO_TOOL_BIND r7_epoll_accept */r7_epoll_accept(UrKind kind) {
    TOMO_R7_PATH();
        if (accepts_paused()) return 0;
        const int listener = kind == UrKind::UnixAccept  ? unix_listen_fd_
                             : kind == UrKind::TlsAccept ? tls_listen_fd_
                                                         : listen_fd_;
        if (listener < 0) return 0;
        uint32_t taken = 0;
        for (;;) {
            const int fd = ::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) {
                if (errno == EINTR) continue;
                if (errno == EMFILE || errno == ENFILE) {
                    self_->sig().accept_err++;
                    backoff_accept(kind);
                    return taken;
                }
                if (errno != EAGAIN && errno != EWOULDBLOCK) self_->sig().accept_err++;
                return taken;
            }
            taken++;
            r7_admit_fd<kEp, Fused>(fd, kind);
            if (__builtin_expect(script_busy_active_, false) && taken >= kRobWindow) return taken;
        }
    }

template <bool HasUnix, bool HasTls, bool Fused>
    uint32_t  IoLoop::r7_epoll_pass(int timeout_ms) {
    TOMO_R7_PATH();
        std::vector<epoll_event> deferred;
        deferred.swap(script_busy_epoll_);
        const int n = ep_.wait(deferred.empty() ? timeout_ms : 0);
        if (n <= 0 && deferred.empty()) return 0;
        self_->sig().epoll_events += static_cast<uint64_t>(n);
        uint32_t work = 0;
        for (size_t i = 0; i < size_t(n) + deferred.size(); i++) {
            const epoll_event& ev = i < deferred.size() ? deferred[i] : ep_.event(i - deferred.size());
            switch (ur_kind(ev.data.u64)) {
                case UrKind::Accept:
                    work += r7_epoll_accept<true, Fused>(UrKind::Accept);
                    break;
                case UrKind::TlsAccept:
                    if constexpr (HasTls) work += r7_epoll_accept<true, Fused>(UrKind::TlsAccept);
                    break;
                case UrKind::UnixAccept:
                    if constexpr (HasUnix) work += r7_epoll_accept<true, Fused>(UrKind::UnixAccept);
                    break;
                case UrKind::Wake:
                    // Drain the level-triggered doorbell so it cannot report the same edge every pass.
                    // Count the wake as work: a producer posts its mailbox payload before ringing, but
                    // this pass drains the mailbox before reaching epoll. A payload arriving between
                    // those drains still needs another pass even after this bell is consumed. Otherwise
                    // the loop could park until the bounded timeout with a queued, already-rung payload.
                    ring_.drain_wake_fd();
                    self_->sig().wakes_recv++;
                    work++;
                    break;
                case UrKind::DatabaseWake:
                    srv_->databases().consume_wake(self_->id(), ring_);
                    work++;
                    break;
                case UrKind::Shutdown:
                    signal_shutdown_wake();
                    work++;
                    break;
                case UrKind::Recv: {
                    Client* c = ur_ptr<Client>(ev.data.u64);
                    // During FLIP preflight the fd may already be registered here while source
                    // ownership is still live. Do not touch even a flag until the owner edge.
                    if (!c || c->ifid_thread() != self_->id() || c->dead() ||
                        c->wb_slot() == Client::kWbMigrationInstalling || find_client_migration(c))
                        break;
                    // EPOLLERR/EPOLLHUP are folded into the read side on purpose: the recv that
                    // follows returns 0 or the real errno, and close_client is then reached through
                    // the one path that already knows how to tear a connection down.
                    if ((ev.events & EPOLLRDHUP) && (!c->is_tls() || !tls_engine(c))) receive_fin(c, false);
                    if (ev.events & (EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLRDHUP))
                        c->set_recv_armed(false);
                    if (ev.events & (EPOLLOUT | EPOLLERR | EPOLLHUP)) enqueue_serve(c);
                    // A TLS connection parked on WANT_READ/WANT_WRITE recorded that want on its
                    // TlsConn (arm_tls_socket_poll has nothing to submit under this engine, since
                    // both directions are already armed). This edge is the answer to whichever want
                    // is outstanding, so retire BOTH and let drive_tls re-record what it still
                    // needs -- the same converge-by-retry the poll CQE gives the uring engine. A
                    // want left recorded would make arm_tls_socket_poll a no-op forever and park
                    // the handshake.
                    if constexpr (HasTls) {
                        if (TlsConn* tls = tls_slot_conn(c)) {
                            tls->set_poll_armed(TlsOp::WantRead, false);
                            tls->set_poll_armed(TlsOp::WantWrite, false);
                            c->set_recv_armed(false);
                        }
                    }
                    mark_active(c);
                    work++;
                    break;
                }
                default:
                    work += fliplisten_epoll(ev.data.u64);
                    break;
            }
        }
        return work;
    }

template <bool kEp, bool Fused>
    void  IoLoop::/* TOMO_TOOL_BIND r7_on_accept */r7_on_accept(io_uring_cqe* cqe, UrKind kind) {
    TOMO_R7_PATH();
        io_uring_cqe saved = *cqe;
        cqe = &saved;
        const uint64_t generation = reinterpret_cast<uintptr_t>(ur_ptr<void>(cqe->user_data));
        if (generation != accept_generation_ || self_->role() != Role::Ifid) {
            fliplisten_stale(cqe, kind);
            return;
        }
        if (cqe->res < 0) {
            // Report failed accepts: without the error a resource limit can look like a hung listener.
            self_->sig().accept_err++;
            if (cqe->res == -EMFILE || cqe->res == -ENFILE) {
                accept_armed_ref(kind) = false;
                backoff_accept(kind);
                return;
            }
            rearm_accept(cqe, kind);
            return;
        }
        if (accepts_paused()) {
            fliplisten_retain(cqe->res, kind);
            rearm_accept(cqe, kind);
            return;
        }
        r7_admit_fd<kEp, Fused>(cqe->res, kind);
        rearm_accept(cqe, kind);
    }

template <bool HasTls, bool kEp, bool Fused>
    void  IoLoop::r7_on_cqe(io_uring_cqe* cqe) {
    TOMO_R7_PATH();
        constexpr bool ImmediateSendProgress = true;
        if constexpr (!HasTls) {
            // The no-TLS specialization dispatches only plain transport and shared control tags.
            switch (ur_kind(cqe->user_data)) {
                case UrKind::Accept:
                    r7_on_accept<kEp, Fused>(cqe, UrKind::Accept);
                    break;
                case UrKind::UnixAccept:
                    r7_on_accept<kEp, Fused>(cqe, UrKind::UnixAccept);
                    break;
                case UrKind::Recv:
                    /* TOMO_TOOL_BIND r7_on_recv */r7_on_recv<false, kEp, Fused>(ur_ptr<Client>(cqe->user_data), cqe->res);
                    break;
                case UrKind::RecvMulti:
                    if constexpr (!kEp) /* TOMO_TOOL_BIND r7_on_recv_multishot */r7_on_recv_multishot<Fused>(cqe);
                    break;
                case UrKind::Send:
                    on_plain_send_cqe<kEp, ImmediateSendProgress, false>(cqe);
                    break;
                case UrKind::Wake:
                    self_->sig().wakes_recv++;
                    break;
                case UrKind::DatabaseWake:
                    srv_->databases().consume_wake(self_->id(), ring_);
                    break;
                case UrKind::Shutdown:
                    if (!self_->stop_flag().load(std::memory_order_relaxed)) {
                        signal_shutdown_wake();
                        ring_.rearm_shutdown_poll();
                    }
                    break;
                case UrKind::SnapshotStart:
                    if constexpr (Fused)
                        fused_executor_->fused_snapshot_start(
                            ur_ptr<SnapshotManager>(cqe->user_data));
                    break;
                case UrKind::AofIo:
                    srv_->aof().on_io_complete(*self_, ring_, ur_ptr<void>(cqe->user_data),
                                               cqe->res);
                    break;
                case UrKind::SnapshotIo:
                    srv_->snapshot().on_io_complete(*self_, ring_, ur_ptr<void>(cqe->user_data),
                                                    cqe->res);
                    break;
                case UrKind::Close:
                    break;
                case UrKind::MigrateCancel:
                    break;
                case UrKind::TlsReadPoll:
                    break;
                case UrKind::TlsWritePoll:
                    break;
                default:
                    fliplisten_cqe(cqe);
                    break;
            }
        } else {
            switch (ur_kind(cqe->user_data)) {
                case UrKind::Accept:
                    r7_on_accept<kEp, Fused>(cqe, UrKind::Accept);
                    break;
                case UrKind::TlsAccept:
                    r7_on_accept<kEp, Fused>(cqe, UrKind::TlsAccept);
                    break;
                case UrKind::UnixAccept:
                    r7_on_accept<kEp, Fused>(cqe, UrKind::UnixAccept);
                    break;
                case UrKind::Recv:
                    r7_on_recv<true, kEp, Fused>(ur_ptr<Client>(cqe->user_data), cqe->res);
                    break;
                case UrKind::RecvMulti:
                    if constexpr (!kEp) r7_on_recv_multishot<Fused>(cqe);
                    break;
                case UrKind::TlsRecv:
                    r7_on_tls_recv<kEp, Fused>(ur_ptr<Client>(cqe->user_data), cqe->res);
                    break;
                case UrKind::Send:
                    on_plain_send_cqe<kEp, ImmediateSendProgress, false>(cqe);
                    break;
                case UrKind::TlsSend:
                    on_tls_send_cqe<kEp, ImmediateSendProgress, false>(cqe);
                    break;
                case UrKind::TlsReadPoll:
                    /* TOMO_TOOL_BIND r7_on_tls_socket_poll */r7_on_tls_socket_poll<kEp, Fused>(ur_ptr<Client>(cqe->user_data), cqe->res,
                                                   TlsOp::WantRead);
                    break;
                case UrKind::TlsWritePoll:
                    r7_on_tls_socket_poll<kEp, Fused>(ur_ptr<Client>(cqe->user_data), cqe->res,
                                                   TlsOp::WantWrite);
                    break;
                case UrKind::Wake:
                    self_->sig().wakes_recv++;
                    break;
                case UrKind::DatabaseWake:
                    srv_->databases().consume_wake(self_->id(), ring_);
                    break;
                case UrKind::Shutdown:
                    if (!self_->stop_flag().load(std::memory_order_relaxed)) {
                        signal_shutdown_wake();
                        ring_.rearm_shutdown_poll();
                    }
                    break;
                case UrKind::SnapshotStart:
                    if constexpr (Fused)
                        fused_executor_->fused_snapshot_start(
                            ur_ptr<SnapshotManager>(cqe->user_data));
                    break;
                case UrKind::AofIo:
                    srv_->aof().on_io_complete(*self_, ring_, ur_ptr<void>(cqe->user_data),
                                               cqe->res);
                    break;
                case UrKind::SnapshotIo:
                    srv_->snapshot().on_io_complete(*self_, ring_, ur_ptr<void>(cqe->user_data),
                                                    cqe->res);
                    break;
                case UrKind::Close:
                    break;
                case UrKind::MigrateCancel:
                    break;
                default:
                    fliplisten_cqe(cqe);
                    break;
            }
        }
    }

template <bool HasTls, bool kEp, bool Fused>
    void  IoLoop::r7_on_recv(Client* c, int res) {
    TOMO_R7_PATH();
        c->set_recv_armed(false);  // the kernel has released its pointer
        if (res > 0)
            self_->sig().net_input_bytes.store(
                self_->sig().net_input_bytes.load(std::memory_order_relaxed) +
                    static_cast<uint64_t>(res),
                std::memory_order_relaxed);
        if (find_client_migration(c)) {
            // The original Recv CQE, not the cancel CQE, is the old-ring pointer fence. Preserve
            // bytes which won the race with cancellation but do not parse them on the losing owner.
            if (res > 0) {
                c->commit_read(static_cast<size_t>(res));
                if (query_buffer_exceeded(*c)) {
                    cancel_client_transfer<kEp>(c);
                    close_client(c);
                    return;
                }
                (void)finish_client_transfer<kEp>(c);
            } else if (res == -ECANCELED) {
                (void)finish_client_transfer<kEp>(c);
            } else {
                // Rollback normally re-arms reception. EOF already released the
                // original kernel pin; hold admission across that rollback.
                const bool eof = res == 0 && !c->closing();
                if (eof) c->set_recv_armed(true);
                cancel_client_transfer<kEp>(c);
                if (eof)
                    receive_fin(c, true);
                else
                    close_client(c);
            }
            return;
        }
        // A send error can close the fd while this recv is still owned by io_uring. The Client stays
        // alive until this CQE arrives, but it is a corpse: positive bytes must not resurrect it by
        // parsing and dispatching new Tasks after the teardown quiescence fence.
        if (c->dead()) return;
        if (res <= 0) {
            // Only the original Recv CQE releases the kernel's raw buffer pointer. A cancel
            // acknowledgement is insufficient. Migration already consumed its own cancels above.
            if (res == -ECANCELED && !c->closing()) {
                client_buffer_cron(c);
                mark_active(c);
                return;
            }
#ifdef TOMO_CONNRESET_TRACE
            connreset::note(*c, self_->id(), res == 0 ? "recv_eof" : "recv_error",
                            std::source_location::current(), res);
#endif
            if (!c->closing() && c->is_tls() && (res == 0 || res == -EIO))
                receive_tls_end(c);
            else if (res == 0 && !c->closing())
                receive_fin(c, true);
            else
                close_client(c);
            return;
        }
        // Adaptive receive: count this receive toward the connection's switch back to multishot.
        if constexpr (!kEp)
            if (__builtin_expect(msr_on_, false)) msr_single_recv(c, res);
        c->commit_read(static_cast<size_t>(res));
        if (query_buffer_exceeded(*c)) {
            close_client(c);
            return;
        }
        c->set_last_interaction_s(cached_now_s_);
        if (!pass_requests_local || !pass_requests_local->limit() || c->is_tls()) {
            if constexpr (HasTls) {
                if (c->is_tls())
                    r7_parse_entry<true, Fused ? kGenthreadIfidBatchOps : 0>(c);
                else
                    r7_parse_entry<false, Fused ? kGenthreadIfidBatchOps : 0>(c);
            } else {
                r7_parse_entry<false, Fused ? kGenthreadIfidBatchOps : 0>(c);
            }
        }
        // Deliberately NOT re-armed here. r7_flush_ready() re-arms AFTER it may have reset the read
        // buffer; arming first would leave the kernel holding a pointer that the reset then moves.
        mark_active(c);
    }

template <bool Fused>
    void  IoLoop::r7_on_recv_multishot(io_uring_cqe* cqe) {
    TOMO_R7_PATH();
        Client* c = ur_ptr<Client>(cqe->user_data);
        if (!msr_complete(c, cqe->res, cqe->flags)) return;
        if (query_buffer_exceeded(*c)) {
            close_client(c);
            return;
        }
        c->set_last_interaction_s(cached_now_s_);
        if (!pass_requests_local || !pass_requests_local->limit())
            r7_parse_entry<false, Fused ? kGenthreadIfidBatchOps : 0>(c);
        mark_active(c);
    }

template <bool kEp, bool Fused>
    void  IoLoop::r7_on_tls_recv(Client* c, int res) {
    TOMO_R7_PATH();
        c->set_recv_armed(false);
        TlsConn* tls = tls_engine(c);
        if (!tls) {
            close_client(c);
            return;
        }
        if (c->dead()) {
            tls->abandon_input();
            return;
        }
        if (res <= 0) {
            tls->abandon_input();
            if (res == 0 && !tls->handshaking())
                receive_tls_end(c);
            else
                close_client(c);
            return;
        }
        if (!tls->commit_input(static_cast<size_t>(res))) {
            std::fprintf(stderr, "TLS client %llu: ciphertext BIO commit rejected %d bytes\n",
                         static_cast<unsigned long long>(c->id()), res);
            close_client(c);
            return;
        }
        self_->sig().tls_ciphertext_input_bytes += static_cast<uint64_t>(res);
        c->set_last_interaction_s(cached_now_s_);
        (void)r7_drive_tls<kEp, Fused>(c);
        mark_active(c);
    }

template <bool kEp, bool Fused>
    void  IoLoop::r7_on_tls_socket_poll(Client* c, int res,
                                                                    TlsOp wanted) {
    TOMO_R7_PATH();
        TlsConn* tls = tls_slot_conn(c);
        if (!tls) {
            close_client(c);
            return;
        }
        tls->set_poll_armed(wanted, false);
        c->set_recv_armed(tls->any_poll_armed());
        if (c->dead()) return;
        if (c->closing() || res < 0) {
            close_client(c);
            return;
        }
        (void)r7_drive_tls<kEp, Fused>(c);
        mark_active(c);
    }

template <bool NoBorrow, uint32_t BatchOps, bool Strict>
    IoLoop::DispatchResult   IoLoop::/* TOMO_TOOL_BIND r7_parse_and_dispatch */r7_parse_and_dispatch(Client* c) {
    // PAD A delegates to the inherited parser before any shadow scratch or scan.
    if (!r7::shadow_available())
        return parse_and_dispatch<NoBorrow, BatchOps, Strict>(c);
    // Command bytes resolve static fallback and holdability before publication.
    auto* learning = srv_->reorder_learning();

    TOMO_R7_PATH();
        // H1 candidate: while any thread's script is past busy-reply-threshold every thread
        // answers through the restricted busy parser (BUSY / allow-busy commands only).
        if (__builtin_expect(script_busy_active_, false) ||
            __builtin_expect(script_busy_global_->load(std::memory_order_relaxed) != 0, false)) {
            if constexpr (Strict && !kStrictBuild) return strict_script_busy_parse(c);
            else return script_busy_parse(c);
        }
        if constexpr (Strict && !kStrictBuild) {
            if (!c->rob().strict_all_finished()) {
                note_strict_wait(StrictOrderEvent::Unfinished);
                return DispatchResult::NeedInput;
            }
        }
        // Phase 1: snapshot connection limits, controller gates, and the pass read cut.
        // Split readers and fused batches need the same ROB hazards, MGET fence,
        // admission, and demotion protocol as the baseline fused reader.
        static constexpr bool Fused = (BatchOps == kGenthreadIfidBatchOps);
        [[maybe_unused]] const bool read_local_enabled =
            Fused && __builtin_expect(read_local_bookkeeping_, false);
        Client& conn = *c;
        if (__builtin_expect(query_buffer_exceeded(conn), false)) {
            force_close_client(c);  // Redis query-buffer overflow closes without a protocol reply.
            return DispatchResult::Error;
        }
        if constexpr (Strict && !kStrictBuild) {
            if constexpr (Fused)
                if (read_local_enabled) fused_executor_->strict_local_read_begin();
        } else {
        if constexpr (Fused)
            if (read_local_enabled && !fused_executor_->read_local_parse_slice())
                return DispatchResult::Progress;
        }
        Rob<kRobWindow>& rob = c->rob();
        wblat::GroupScope wb_group(*c, wb_group_policy());
        LoopSignals& sig = self_->sig();
        const uint32_t pass_rpos = conn.rpos();
        const char* const pass_rbuf = conn.rbuf();
        const uint32_t pass_rlen = conn.rlen();
        const uint32_t self_id = self_->id();
        auto task_free_slots = [&](ThreadCtx& owner) { return owner.task_free_slots(self_id); };
        auto post_task_quiet = [&](ThreadCtx& owner, const Task& task) {
            if (wb_group_policy()) wblat::route(*c, rob.at(task.op_id), task.op_id, owner.id(), task.scatter != nullptr);
            return owner.post_task_quiet(self_id, task, sig);
        };
        DispatchResult result = DispatchResult::Progress;
        bool head_candidate = true;  // only the pass's FIRST dispatch can be the direct head
        const uint8_t security_flags = srv_->security_flags();
        const bool auth_required = (security_flags & Server::kSecurityAuth) != 0;
        const bool acl_active = (security_flags & Server::kSecurityAcl) != 0;
        const bool notify_armed = notify_armed_;
        const uint64_t pass_max_bulk_len = proto_max_bulk_len_;
        const bool default_bulk_limit = pass_max_bulk_len == 512ull * 1024 * 1024;
        // IoDrain waits for this whole parse/post pass before opening ExDrain. A task whose
        // owner was sampled here therefore reaches that owner before it can acknowledge.
        const bool lb_pause_this_pass = lb_parse_paused([&] { return c->id(); });
        if (__builtin_expect(lb_pause_this_pass, false)) {
#ifdef TOMO_LB_STALL_DEBUG
            srv_->lb_debug_park(self_id, pass_rlen - pass_rpos);
#endif
            flip_fingerprint_finish_pass();
            return result;
        }
        // Idle can become a drain while parsing, but that drain cannot commit until this IO's
        // later ACK. A paused sample remains conservative through completion. All per-frame
        // map stamping, demotion and dispatch gates use this same decision; no mixed-stage
        // stamp can escape. The coordinator connection below retains its immediate live gate.
        const bool flip_pause_this_pass = flip_dispatch_paused();
        // ONE epoch for the whole parse pass, not one per op. Monotonicity needs the stamps to be
        // non-decreasing along the connection, not distinct: every op this pass parses may share
        // the pass's cut, and the next pass's cut is >= this one because the sequence only moves
        // forward. The freshness floor survives the fold -- the pass starts after the bytes it
        // parses arrived, so no read is ever older than its own arrival, which is what keeps the
        // disjoint-window case (a writer's reply fully precedes the reader's send) correct.
        // EXEC and scripts remain atomic at --atomic 0, including groups admitted after this
        // pass begins. Their future versions must be excluded even if tracking is idle now.
        uint64_t pass_read_cut = srv_->atomic_snapshot();
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if constexpr (Strict && !kStrictBuild) if (test_strict_after_cut_) test_strict_after_cut_();
#endif
        bool pass_hold = false;
        uint8_t pass_hold_bucket = 0;
        uint64_t pass_hold_end = 0;
        uint64_t batch_start_ops = 0;
        [[maybe_unused]] bool read_local_batch = false;
        // LANE ADMISSION: how many lane slots (pending local reads) this connection may
        // hold during this pass. UINT32_MAX unless the thread's local-read lane is under pressure,
        // in which case it is the lane divided among the active connections
        // (ExLoop::read_local_lane_quota). The pressure byte is tested FIRST and on its own,
        // because active_.size() would otherwise be evaluated eagerly on every pass and active_
        // lives on an IoLoop cache line this pass never otherwise touches -- see
        // read_local_lane_under_pressure(). Steady state: one byte test per pass on a line the pass
        // already owns; the per-op compare below is a popcount against a register.
        [[maybe_unused]] uint32_t read_local_quota = UINT32_MAX;
        if constexpr (Fused)
            if (read_local_enabled &&
                __builtin_expect(fused_executor_->read_local_lane_under_pressure(), false))
                read_local_quota = fused_executor_->read_local_lane_quota(active_.size());
        if constexpr (BatchOps != 0) batch_start_ops = sig.ops;
        // Split O1 needs no per-op schedule budget. This IO thread owns both parsing and
        // retirement, and no WB stage runs inside this parse pass: acquire() already stops at
        // the 64-slot ROB boundary. Local/error completions publish Done; they do not retire.
        for (;;) {
            // Phase 2: reserve a ROB slot and parse a frame without consuming retryable input.
            PassRequests* pass_budget = c->is_tls() ? nullptr : pass_requests_local;
            if (pass_budget && conn.rpos() < conn.rlen() && pass_budget->full()) break;
            PassRequestCharge request_charge(pass_budget, rob);
            if constexpr (BatchOps != 0)
                if (sig.ops - batch_start_ops >= BatchOps) break;
            // The coordinator's own connection already holds the unfinished FLIP head. Do not
            // parse behind it. Other connections may still parse the FLIP report/control command
            // below so live-vs-target remains observable while the dispatch barrier is active.
            // A FLIP command can start on this IO after the outer pass sampled Idle. Its own
            // unfinished head must still stop reparsing immediately. Test the private pointer
            // first: all other connections avoid this shared load entirely.
#if TOMO_SPLIT_BUILD
            if (__builtin_expect(c == flip_client_ && srv_->flip_dispatch_paused(), false)) break;
#endif
            if (c->scatter_barrier() || c->parse_backpressure()) break;
            if constexpr (Fused)
                if (read_local_enabled && rob.local_mget_fence_pending()) break;
            if constexpr (Strict && !kStrictBuild) {
#ifndef TOMO_STRICT_NC_FENCE
                if (!rob.strict_all_finished()) {
                    note_strict_wait(StrictOrderEvent::Unfinished);
                    if (conn.rpos() == pass_rpos) result = DispatchResult::NeedInput;
                    break;
                }
#endif
                if (!strict_commits_visible()) {
                    note_strict_wait(StrictOrderEvent::Watermark);
                    break;  // No connection completion wakes a watermark waiter.
                }
            }
            Op* op;
            bool immediate_stream = false;
            if constexpr (Fused) {
                op = read_local_enabled ? rob.acquire_read_local(conn.op_route_flags())
                                        : rob.acquire<true>(conn.op_route_flags());
                // Both fused arms set reply_code_ok_ and use coded replies;
                // only the split parser below keeps byte replies.
            } else {
                op = rob.acquire<false>(conn.op_route_flags());  // 2s keeps the byte path
            }
            if (!op) [[unlikely]] break;  // window full: backpressure; let replies drain first
            if (wb_group_policy()) wblat::prepare(*op);
            else {
                op->wb_dispatch_us = wb_clock_.now_us;
                op->wb_latency_sample = false;
            }
            using DemotionPlan =
                std::conditional_t<Fused, r7_ReadLocalDemotionPlan, EmptyReadLocalDemotionPlan>;
            [[maybe_unused]] std::optional<DemotionPlan> read_local_demotion;
            if constexpr (Fused)
                if (read_local_enabled) {
                    read_local_demotion.emplace();
                    ++read_local_plan_constructions_;
                }
            [[maybe_unused]] bool read_local_owner_conflict = false;
            [[maybe_unused]] ReadLocalFallbackReason read_local_owner_conflict_reason =
                ReadLocalFallbackReason::None;
            [[maybe_unused]] ReadLocalFallbackReason read_local_fallback_reason =
                ReadLocalFallbackReason::None;
            [[maybe_unused]] bool extend_read_local_batch = false;
            [[maybe_unused]] bool read_local_mget_candidate = false;
            [[maybe_unused]] bool read_local_write_hazard = false;
            [[maybe_unused]] bool read_local_eligible_decided = false;
            [[maybe_unused]] bool read_local_eligible = false;
            [[maybe_unused]] bool read_local_commit_at_ordinary = false;
            [[maybe_unused]] bool read_local_commit_before_lowering = false;
            [[maybe_unused]] bool read_local_point_prehashed = false;
            // Keys a local read hands to Rob::mark_current_read_local: every MGET key hashed by
            // the eligibility walk below (no second hashing pass). A point read reports exactly
            // one hash and reaches mark_current_read_local_hash() without building a summary.
            [[maybe_unused]] ReadLocalPendingFilter read_local_pending_keys{};
            // Owner-task demand this read would need if demoted: GET one, MGET its touched-shard
            // bound. Computed once here; the lane room gate and the lane append both consume it.
            [[maybe_unused]] uint32_t read_local_lane_demand = 1;
            uint32_t pos = conn.rpos();
            const char* err = nullptr;
            op->rbuf_off = pos;
            // The authenticated path uses constant-folded parser limits. Pre-AUTH connections
            // use the smaller explicit limits; a nondefault bulk limit selects the bounded parser.
            bool security_check = auth_required && !conn.authenticated();
            ParseResult pr;
            if (__builtin_expect(conn.multibulk_pending(), false)) {
                pr = conn.resume_multibulk(pos, *op, &err, security_check ? 10 : 1024 * 1024,
                                           security_check ? 16384 : pass_max_bulk_len);
            } else if (__builtin_expect(pos < pass_rlen && pass_rbuf[pos] != '*', false)) {
                pr = resp_parse_inline(pass_rbuf, pass_rlen, pos, *op, &err, conn.inline_scanned());
            } else if (__builtin_expect(security_check, false)) {
                pr = resp_parse_t<true, true>(pass_rbuf, pass_rlen, pos, *op, &err, 10, 16384,
                                              &conn.multibulk_frontier());
            } else if (__builtin_expect(default_bulk_limit, true)) {
                pr = resp_parse_t<false, true>(pass_rbuf, pass_rlen, pos, *op, &err, 0, 0,
                                               &conn.multibulk_frontier());
            } else {
                pr = resp_parse_t<true, true>(pass_rbuf, pass_rlen, pos, *op, &err, 1024 * 1024,
                                              pass_max_bulk_len, &conn.multibulk_frontier());
            }
            security_check |= acl_active;

            if (pr == ParseResult::Empty) [[unlikely]] {
                conn.advance_parse(pos - conn.rpos());
                continue;
            }
            if (pr == ParseResult::Incomplete) [[unlikely]] {
                if (pos < pass_rlen && pass_rbuf[pos] == '*') conn.suspend_multibulk();
                if (pass_rlen == UINT32_MAX) {
                    finish_locally(c, *op, "ERR command exceeds receive buffer limit");
                    conn.advance_parse(pass_rlen - conn.rpos());
                    c->mark_closing();
                    result = DispatchResult::Error;
                    break;
                }
                // No complete frame was consumed in this pass. The buffered tail is deliberately
                // left in place; only a new recv/readability completion may make it actionable.
                if (conn.rpos() == pass_rpos) result = DispatchResult::NeedInput;
                break;
            }
            if (pr == ParseResult::Error) [[unlikely]] {
                if (op->reply.size())
                    finish_prebuilt(c, *op);
                else {
                    if (auth_required && !conn.authenticated())
                        err = resp_preauth_error(pass_rbuf, pass_rlen, conn.rpos(),
                                                 pass_max_bulk_len, err);
                    finish_locally(c, *op, err ? err : "ERR protocol error");
                }
                conn.advance_parse(pass_rlen - conn.rpos());
                c->mark_closing();
                result = DispatchResult::Error;
                break;
            }
            // The parse cursor is deliberately NOT advanced here. It advances only once this op is
            // certain to be answered — see the dispatch-refusal path below for why.
            const uint32_t consumed = pos - conn.rpos();

            // Phase 3: validate command grammar, choose handlers, and stamp the database map.
            const CommandSpec* spec = command_lookup(op->cmd_name());
            if (!spec) [[unlikely]] {
                conn.advance_parse(consumed);
                // Redis names the command and echoes the first arguments; client libraries and
                // humans both read this line to tell a typo from an unsupported command. The
                // shape is exact: each argument is quoted and followed by one space, the argument
                // list stops once it reaches 128 bytes, and the argument that crosses that line
                // is truncated to the remaining budget (so the trailing space is always there,
                // even with no arguments at all).
                char message[512];
                const Slice name = op->cmd_name();
                int used = std::snprintf(message, sizeof(message),
                                         "ERR unknown command '%.*s', with args beginning with: ",
                                         static_cast<int>(name.n), name.p);
                if (used < 0 || static_cast<size_t>(used) >= sizeof(message))
                    used = static_cast<int>(sizeof(message)) - 1;
                const int args_begin = used;
                for (uint32_t i = 1; i < op->argc(); i++) {
                    const int args_len = used - args_begin;
                    if (args_len >= 128) break;
                    const int budget = 128 - args_len;
                    const int room = static_cast<int>(sizeof(message)) - used;
                    const int wrote =
                        std::snprintf(message + used, static_cast<size_t>(room), "'%.*s' ",
                                      static_cast<int>(std::min<uint32_t>(
                                          op->arg(i).n, static_cast<uint32_t>(budget))),
                                      op->arg(i).p);
                    if (wrote < 0 || wrote >= room) {
                        used = static_cast<int>(sizeof(message)) - 1;
                        break;
                    }
                    used += wrote;
                }
                finish_locally(c, *op, message);
                continue;
            }
            if (!command_arity_ok(*spec, op->argc())) {
                // Routed containers and SLOWLOG keep a broad container bound in the registry so
                // malformed requests are rejected before ACL and MULTI. On this already-taken
                // cold error path, recover Redis's more specific subcommand name/grammar.
                const bool container_reply = command_reply_container_outer_arity(
                    *op, *spec, auth_required && !conn.authenticated());
                conn.advance_parse(consumed);
                if (container_reply) {
                    finish_prebuilt(c, *op);
                    continue;
                }
                char message[128];
                char command[64];
                const size_t name_len = std::min(std::strlen(spec->name), sizeof(command) - 1);
                for (size_t i = 0; i < name_len; i++) {
                    const char ch = spec->name[i];
                    command[i] =
                        (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
                }
                command[name_len] = '\0';
                std::snprintf(message, sizeof(message),
                              "ERR wrong number of arguments for '%s' command", command);
                finish_locally(c, *op, message);
                continue;
            }
            if ((spec->flags & (CmdFlags::SubcmdRoute | CmdFlags::ClientCommandName)) &&
                command_reply_container_subcommand_arity(*op, *spec, c)) {
                // A known child has its own generated arity and Redis checks that before ACL and
                // MULTI. Unknown children continue to the cold AUTH/ACL hook or container
                // handler, where lookup errors precede authentication checks.
                conn.advance_parse(consumed);
                finish_prebuilt(c, *op);
                continue;
            }
            if constexpr (Fused) {
                // A consecutive GET can reuse the first member's stable connection gates. Any
                // other frame ends the run but keeps parsing; later writes demote only conflicting
                // unresolved reads instead of turning the run into a connection-wide hold.
                if (read_local_enabled && read_local_batch) {
                    extend_read_local_batch = (spec->flags & CmdFlags::ReadLocalEligible) &&
                                              !command_is_read_local_mget(*spec) &&
                                              conn.multi_session() == nullptr &&
                                              rob.pending_read_local_count() < read_local_quota &&
                                              fused_executor_->local_read_lane_has_room();
                    if (!extend_read_local_batch) read_local_batch = false;
                }
            }
            // Select notification and TLS handler specializations before executor publication.
            // notify_armed_ combines keyspace notifications with CLIENT/MONITOR/TRACKING arming
            // (see climon_refresh_armed), so they share one dispatch decision. Executors receive
            // the selected spec and need no notification-mask load on the execution path.
            if (__builtin_expect(notify_armed, false)) {
                spec = command_notify_variant(spec);
                if constexpr (NoBorrow) spec = command_tls_variant(spec);
                op->spec = spec;
            } else {
                if constexpr (NoBorrow) spec = command_tls_variant(spec);
                op->spec = spec;
            }
            if (wb_group_policy()) wblat::command(*op, *spec);
            auto arm_broad = [this](Client* client) { barrier_arm(client, BarrierOwner::Broad); };
            BroadOrderPublication<!Strict || kStrictBuild, decltype(arm_broad)> broad_order(arm_broad);
            if constexpr (!Strict || kStrictBuild) {
#ifndef TOMO_BROAD_ORDER_NEGATIVE_CONTROL
                // One predictable test of the already-hot barrier field. The
                // keyed path never scans the ROB, including while publications wait.
                if (__builtin_expect(c->barrier_held_by(BarrierOwner::Publish), false) &&
                    !command_is_publish(*op)) break;
                if (__builtin_expect(command_is_broad_admission(*op), false)) {
#if TOMO_STRICT_BUILD
                    if (!strict_older_writes_performed(*c)) break;
#endif
                    // A broad route conflicts with the entire older prefix, including
                    // local reads and unbarriered scatters. Wait before hooks, snapshot
                    // capture or demotion; owner queue order alone is insufficient.
                    // Completion is enough: replies need not have been flushed.
                    if (command_is_publish(*op)) {
                        // Only older non-publishes order this channel-home FIFO.
                        if (!broad_all_finished<true>(rob)) break;
                    } else {
                        if (!broad_all_finished(rob)) break;
                        broad_order.arm(c);
                    }
                }
#endif
            }
            // One immutable map for ALL keys, before any route/hash/RYOW work.
            // The separately compiled DB-0 runtime emits none of this lane.
            if constexpr (!kSingleDatabase) {
                // An IO that already acknowledged a database drain may receive
                // more input (or accept a new client). Do not capture the old map
                // while paused: the swap could finish before the later dispatch
                // check, letting an old physical stamp through the new Idle stage.
                // Starting from Idle is safe: a new boundary needs this pass's
                // tail acknowledgement before it can publish its map.
                if (flip_pause_this_pass && !(spec->flags & CmdFlags::FlipAsync) &&
                    !multidb_dispatch_allowed(*srv_, *c)) {
                    c->set_flip_backpressure(true);
                    break;
                }
                multidb_stamp(*srv_, *op, conn.session().db_index);
            }
            // Phase 4: plan local-read admission/demotion before any stateful command hooks.
#include "read_local_parse.inc"
            if constexpr (Fused) {
                if (read_local_enabled && read_local_demotion->active() &&
                    read_local_demotion->partial()) {
                    if (__builtin_expect(flip_pause_this_pass, false) &&
                        !(spec->flags & CmdFlags::FlipAsync) &&
                        !(!kSingleDatabase && multidb_dispatch_allowed(*srv_, *c))) {
                        c->set_flip_backpressure(true);
                        break;
                    }
                    // Only older, already-admitted reads are published here. The current frame is
                    // still unconsumed, the FLIP fence above admitted publication, and it has not
                    // crossed MONITOR/tracking or ACL, so it can be reparsed after the bounded wave
                    // without replaying stateful hooks.
                    read_local_demotion->commit_reads();
                    break;
                }
            }
            if (__builtin_expect(flip_pause_this_pass, false) &&
                !(spec->flags & CmdFlags::FlipAsync) &&
                !(!kSingleDatabase && multidb_dispatch_allowed(*srv_, *c))) {
                // No ordinary request may create IO-local fanout or executor work after the first
                // drain acknowledgement. Leave the frame unconsumed and unpublished: TCP framing
                // keeps younger frames behind it without a ROB barrier, while FlipAsync commands
                // at the head of other connections remain reachable throughout the pause.
                c->set_flip_backpressure(true);
                break;
            }
            // Phase 5: apply security/persistence gates and lower transactions and IO commands.
            // FLIP holds precede stateful hooks. Later backpressure exits may
            // reparse this frame; the armed gate keys its receipt by ROB number.
            if (__builtin_expect(notify_armed, false) &&
                __builtin_expect(climon_armed_gate(c, *op), false))
                break;
            if (__builtin_expect(security_check, false) &&
                acl_dispatch_entry(*this, conn, *op, consumed, security_flags))
                continue;
            if (__builtin_expect(srv_->aof().failed(), false) && srv_->aof().deny_command(*op)) {
                multi_mark_queue_error(conn);
                conn.advance_parse(consumed);
                finish_prebuilt(c, *op);
                continue;
            }
            if constexpr (Fused) {
                // This must follow the per-frame FLIP gate above: demotion itself publishes owner
                // Tasks. Non-point routes may touch any key, so move every unresolved local read
                // before any of their lowering paths can publish.
                if (read_local_enabled && read_local_commit_before_lowering) {
                    if (read_local_demotion->active() && !read_local_write_hazard) {
                        rob.extend_current_read_local_owner();
                    }
                    read_local_demotion->commit_reads();
                }
            }
            if (__builtin_expect((spec->flags & CmdFlags::Transaction) != 0, false) ||
                __builtin_expect(conn.multi_session() != nullptr, false)) {
                if constexpr (Fused) {
                    if (read_local_enabled &&
                        __builtin_expect((spec->flags & CmdFlags::ReadLocalEligible) &&
                                             multi_session_active(conn),
                                         false))
                        self_->read_local_stats().note_fallback(ReadLocalFallbackReason::Multi,
                                                                command_is_read_local_mget(*spec));
                }
                if constexpr (Strict) {
                    // EXEC's IO effects may publish before the parent retires.
                    // First retire older events/invalidations into this IO's FIFO.
                    if (op->cmd_name().eq_icase("exec") && !rob.quiesced() &&
                        (notify_config_armed_ || (srv_->climon_armed() & Server::kClimonTracking))) {
                        note_strict_wait(StrictOrderEvent::Publish);
                        break;
                    }
                }
#if TOMO_STRICT_BUILD
#ifndef TOMO_STRICT3_EXEC_NO_WAIT
                if (op->cmd_name().eq_icase("exec") && multi_session_writes(conn) &&
                    !strict_older_writes_performed(conn)) break;
#endif
#endif
                if (multi_dispatch_entry(*this, conn, *op, consumed)) continue;
            }
            const bool config_scatter =
                (spec->flags & CmdFlags::ConfigRoute) && command_config_routes_all_shards(*op);

            // RESP2 enters subscribed mode after its first subscription acknowledgement. Only the
            // Redis subscriber command set is legal until the last subscription is removed.
            const bool subscriber_mode = __builtin_expect(c->subscriber_mode(), false);
            if (subscriber_mode) {
                if (op->cmd_name().eq_icase("reset")) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    flip_fingerprint_note(*spec, *op);
                    climon_reset_client(c, *op);
                    pubsub_start_reset(c, *op);
                    sig.ops++;
                    mark_active(c);
                    break;
                }
                if (op->resp3()) goto subscriber_checks_done;
                const bool subscription_control = op->cmd_name().eq_icase("subscribe") ||
                                                  op->cmd_name().eq_icase("unsubscribe") ||
                                                  op->cmd_name().eq_icase("psubscribe") ||
                                                  op->cmd_name().eq_icase("punsubscribe") ||
                                                  op->cmd_name().eq_icase("ssubscribe") ||
                                                  op->cmd_name().eq_icase("sunsubscribe");
                if (op->cmd_name().eq_icase("ping")) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    flip_fingerprint_note(*spec, *op);
                    pubsub_reply_ping(*op);
                    finish_prebuilt(c, *op);
                    continue;
                }
                if (!subscription_control && !op->cmd_name().eq_icase("quit")) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    flip_fingerprint_note(*spec, *op);
                    pubsub_reply_restricted(*op);
                    finish_prebuilt(c, *op);
                    continue;
                }
            }
        subscriber_checks_done:
#if TOMO_STRICT_BUILD
            if constexpr (Strict) {
                if (strict_read_dispatch_entry(*this, conn, *op, consumed)) {
                    if (conn.atomic_backpressure()) break;
                    continue;
                }
            }
#endif
            if (spec->flags & CmdFlags::PubSub) {
                if constexpr (Strict) {
#ifndef TOMO_STRICT_NC_PUBLISH
                    const bool publish = op->cmd_name().eq_icase("publish") ||
                                         op->cmd_name().eq_icase("spublish");
                    if (publish && (notify_config_armed_ ||
                                    (srv_->climon_armed() & Server::kClimonTracking))) {
                        if (!rob.quiesced()) {
                            note_strict_wait(StrictOrderEvent::Publish);
                            break;  // Retirement runs in this IO's serve phase.
                        }
                        conn.advance_parse(consumed);
                        self_->note_command(spec->id);
                        flip_fingerprint_note(*spec, *op);
                        if (pubsub_start_publish_chained(c, *op) == PubSubStartResult::Async) {
                            sig.ops++;
                            mark_active(c);
                        } else {
                            finish_prebuilt(c, *op);
                        }
                        continue;
                    }
#endif
                }
                conn.advance_parse(consumed);
                self_->note_command(spec->id);
                flip_fingerprint_note(*spec, *op);
                const PubSubStartResult result = pubsub_start_command(c, *op);
                if (result == PubSubStartResult::Async) {
                    sig.ops++;
                    mark_active(c);
                    if (__builtin_expect(c->scatter_barrier(), false)) break;
                    continue;
                }
                finish_prebuilt(c, *op);
                // A CLIENT subcommand may have just armed or disarmed this lane, invalidating
                // the pass-local armed cache above. Ending the pass is the cheapest correct
                // answer: the next one re-reads it. One predicted-false test on a branch GET and
                // SET never enter.
                if (__builtin_expect(climon_armed_dirty_, false)) {
                    climon_armed_dirty_ = false;
                    break;
                }
                continue;
            }

            // Connection-local commands never reach a worker — the cheapest class, and the one most
            // easily wasted by routing it anyway.
            if ((spec->flags & CmdFlags::ConnLocal) ||
                ((spec->flags & CmdFlags::ConfigRoute) && !config_scatter)) {
                // SCRIPT/FUNCTION read and mutate state that in-flight EVAL/EVALSHA/FCALL
                // activations produce or consume, so they observe same-connection program order
                // through the ROB-head barrier the blocking lowering already uses. Everything
                // else keeps the parse-time answer. The barrier break runs FIRST so a barred op
                // retries from scratch before any lane hook fires.
                if (__builtin_expect((spec->flags & CmdFlags::OrderedLocal) != 0, false) &&
                    rob.in_flight() != 0)
                    break;
#if TOMO_SPLIT_BUILD  // the FLIP mutation form (tomokv-split)
                if (__builtin_expect((spec->flags & CmdFlags::FlipAsync) != 0, false) &&
                    op->argc() == 3) {
                    auto parse_count = [](Slice input, uint32_t& value) {
                        if (!input.n) return false;
                        uint64_t parsed = 0;
                        for (uint32_t i = 0; i < input.n; i++) {
                            if (input.p[i] < '0' || input.p[i] > '9') return false;
                            parsed = parsed * 10 + static_cast<uint32_t>(input.p[i] - '0');
                            if (parsed > UINT32_MAX) return false;
                        }
                        value = static_cast<uint32_t>(parsed);
                        return true;
                    };
                    uint32_t target_io = 0, target_ex = 0;
                    std::string error;
                    bool started =
                        parse_count(op->arg(1), target_io) && parse_count(op->arg(2), target_ex);
                    if (!started) {
                        error = "ERR FLIP io and ex must be unsigned integers";
                        srv_->flip_note_refused();
                    } else
                        started = srv_->flip_begin(target_io, target_ex, self_id, error);
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    flip_fingerprint_note(*spec, *op);
                    if (!started || srv_->flip_stage() == FlipStage::Idle) {
                        if (started)
                            reply_ok(op->sink());
                        else
                            reply_err(op->sink(), error.c_str());
                        op->state.store(OpState::Done, std::memory_order_release);
                        rob.publish();
                        enqueue_serve(c);
                        mark_active(c);
                        continue;
                    }
                    flip_client_ = c;
                    flip_op_id_ = rob.dispatch_id();
                    flip_epoch_local_ = srv_->flip_epoch();
                    rob.publish();  // sole unfinished op on the coordinator connection
                    mark_active(c);
                    break;
                }
#endif
                // DEBUG SLEEP orders behind older replies, then retains its ROB slot while
                // every worker rendezvouses and pauses. Other DEBUG forms use their own handler path.
                if (__builtin_expect((spec->flags & CmdFlags::DebugSleep) != 0, false)) {
                    if (prepare_long_yield_diagnostic(op)) goto ordinary_shard_ready;
                    if (op->argc() == 2 && op->arg(1).eq_icase("rehash-state")) {
                        // This diagnostic reads mutable table counters. ConfigRoute normally
                        // executes on the connection's IO thread, even though it passes shard 0
                        // to the handler. Dispatch to the real owner instead, using the ordinary
                        // queue/forwarding/publication path below. No read performs maintenance.
                        op->hash = 0;
                        op->shard = 0;
                        goto ordinary_shard_ready;
                    }
                    if (op->argc() == 3 && op->arg(1).eq_icase("sleep") && !rob.quiesced()) break;
                    uint64_t delay_us = 0;
                    const uint64_t slow_started =
                        __builtin_expect(slowlog_armed_, false) ? now_ns() : 0;
                    DebugSleepResult sleep = debug_sleep_prepare(*srv_, *c, *op, delay_us);
                    if (sleep != DebugSleepResult::NotSleep) {
                        const int started =
                            sleep == DebugSleepResult::Deferred
                                ? debug_sleep_timer_start(c, rob.dispatch_id(), delay_us,
                                                          slow_started, slowlog_arm_)
                                : -1;
                        if (started == 0) break;  // another sleep owns the process-wide pause
                        if (started > 0) {
                            conn.advance_parse(consumed);
                            self_->note_command(spec->id);
                            flip_fingerprint_note(*spec, *op);
                            rob.publish();
                            c->set_blocked(true);
                            // As with WAIT, retirement releases the barrier only after the timer's
                            // reply has been staged and the ROB becomes quiescent.
                            barrier_arm(c, BarrierOwner::Sleep);
                            mark_active(c);
                            break;
                        }
                        if (sleep == DebugSleepResult::Deferred)
                            reply_err(op->sink(), "ERR out of memory");
                        if (__builtin_expect(slowlog_armed_, false)) {
                            timespec wall{};
                            ::clock_gettime(CLOCK_REALTIME, &wall);
                            slowlog_recorder(
                                self_id, c->id(), *op, now_ns() - slow_started,
                                static_cast<int64_t>(wall.tv_sec) * 1000 + wall.tv_nsec / 1000000,
                                slowlog_arm_, true, slow_started);
                        }
                        conn.advance_parse(consumed);
                        self_->note_command(spec->id);
                        flip_fingerprint_note(*spec, *op);
                        op->state.store(OpState::Done, std::memory_order_release);
                        rob.publish();
                        enqueue_serve(c);
                        mark_active(c);
                        continue;
                    }
                }
                // An unsatisfied WAIT has no shard work, but Redis keeps the connection parked
                // until its deadline (zero means forever). Publish an unfinished ROB slot and let
                // this connection's IO owner complete it. MULTI does not enter this branch: its
                // IoLocal child calls cmd_wait at retirement and receives :0 immediately.
                if (__builtin_expect((spec->flags & CmdFlags::DeferredLocal) != 0, false)) {
                    uint64_t timeout_ms = 0;
                    const uint64_t latency_started =
                        __builtin_expect(srv_->latency_tracking(), false) ? latency_tracking_start()
                                                                          : 0;
                    const WaitCommandResult wait = server_tail_prepare_wait(*op, timeout_ms, c);
                    if (wait == WaitCommandResult::Unsatisfied) {
                        // Pending slices participate in CONFIG no's discard. Do not
                        // retain an old probe duration in the parked timer itself.
                        if (latency_started) latency_tracking_part(self_id, *op, latency_started);
                        if (!deferred_timer_start(c, rob.dispatch_id(), DeferredTimerKind::WaitZero,
                                                  timeout_ms, 0, slowlog_arm_)) {
                            if (latency_started) latency_tracking_forget(*op);
                            reply_err(op->sink(), "ERR out of memory");
                        } else {
                            conn.advance_parse(consumed);
                            self_->note_command(spec->id);
                            flip_fingerprint_note(*spec, *op);
                            rob.publish();
                            c->set_blocked(true);
                            // Released by the quiescence backstop, not here: a parked WAIT's own
                            // completion (deferred_timer_pass) fires before its op retires, and
                            // dropping the barrier there would let younger frames parse ahead of
                            // the WAIT reply's staging. BarrierOwner::Wait identifies
                            // this claim until retirement makes the ROB quiescent.
                            barrier_arm(c, BarrierOwner::Wait);
                            mark_active(c);
                            break;
                        }
                    } else if (wait == WaitCommandResult::Immediate) {
                        server_tail_reply_wait(*op, c);
                    }
                    // Error already carries its exact validation reply. Immediate already carries
                    // :0. Both retire through the ordinary local completion path below.
                    latency_tracking_finish(self_id, *op, latency_started);
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    flip_fingerprint_note(*spec, *op);
                    op->state.store(OpState::Done, std::memory_order_release);
                    rob.publish();
                    enqueue_serve(c);
                    mark_active(c);
                    continue;
                }
                // RESET clears this lane's connection state (monitor mode, tracking registration,
                // CLIENT REPLY mode) before the ordinary handler writes +RESET. One predicted-
                // false flag test on a word the dispatcher already holds, on an already-cold
                // command class -- no name comparison, and nothing on the ordinary path.
                if (__builtin_expect((spec->flags & CmdFlags::Climon) != 0, false))
                    climon_reset_client(c, *op);
                conn.advance_parse(consumed);
                self_->note_command(spec->id);
                flip_fingerprint_note(*spec, *op);
                command_set_local_context(c, self_);
                snapshot_bind_io(self_, &ring_);
                const bool acl_command = __builtin_expect(op->cmd_name().eq_icase("acl"), false);
                const uint64_t slow_started =
                    __builtin_expect(slowlog_armed_, false) ? now_ns() : 0;
                {
                    auto wb_slow = wb_slow_scope(spec->wb_class() == wblat::Heavy);
                    if (acl_command)
                        acl_command_entry(*this, conn, *op);
                    else
                        spec->handler(srv_->shard(0), *op);
                }
                if (__builtin_expect(slowlog_armed_, false)) {
                    timespec wall{};
                    ::clock_gettime(CLOCK_REALTIME, &wall);
                    slowlog_recorder(
                        self_id, c->id(), *op, now_ns() - slow_started,
                        static_cast<int64_t>(wall.tv_sec) * 1000 + wall.tv_nsec / 1000000,
                        slowlog_arm_, true, slow_started);
                }
                snapshot_bind_io(nullptr, nullptr);
                command_set_local_context(nullptr, nullptr);
                op->state.store(OpState::Done, std::memory_order_release);
                rob.publish();
                enqueue_serve(c);
                mark_active(c);
                if (c->closing()) {
                    result = DispatchResult::Closed;
                    break;
                }
                if (acl_command) break;
                if (op->cmd_name().eq_icase("select") || op->cmd_name().eq_icase("reset")) break;
                if (__builtin_expect(climon_armed_dirty_, false)) {
                    climon_armed_dirty_ = false;
                    break;
                }
                continue;
            }

            // Phase 6: stamp owner hazards and lower blocking and cross-shard operations.
            // This command only needs an owner-local same-connection pending lookup when an older
            // cross-shard atomic group was already in flight. Set the immutable bit before the
            // current group increments the count, so a group never treats itself as a predecessor.
            if (c->has_atomic_group_io()) op->mark_atomic_hazard();
            // PIN THE READ CUT IN PROGRAM ORDER. Same-connection ops are prepared here, in the
            // order the client sent them, so a cut taken no later than here is monotone along the
            // connection for free -- which is exactly the property "a later reply may not be older
            // than an earlier one" needs and that sampling at EXECUTION cannot give. Writes are
            // excluded on purpose (see Op::read_cut_lo). The stamp shares a line reset() dirtied.
            // Blocking commands are excluded as well, and not for cost: a parked one is
            // re-prepared by blocking_resume_move() long after its arrival, so a cut pinned at
            // first dispatch would make the resumed read answer from before the write that woke
            // it. They need no cut anyway -- a blocking command is a whole-connection barrier
            // (it waits to be ROB head and stops the parse pass), so nothing younger on this
            // connection is even prepared until it has finished.
            // The one exception is XREAD's immediate form (the form that cannot park): it
            // answers in this pass like any read, so it joins the ordinary read cut/hold.
            immediate_stream = (spec->flags & CmdFlags::Blocking) &&
                (spec->flags & CmdFlags::StreamRoute) && !blocking_wants_dispatch(*op);
#ifndef TOMO_STRICT_NC_CUT
            if constexpr (!Strict || kStrictBuild)
#endif
            {
#ifdef TOMO_TORNREG_OFF
            // Keep independent scatter/script and local-read cuts and holds intact.
            if (read_local_eligible ||
                (spec->flags & (CmdFlags::AllShards | CmdFlags::MultiShard |
                                CmdFlags::ConfigRoute | CmdFlags::ScriptRoute)))
#endif
            if (!(spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) &&
                (__builtin_expect(!(spec->flags & CmdFlags::Blocking) || immediate_stream, true))) {
                if (__builtin_expect(
#ifdef TOMO_TORNREG_PER_READ
                        true,
#else
                        !pass_hold,
#endif
                        false) && rob.in_flight() != 0) [[unlikely]] {
                    auto& hold = rob.plain_hold();
                    pass_read_cut = scatter_pool_.plain_hold_begin(
                        *srv_, hold, pass_read_cut, static_cast<uint16_t>(rob.dispatch_id()),
                        pass_hold_bucket, self_id);
                    pass_hold_end = pass_hold_bucket == 1 ? hold.a_end : hold.b_end;
                    pass_hold = true;
                }
                op->set_read_cut(pass_read_cut);
                if (immediate_stream) srv_->s1a_note(self_id, 0);
            }
            }

            if (spec->flags & CmdFlags::Blocking) [[unlikely]] {
                // Only forms that may park need blocking lowering and its connection barrier.
                if (immediate_stream)
                    goto nonblocking_dispatch;
                // A blocking command is a connection barrier, including against older frames.
                // Waiting to issue it until the ROB head preserves same-connection program order
                // without teaching the owner registry about younger operations.
                if (rob.in_flight() != 0) break;
                BlockingDispatch dispatch;
                const BlockingPrepare prepared =
                    blocking_prepare(*srv_, *c, *op, rob.dispatch_id(), dispatch);
                if (prepared == BlockingPrepare::Error) {
                    conn.advance_parse(consumed);
                    finish_prebuilt(c, *op);
                    continue;
                }
                uint32_t needed[kMaxThreads] = {};
                for (uint32_t i = 0; i < dispatch.nshards; i++) {
                    const int32_t sid = blocking_dispatch_shard(dispatch, i);
                    needed[srv_->worker_of_shard(sid)]++;
                }
                bool room = true;
                for (uint32_t tid = 0; tid < srv_->nthreads(); tid++) {
                    if (needed[tid] && task_free_slots(srv_->thread(tid)) < needed[tid]) {
                        room = false;
                        break;
                    }
                }
                if (!room) {
                    blocking_destroy_unpublished(dispatch.state);
                    capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                    break;
                }
                const uint64_t op_id = rob.dispatch_id();
                op->attach_blocking_state(dispatch.state);
                blocking_start(dispatch.state, dispatch.nshards);
#if TOMO_STRICT_BUILD
                if constexpr (Fused) order::mark_barrier(*op);
#endif
                rob.publish();
                for (uint32_t i = 0; i < dispatch.nshards; i++) {
                    const int32_t sid = blocking_dispatch_shard(dispatch, i);
                    const uint32_t tid = srv_->worker_of_shard(sid);
                    ThreadCtx& owner = srv_->thread(tid);
                    const Task task{c, op_id, sid, reinterpret_cast<ScatterState*>(dispatch.state)};
                    if (!post_task_quiet(owner, task)) std::abort();
                    if (!touched_[tid]) {
                        touched_[tid] = true;
                        touched_list_[ntouched_++] = tid;
                    }
                }
                self_->note_command(spec->id);
                flip_fingerprint_note(*spec, *op);
                conn.advance_parse(consumed);
                sig.ops++;
                c->set_blocked(true);
                // The Blocking owner spans the WHOLE parked lifetime, including the move scatter
                // blocking_resume_move() converts this op into: that conversion reuses the ROB
                // slot and inherits this claim rather than taking a second one, so exactly one
                // acquire is matched by exactly one release in blocking_retire() OR
                // blocking_scatter_retire(), whichever of the two exits runs.
                barrier_arm(c, BarrierOwner::Blocking);
                // TEST HOOK (DEBUG BARRIER-HOLD): pin a SECOND owner on this connection so the
                // blocking release has something to fail to drop. The geometry it manufactures is
                // unreachable in production -- which is exactly why it has to be injected.
                //
                // Armed THROUGH barrier_arm on purpose, so this is the positive control for
                // barrier_owner_overlaps as well: with the latch on, every blocking dispatch adds
                // exactly one overlap, which is what proves the counter can count. The production
                // assertion (overlaps == 0) is then read from a phase where the latch is off, and
                // means something, instead of being a number nothing was ever able to move.
                if (__builtin_expect(srv_->debug_barrier_hold_armed(), false))
                    barrier_arm(c, BarrierOwner::Debug);
                mark_active(c);
                break;
            }

        nonblocking_dispatch:
            // Ordinary single-key commands never enter the scatter engine. Keep xshard_prepare's
            // own classification guard for its other callers, but avoid paying the cross-TU call
            // just to discover that GET/SET have none of the three scatter-routing flags.
            if constexpr (Fused)
                if (read_local_enabled && read_local_mget_candidate && read_local_eligible) {
                    if constexpr (Strict && !kStrictBuild) {
                        if (head_candidate) {
                            head_candidate = false;
                            if (rob.in_flight() == 0 && c->nothing_to_write()) {
                                auto& fb = c->fill_buf();
                                op->direct = fb.data();
                                op->direct_cap = static_cast<uint32_t>(fb.cap());
                            }
                        }
                        if (wb_group_policy()) wblat::route(*c, *op, rob.dispatch_id(), self_id);
#ifdef TOMO_CORE_CONCURRENCY_TEST
                        if (test_strict_before_inline_) test_strict_before_inline_(*op);
#endif
                        read_local_fallback_reason = fused_executor_->strict_local_read(*op);
                        if (read_local_fallback_reason == ReadLocalFallbackReason::None) {
                        op->state.store(OpState::Done, std::memory_order_release);
                        rob.publish();
                        enqueue_serve(c);
                        conn.advance_parse(consumed);
                        sig.ops++;
                        flip_fingerprint_note(*spec, *op);
                        mark_active(c);
                        continue;
                        }
                        read_local_eligible = false;
                    } else {
                    goto ordinary_dispatch;
                    }
                }
            if (!(spec->flags &
                  (CmdFlags::AllShards | CmdFlags::MultiShard | CmdFlags::ConfigRoute)))
                goto ordinary_dispatch;
            {
                ScatterDispatch scatter_dispatch;
#if !TOMO_STRICT_BUILD
                // The strict parser waits for unfinished operations between
                // frames, so it cannot batch a run of atomic MSETs here.
                if constexpr (!Strict) scatter_dispatch.buffered_suffix = pos < pass_rlen;
#endif
                auto scatter_prepared = xshard_prepare(
                    *srv_, *op, scatter_pool_, self_id, c->id(), scatter_dispatch, false, c);
#if !TOMO_STRICT_BUILD
                if constexpr (!Strict) {
                    if (scatter_prepared == ScatterPrepare::BatchWait) [[unlikely]] {
                        // Leave this frame intact. MSET needs no snapshot slot, so
                        // don't also park it behind script_window_resume's cut gate.
                        c->hold_batch();
                        capacity_wait_join(c);
                        if (c->capacity_wait()) break;
                        // FIFO allocation failed. No work was published or reserved.
                        // Fall back once to the ordinary BUGS9 waiver immediately.
                        scatter_dispatch.buffered_suffix = false;
                        scatter_prepared = xshard_prepare(
                            *srv_, *op, scatter_pool_, self_id, c->id(), scatter_dispatch, false, c);
                    }
                }
#endif
                pass_read_cut = std::max(pass_read_cut, scatter_pool_.confirmed_snapshot_cut());
                if (scatter_prepared == ScatterPrepare::Error) [[unlikely]] {
                    conn.advance_parse(consumed);
                    finish_prebuilt(c, *op);
                    if constexpr (Fused)
                        if (read_local_enabled && read_local_mget_candidate &&
                            read_local_fallback_reason != ReadLocalFallbackReason::None)
                            self_->read_local_stats().note_fallback(read_local_fallback_reason,
                                                                    true);
                    continue;
                }
                if (scatter_prepared == ScatterPrepare::Backpressure) [[unlikely]] {
                    // Leave this frame unconsumed and retry it when a window slot retires. TCP framing
                    // naturally keeps younger frames behind it; no ROB-quiescence barrier is needed.
                    c->set_atomic_backpressure(true);
                    if (!srv_->atomic_can_admit(self_id)) capacity_wait_join(c);  // BUGS9
                    break;
                }
                if (scatter_prepared == ScatterPrepare::Ready) [[likely]] {
                    // scatter_dispatch.barrier covers second-wave scatters and all-shard commands.
                    // Second-wave owner tasks originate on an EX producer channel
                    // (publish_phase2 destination installs, LMPOP/ZMPOP
                    // retries, or script apply), while ordinary tasks originate on this IO channel.
                    // ThreadCtx::drain_tasks visits producer channels by ID: without this wait an
                    // older ordinary op could run after the second wave and answer from after a
                    // store it precedes. Same-connection ordering is required on both sides.
                    //
                    // Wait for the ROB head before starting the scatter, leave its frame unconsumed while
                    // waiting, and arm the barrier against younger frames after publication. Plain
                    // single-wave scatters such as MGET, MSET/DEL groups and direct RENAME post every
                    // task from this IO and do not need this barrier.
                    if (scatter_dispatch.barrier && rob.in_flight() != 0) [[unlikely]] {
                        xshard_abandon_unpublished(scatter_dispatch.state, scatter_pool_, self_id);
                        break;
                    }
                    // Read-only/plain scatters keep the compact V3 dispatch arm. Constructing route and
                    // bundle arrays for MGET added work without helping its already-cheap individual
                    // queue stores. Atomic writes take the bundled arm below, where fan-out dominates.
                    if (!scatter_dispatch.atomic_write) {
                        // The demand array is a zero-on-entry member and the participant list is
                        // uninitialised stack, so neither the 512-byte zero-init nor the walk over
                        // every configured thread happens here. A 2-key cross-shard read touches two
                        // owners whether the server runs 4 threads or 128.
                        uint32_t* const needed = dispatch_needed_;
                        uint32_t participants[kMaxThreads];
                        uint32_t nparticipants = 0;
                        for (uint32_t i = 0; i < scatter_dispatch.nshards; i++) {
                            const int32_t sid = xshard_dispatch_shard(scatter_dispatch, i);
                            const uint32_t tid = srv_->worker_of_shard(sid);
                            if (needed[tid]++ == 0) participants[nparticipants++] = tid;
                        }
                        bool room = true;
                        for (uint32_t p = 0; p < nparticipants; p++) {
                            const uint32_t tid = participants[p];
                            if (task_free_slots(srv_->thread(tid)) < needed[tid]) {
                                room = false;
                                break;
                            }
                        }
                        // Restore the zero-on-entry invariant before EVERY exit from this arm.
                        for (uint32_t p = 0; p < nparticipants; p++) needed[participants[p]] = 0;
                        if (!room) {
                            xshard_abandon_unpublished(scatter_dispatch.state, scatter_pool_,
                                                       self_id);
                            capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                            break;
                        }
                        const uint64_t op_id = rob.dispatch_id();
                        op->attach_scatter_state(scatter_dispatch.state);
#if TOMO_STRICT_BUILD
                        if constexpr (Fused) if (scatter_dispatch.barrier) order::mark_barrier(*op);
                        // PFCOUNT's SnapshotWrite is a cache refresh, not an order write.
                        TOMO_ASSERT_SALT(scatter_dispatch.barrier || !(spec->flags & CmdFlags::Write), 1);
#endif
                        rob.publish();
                        pass_hold_end = rob.dispatch_id();
                        for (uint32_t i = 0; i < scatter_dispatch.nshards; i++) {
                            const int32_t sid = xshard_dispatch_shard(scatter_dispatch, i);
                            const uint32_t tid = srv_->worker_of_shard(sid);
                            ThreadCtx& owner = srv_->thread(tid);
                            const Task task{c, op_id, sid, scatter_dispatch.state};
                            if (!post_task_quiet(owner, task)) std::abort();
                            if (!touched_[tid]) {
                                touched_[tid] = true;
                                touched_list_[ntouched_++] = tid;
                            }
                        }
                        self_->note_command(spec->id);
                        flip_fingerprint_note(*spec, *op);
                        conn.advance_parse(consumed);
                        sig.ops++;
                        if constexpr (Fused)
                            if (read_local_enabled && read_local_mget_candidate &&
                                read_local_fallback_reason != ReadLocalFallbackReason::None) {
                                self_->read_local_stats().note_fallback(read_local_fallback_reason,
                                                                        true);
                            }
                        head_candidate = false;
                        if (scatter_dispatch.barrier) barrier_arm(c, BarrierOwner::Scatter);
                        mark_active(c);
                        continue;
                    }

                    if (!dispatch_atomic_scatter(c, *op, scatter_dispatch)) {
                        capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                        break;
                    }
                    self_->note_command(
                        spec->id);  // one public command, not one count per shard task
                    flip_fingerprint_note(*spec, *op);
                    conn.advance_parse(consumed);
                    sig.ops++;
                    head_candidate = false;
                    if (scatter_dispatch.barrier) barrier_arm(c, BarrierOwner::Scatter);
                    mark_active(c);
                    continue;
                }
            }

        ordinary_dispatch:
            // The ordinary key position is registry metadata. Container children and the other
            // special routes refine it in the CursorShard hook below.
            if (spec->flags & CmdFlags::CursorShard) {
                if (!command_prepare_scan_route(*srv_, *op, self_->id(), c->id())) {
                    conn.advance_parse(consumed);
                    finish_prebuilt(c, *op);
                    continue;
                }
            } else if (spec->flags & CmdFlags::RandomShard) {
                uint64_t random = next_random();
                uint32_t start = static_cast<uint32_t>(random % srv_->nshards());
                uint32_t chosen = start;
                for (uint32_t n = 0; n < srv_->nshards(); n++) {
                    const uint32_t candidate = (start + n) % srv_->nshards();
                    if (srv_->shard(static_cast<int32_t>(candidate)).published_size()) {
                        chosen = candidate;
                        break;
                    }
                }
                op->hash = random;
                op->shard = static_cast<int32_t>(chosen);
            } else {
                if (!read_local_point_prehashed) {
                    op->hash = FlatStore::hash_key(op->arg(static_cast<uint32_t>(spec->first_key)));
                    op->shard = srv_->router().shard_of(op->hash);
                }
            }

        ordinary_shard_ready:
            if constexpr (Fused) {
                if (read_local_enabled && read_local_commit_at_ordinary) {
                    // prepare() reserved the selected reads and this operation before any stateful
                    // parser hook. Publish the reads first; the retained current credit makes the
                    // ordinary owner append below infallible and preserves SPSC FIFO.
                    if (read_local_demotion->active() && !read_local_write_hazard) {
                        rob.extend_current_read_local_owner();
                    }
                    read_local_demotion->commit_reads();
                }
                // The shared classifier sets this exactly for armed GET/MGET. No intervening
                // path changes spec; reuse that result instead of testing its flags again.
                if (read_local_enabled && __builtin_expect(read_local_eligible_decided, false)) {
                    if (read_local_eligible) {
                        if (head_candidate) {
                            head_candidate = false;
                            if (rob.in_flight() == 0 && c->nothing_to_write()) {
                                SmallBuf<kWbufInline>& fb = c->fill_buf();
                                op->direct = fb.data();
                                op->direct_cap = static_cast<uint32_t>(fb.cap());
                            }
                        }
                        const uint64_t op_id = rob.dispatch_id();
                        if (wb_group_policy()) wblat::route(*c, *op, op_id, self_id);
                        if constexpr (Strict && !kStrictBuild) {
    #ifdef TOMO_CORE_CONCURRENCY_TEST
                        if (test_strict_before_inline_) test_strict_before_inline_(*op);
#endif
                        read_local_fallback_reason = fused_executor_->strict_local_read(*op);
                            if (read_local_fallback_reason == ReadLocalFallbackReason::None) {
                        op->state.store(OpState::Done, std::memory_order_release);
                        rob.publish();
                        enqueue_serve(c);
                        conn.advance_parse(consumed);
                        sig.ops++;
                        flip_fingerprint_note(*spec, *op);
                        mark_active(c);
                        continue;
                            }
                            read_local_eligible = false;
                        } else {
                        op->mark_read_local();
                        // Every hash read_local_command_touches_hash(*op, .) can match must enter
                        // the pending filter here (GET: op->hash; MGET: the keys hashed above).
                        // A point read reports exactly one, so it sets that word directly instead
                        // of merging a summary whose other three words it had just zeroed.
                        if (read_local_mget_candidate)
                            rob.mark_current_read_local(op_id, read_local_pending_keys);
                        else
                            rob.mark_current_read_local_hash(op_id, op->hash);
                        if (read_local_mget_candidate) rob.arm_current_local_mget_fence();
                        rob.publish();
                        pass_hold_end = rob.dispatch_id();
                        // Room was proved by local_read_lane_has_room(read_local_lane_demand)
                        // above for this very op (run extension at the top of the frame, run head
                        // in the gate chain); nothing between there and here consumes lane room.
                        fused_executor_->enqueue_local_read(c, op_id, read_local_lane_demand);
                        conn.advance_parse(consumed);
                        sig.ops++;
                        flip_fingerprint_note(*spec, *op);
                        mark_active(c);
                        read_local_batch = !read_local_mget_candidate;
                        // Fill at most the fused IFID quantum; intervening ordinary frames
                        // simply end this run. MGET holds a one-command cut fence until local
                        // validation or irrevocable owner demotion, so stop this parse pass now.
                        if (read_local_mget_candidate) break;
                        continue;
                        }
                    }
                }
            }

            // Phase 7: publish an ordinary owner task, rolling back a refused queue push.
            const uint32_t worker_id = srv_->worker_of_shard(op->shard);
            ThreadCtx& worker = srv_->thread(worker_id);
            if constexpr (Fused) {
                if (spec->id == g_hot_command_specs.set->id && op->arg(2).n > kEmbedThreshold &&
                    worker_id != self_id &&
                    !read_local_enabled)
                    l4prebuild_prepare_set(*op);
            }

            // Publish the ROB slot before posting the task. Otherwise an owner could complete
            // and notify before dispatch_ includes the operation; a consumer could spend that
            // notification on an apparently empty ROB and leave the reply stranded.
            //
            // Direct replies require a ROB head and an empty fill buffer. Check only the first
            // dispatch of a pass: later dispatches cannot qualify, and in_flight() reads flush_,
            // a cache line written by reply retirement. The worker may format the eligible reply
            // in the supplied fill-buffer region.
            if (head_candidate) {
                head_candidate = false;
                if (rob.in_flight() == 0 && c->nothing_to_write()) {
                    SmallBuf<kWbufInline>& fb = c->fill_buf();
                    op->direct = fb.data();
                    op->direct_cap = static_cast<uint32_t>(fb.cap());
                }
            }
            if (!wb_group_policy())
            op->wb_latency_sample = wb_config_.policy == 1 && wb_config_.complete_wait_us < 0 &&
                command_length_class(*spec) != CommandLengthClass::Long;
            Task t{c, rob.dispatch_id(), -1, nullptr};
            r7::parser_stamp(t, *spec, *op, *learning);
#if TOMO_STRICT_BUILD
            uint64_t strict_saved_nb = order::none;
            if constexpr (Fused) strict_saved_nb = order::publish_nb(*c, *op, false, srv_->atomic_snapshot());
#endif
            rob.publish();
            bool posted = false;
            if constexpr (Fused) {
                if (read_local_enabled && read_local_demotion->current_reserved()) {
                    read_local_demotion->post_current(t, worker_id);
                    posted = true;
                }
            }
            if (!posted) {
                // Fresh ordinary dispatch has no earlier owner or formed group.
                // Reuse the live Op/worker id instead of resolving the ROB again
                // through the scatter/retry routing wrapper.
                if (wb_group_policy()) wblat::route_first(*op, worker_id);
                posted = worker.post_task_quiet(self_id, t, sig);
            }
            if (!posted) {
#if TOMO_STRICT_BUILD
                if constexpr (Fused) order::rollback_nb(*c, *op, strict_saved_nb);
#endif
                rob.unpublish();  // a refused push must leave NO trace -- including in the ROB
                capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                if constexpr (Fused) l4prebuild_discard_set(*op);
                // A refused push leaves both the ROB publication frontier and parse cursor untouched.
                // Consuming bytes without queuing an operation would lose its reply. Leave this frame
                // for a later parse pass after the owner inbox has room.
                break;
            }
                        if (t.shard == ~int32_t{2} && (spec->flags & CmdFlags::Readonly) &&
                !(spec->flags & (r7::kExReorderSpecial | CmdFlags::Write | CmdFlags::SnapshotWrite)))
                c->reorder_mark_long(t.op_id);
            pass_hold_end = rob.dispatch_id();
#ifdef TOMO_CORE_CONCURRENCY_TEST
            if (test_owner_publication_) test_owner_publication_(t);
#endif
            if constexpr (Fused) {
                // Count only after the owner task is irrevocably queued. A refused SPSC push
                // unpublishes and reparses this frame; charging before it would double-count and
                // could report a fallback for a retry that later takes the local lane.
                if (read_local_enabled &&
                    read_local_fallback_reason != ReadLocalFallbackReason::None) {
                    self_->read_local_stats().note_fallback(read_local_fallback_reason,
                                                            read_local_mget_candidate);
                    if (spec->flags & CmdFlags::ReadLocalHash)
                        self_->read_local_hash_stats().note_fallback(read_local_fallback_reason);
                }
            }
            conn.advance_parse(consumed);
            sig.ops++;
            flip_fingerprint_note(*spec, *op);
            touch_worker(worker_id);
            mark_active(c);
        }
        {
            // Phase 8: notify each touched owner once and finish the pass fingerprint.
            if (pass_hold)
                ScatterArenaPool::plain_hold_cover(rob.plain_hold(), pass_hold_bucket,
                                                   static_cast<uint16_t>(pass_hold_end));
            // One notify per worker per parse pass, not per op. The pushes above are already
            // visible in the queues; this publishes the "look here" bit and pays the wake decision
            // once.
            for (uint32_t i = 0; i < ntouched_; i++) {
                const uint32_t wkr = touched_list_[i];
                touched_[wkr] = false;
                srv_->thread(wkr).flush_task_notify(self_id, ring_, sig);
            }
            ntouched_ = 0;
        }
        flip_fingerprint_finish_pass();
        return result;
    }

bool  IoLoop::r7_fused_demote_local_read_batch(
        Client* client, const uint64_t* probed, const ReadLocalFallbackReason* fallbacks,
        uint32_t probed_count, uint32_t& demoted) {
    if (!r7::shadow_available())
        return fused_demote_local_read_batch(client, probed, fallbacks, probed_count, demoted);

    TOMO_R7_PATH();
        r7_ReadLocalDemotionPlan plan;
        if (!plan.prepare(*this, client, 0, false, -1, ReadLocalFallbackReason::ContextOwnerKey,
                          false, probed, fallbacks, probed_count))
            return false;
        demoted = plan.read_count();
        if (!demoted) std::abort();
        plan.commit_reads();
        (void)flush_ifid_posts();
        return true;
    }

void IoLoop:: run_fused_reordered() {
    if (!fused_executor_) std::abort();
    const bool has_unix =
        unix_listen_fd_ >= 0 || (srv_->cfg().unixsocket && *srv_->cfg().unixsocket) ||
            srv_->cfg().accept_balance != 0;
    auto run = [&] {
        if (epoll_) {
            if (tls_context_) {
                if (has_unix)
                    r7_run_loop<true, true, true, true>();
                else
                    r7_run_loop<false, true, true, true>();
            } else {
                if (has_unix)
                    r7_run_loop<true, false, true, true>();
                else
                    r7_run_loop<false, false, true, true>();
            }
            return;
        }
        if (tls_context_) {
            if (has_unix)
                r7_run_loop<true, true, false, true>();
            else
                r7_run_loop<false, true, false, true>();
        } else {
            if (has_unix)
                r7_run_loop<true, false, false, true>();
            else
                r7_run_loop<false, false, false, true>();
        }
    };
    // Fused owner-batch prefetch is independent of the ordinary IO loop.
    // This thread's owner turns run CONFIG fragments; they apply maxmemory through this binding.
    const FusedExLoop::MemoryConfigBinding memory_config_binding(fused_executor_);
    run();
}

namespace {
void  pin_fused_thread(int cpu) {
    if (cpu < 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}
}

static int  run_fused_server_reordered(
    Server& srv, const SnapshotLoadPlan* aof_base_plan,
    const std::vector<std::unique_ptr<AofReplayPlan>>& aof_plans, const SnapshotLoadPlan* load_plan,
    TlsContext* tls_context, LateUnixListener& unix_listener,
    ShutdownReportFinalLine& final_report) {
    // Phase 1: allocate loop lifetimes and the stop-aware boot rendezvous.
    const Config& cfg = srv.cfg();
    const uint32_t nthreads = srv.nthreads();
    print_boot_presentation(srv);

    std::vector<std::thread> pool;
    std::vector<IoLoop> ios(nthreads);
    std::vector<FusedExLoop> executors(nthreads);
    // Every parked worker reports either readiness or giving up. Waits and
    // phase advances observe stop, so shutdown during recovery cannot leave
    // main waiting for a readiness arrival from a worker that has exited.
    FusedBootGate boot(nthreads);
    // The Unix owner is placement().ifid_threads().front() with a configured unixsocket,
    // UINT32_MAX otherwise. Read Server's field so the listener attach point and the
    // LB/FLIP exclusions on unix_owner_tid_ cannot drift.
    const uint32_t unix_owner = srv.unix_owner_tid();
    auto report_graceful_shutdown = [&] {
        srv.snapshot().cancel_after_join(srv);
        if (srv.read_local_enabled()) {
            // Joined fused readers cannot run another grace callback. Empty their private
            // retirement queues and disarm every store hook before taking the immutable report;
            // the subsequent atomic-record drain may detach more than a bounded callback list.
            for (FusedExLoop& executor : executors) executor.read_local_shutdown_drain();
            for (uint32_t sid = 0; sid < srv.nshards(); sid++)
                srv.shard(static_cast<int32_t>(sid)).store().configure_read_local(false, {});
        }
        // All owners and readers are quiescent. Release pending-entry references before IoLoop
        // destruction, then return their deferred ScatterState arenas to the correct IO-owned
        // pools. Server normally outlives those pools, so leaving this to FlatStore destructors
        // would leak the retained arenas.
        IoLoop::shutdown_release_abandoned_script_pins(srv);
        for (uint32_t sid = 0; sid < srv.nshards(); sid++)
            srv.shard(static_cast<int32_t>(sid)).store().atomic_shutdown_release_records();
        for (IoLoop& io : ios) io.reap_atomic_deferred();
        ShutdownReport report = collect_shutdown_report(srv, ios);
        print_shutdown_report_human(report);
        final_report.arm(std::move(report));
        acl_shutdown();
    };

    // Phase 2: recover each worker's shards, wire its loops and await activation.
    for (uint32_t tid = 0; tid < nthreads; tid++)
        // Runs only on tid; owns its ring/persistence guards and borrows the
        // enclosing arrays until join. Arrival publishes initialization through
        // boot's mutex. Failure reports once and unwinds on this issuer thread.
        pool.emplace_back([&, tid] {
            DatabaseMap::WorkerLifetime database_worker(srv.databases(), tid);
            IoLoop::ShutdownOnIssuer shutdown_io{ios[tid]};
            SnapshotManager::WorkerLifetime snapshot_worker(srv.snapshot(), srv.thread(tid));
            AofManager::WorkerLifetime persistence_worker(srv.aof(), tid);
            if (cfg.pin_threads) pin_fused_thread(srv.placement().cpu_of_thread(tid));
            ThreadCtx& self = srv.thread(tid);
            self.latch_placement(srv.topo());
            bind_thread_arena();
            multi_bind_retry_lane(srv, tid);
            bool ok = self.init_task_inbox_local_fused();
            if (ok) ok = executors[tid].init(&srv, &self, true);
            std::string local_error;
            if (ok && aof_base_plan)
                ok = snapshot_load_owned(*aof_base_plan, srv, self, local_error);
            if (ok && !aof_plans.empty()) {
                for (const auto& plan : aof_plans) {
                    if (!aof_load_owned(*plan, srv, self, local_error)) {
                        ok = false;
                        break;
                    }
                }
            } else if (ok && load_plan) {
                ok = snapshot_load_owned(*load_plan, srv, self, local_error);
            }
            if (ok) ok = ios[tid].init(&srv, &self, cfg.bind_addr, cfg.port, -1, tls_context, true);
            if (ok)
                self.bind_io_role_hooks(
                    &ios[tid],
                    [](void* p) { return static_cast<IoLoop*>(p)->prepare_activation(); },
                    [](void* p) { static_cast<IoLoop*>(p)->cancel_prepared_activation(); });
            if (ok)
                self.bind_client_registration_hooks(
                    [](void* p, Client* client) {
                        return static_cast<IoLoop*>(p)->prepare_client_registration(client);
                    },
                    [](void* p, Client* client) {
                        static_cast<IoLoop*>(p)->cancel_client_registration(client);
                    });
            if (ok)
                self.bind_client_capacity_hook([](void* p, uint32_t incoming) {
                    return static_cast<IoLoop*>(p)->prepare_client_transfer_capacity(incoming);
                });
            if (ok) {
                executors[tid].activate_fused();
                ios[tid].bind_fused_executor(&executors[tid]);
                executors[tid].bind_fused_completion(&ios[tid], [](void* p, Client* client) {
                    static_cast<IoLoop*>(p)->fused_executor_completion(client);
                });
                if (srv.read_local_enabled())
                    executors[tid].bind_read_local_demotion(
                        &ios[tid], [](void* p, Client* client, const uint64_t* probed,
                                      const ReadLocalFallbackReason* fallbacks,
                                      uint32_t probed_count, uint32_t& demoted) {
                            return static_cast<IoLoop*>(p)->fused_demote_local_read_batch(
                                client, probed, fallbacks, probed_count, demoted);
                        });
                self.bind_fused_executor_hooks(
                    &executors[tid],
                    [](void* p) { return static_cast<FusedExLoop*>(p)->r7_fused_progress_pass(); },
                    [](void* p, SnapshotManager* manager) {
                        static_cast<FusedExLoop*>(p)->fused_snapshot_start(manager);
                    });
            }
            if (!boot.arrive_loaded(tid, ok, local_error)) return;
            if (!boot.wait_until_ready(tid, self.stop_flag())) return;
            if (!ios[tid].activate()) {
                boot.give_up(tid, "unified listener activation failed");
                return;
            }
            // A stop can race listener activation after wait_until_ready().
            // If main already moved the gate to Stopping, arrive_ready records gave_up
            // and returns false. If only the stop flag is set, wait_until_running records
            // the give-up instead. Either way main sees every worker report.
            if (!boot.arrive_ready(tid)) return;
            if (!boot.wait_until_running(tid, self.stop_flag())) return;
            self.publish_ready_role(Role::Ifid);
            ios[tid].run_fused_reordered();
            if (srv.read_local_enabled()) self.publish_read_local_parked(srv.read_local_epoch());
            self.publish_ready_role(Role::Idle);
        });

    // Phase 3: join failures or publish recovery completion before opening ports.
    auto stop_workers = [&] {
        for (uint32_t tid = 0; tid < nthreads; tid++)
            srv.thread(tid).stop_flag().store(true, std::memory_order_relaxed);
        boot.stop();
        srv.databases().join_workers(srv, pool);
    };
    if (!boot.wait_loaded(srv.shutting_down())) {
        stop_workers();
        const std::string error = boot.error();
        if (!error.empty()) std::fprintf(stderr, "persistence load failed: %s\n", error.c_str());
        const bool interrupted = srv.shutting_down().load(std::memory_order_relaxed);
        if (interrupted) report_graceful_shutdown();
        return interrupted ? 0 : 1;
    }
    srv.set_loading(false);
    if (srv.shutting_down().load(std::memory_order_relaxed)) {
        stop_workers();
        report_graceful_shutdown();
        return 0;
    }

    // Phase 4: probe TCP/TLS, transfer the Unix fd, then release the ready workers.
    const bool port_ok = probe_boot_listener(cfg, cfg.port, false, make_exclusive_boot_listener);
    const bool tls_port_ok =
        port_ok && probe_boot_listener(cfg, cfg.tls_port, true, make_exclusive_boot_listener);
    if (!port_ok || !tls_port_ok) {
        std::perror(port_ok ? "bind tls-port" : "bind");
        stop_workers();
        return 1;
    }
    std::string unix_error;
    if (!unix_listener.open(cfg.tcp_backlog, unix_error, cfg.unixsocketperm)) {
        std::fprintf(stderr, "%s\n", unix_error.c_str());
        stop_workers();
        return 1;
    }
    if (unix_listener.fd() >= 0) {
        if (!ios[unix_owner].attach_listener(unix_listener.fd())) {
            std::fprintf(stderr, "unix listener attach failed on t%u\n", unix_owner);
            stop_workers();
            return 1;
        }
        (void)unix_listener.release_fd();
    }
    if (!boot.advance_ready(srv.shutting_down()) || !boot.wait_ready(srv.shutting_down()) ||
        !boot.advance_running(srv.shutting_down())) {
        stop_workers();
        const std::string error = boot.error();
        if (!error.empty()) std::fprintf(stderr, "unified boot failed: %s\n", error.c_str());
        const bool interrupted = srv.shutting_down().load(std::memory_order_relaxed);
        if (interrupted) report_graceful_shutdown();
        return interrupted ? 0 : 1;
    }

    // Phase 5: announce the completed boot and monitor the running workers.
    // advance_running succeeded without observing a stop at the boot barrier.
    print_ready_listeners(cfg, unix_listener.bound());
    cfgfix_process_ready();
    srv.monitor_controllers();

    // Phase 6: join every issuer before reclaiming records and capturing the report.
    srv.databases().join_workers(srv, pool);
    // The unix socket file is unlinked by its RAII owner in main, for every return path.
    report_graceful_shutdown();
    return 0;
}
// END R7 GENERATED ENVELOPES
// clang-format on

// Main-thread choice before worker launch. Borrow all arguments through the
// chosen boot routine's join; that routine owns listener transfer and failure
// unwind. The selector adds no publication, wait or recovery step of its own.
int run_fused_server_selected(Server& srv, const SnapshotLoadPlan* aof_base_plan,
                              const std::vector<std::unique_ptr<AofReplayPlan>>& aof_plans,
                              const SnapshotLoadPlan* load_plan, TlsContext* tls_context,
                              LateUnixListener& unix_listener,
                              ShutdownReportFinalLine& final_report) {
    // Keep the boot selector outside the FIFO fused translation unit so priority
    // bodies and callbacks do not enter its unit-wide inlining budget.
    if (srv.cfg().reorder)
        return run_fused_server_reordered(srv, aof_base_plan, aof_plans, load_plan, tls_context,
                                          unix_listener, final_report);
    return run_fused_server(srv, aof_base_plan, aof_plans, load_plan, tls_context, unix_listener,
                            final_report);
}
}  // namespace tomo
