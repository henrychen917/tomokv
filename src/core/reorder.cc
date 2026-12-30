// Armed runtime selection, held inbox admission and generated role bodies.
// This translation unit isolates their compiler budget from the FIFO loops.
// Held inbox debt prevents shard/role hand-off; admission stays in connection
// order. tests/r7shadow_sync.py owns the protected envelopes,
// including the fused boot copied from genthread.cc; edit their source methods.
#include "../base/test_point.h"
#include "genthread.h"
#include "../persist/boot_recovery.h"
#include "fused_boot_gate.h"
#include "boot_support.h"
#include "shutdown_report.h"
#include "../net/unix_listener.h"
#include "ex_loop.h"
#include "io_loop.h"
#include "reorder.h"

namespace tomo {
// A cold capability predicate also supplies the exact-layout kind-A PAD control.
// Boot checks it once. The PAD changes this body to return false.
__attribute__((noipa)) bool /* TOMO_TOOL_BIND reorder_available */ reorder_available() {
    return true;
}
namespace /* TOMO_TOOL_BIND r7 */ r7 {
__attribute__((noipa)) bool /* TOMO_TOOL_BIND shadow_available */ shadow_available() {
    return true;
}
}

// INFO caller borrows nthreads live atomic counter rows, or passes nullptr for
// an empty inventory. Relaxed loads report totals without a coherent snapshot;
// append to the caller's string, aborting if the fixed row buffer truncates.
void append_reorder_info(std::string& body, const ModeScheduleStats* stats, uint32_t nthreads,
                         const r7::HeldOwner* held, const TimeShare* share) {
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
        "reorder_permuted_runs:%llu\r\nreorder_max_batch:%u\r\n"
        "reorder_held_admissions:%llu\r\nreorder_held_peak:%llu\r\n",
        static_cast<unsigned long long>(batches),
        static_cast<unsigned long long>(multi_client_runs),
        static_cast<unsigned long long>(permutations), largest_batch,
        static_cast<unsigned long long>(admissions), static_cast<unsigned long long>(peak));
    if (row_length < 0 || static_cast<size_t>(row_length) >= sizeof(row_buffer)) std::abort();
    body.append(row_buffer, static_cast<size_t>(row_length));
    if (!share) return;
    const int length = std::snprintf(row_buffer, sizeof(row_buffer),
                                     "reorder_time_share:%.2f\r\nreorder_time_share_steps:%llu\r\nreorder_medium_aside:%u\r\n",
                                     double(share->found.load(std::memory_order_relaxed)),
                                     static_cast<unsigned long long>(share->steps.load(std::memory_order_relaxed)),
                                     unsigned(share->answer.load(std::memory_order_relaxed)));
    body.append(row_buffer, static_cast<size_t>(length));
}

template <uint32_t BatchOps, bool IofusedPrivateQueue>
__attribute__((noinline)) uint32_t ExLoop::r7_drain_tasks(bool unmasked) {
    TOMO_R7_PATH();
    if (!r7::priority_enabled(srv_->cfg().reorder)) {
        return drain_tasks<BatchOps, IofusedPrivateQueue>(unmasked);
    }
    if (!r7::shadow_available()) return drain_tasks<BatchOps, IofusedPrivateQueue>(unmasked);
    static_assert(BatchOps == kGenthreadExBatchOps);
    if (auto* share = srv_->time_share())
        srv_->reorder_learning()->workers[self_->id()].table.apart(share->apart.load(std::memory_order_relaxed));
    return drain_round<IofusedPrivateQueue>(
        unmasked, false, [&](auto& batch, uint32_t n, bool alone) {
#ifdef TOMO_HELD_UNIT
            // Controls 7 and 16: every command of a gather is looked at once more, as one that runs alone.
            alone |= held_test_control_ == 7 || held_test_control_ == 16;
#endif
            if (!alone) [[likely]]
                return held_gather<IofusedPrivateQueue>(batch, n);
            for (uint32_t i = 0; i < n; ++i) {  // one
                auto& task = batch[i];
                if (!task.client || task.scatter || task.op_id == UINT64_MAX) continue;
                const auto& op = task.client->rob().at(task.op_id);
                if (op.spec && (task.shard < 0 || task.shard == op.shard))
                    r7::parser_stamp(task, *op.spec, op, owner_late(op));
            }
            held_batch<IofusedPrivateQueue>(batch, n);
        });
}

// Ordinary work, gathered. The driver has asked for the class of every command and compared it with
// what is held (RoundHooks::classifier). Nobody here looks at a command again: the gather runs exactly
// as in the loop without reordering, and all that reordering adds is these few words per gather.
template <bool IofusedPrivateQueue, size_t BatchOps>
void ExLoop::held_gather(Task (&batch)[BatchOps], uint32_t n) {
    auto& held = *srv_->held_owner(self_->id());
#ifdef TOMO_HELD_UNIT
    ++held_test_calls_;
    // Control 8: a second look at every command, which is what this path is there to avoid.
    if (held_test_control_ == 8)
        for (unsigned i = 0; i < n; ++i) {
            uint8_t rank;
            r7::candidate(batch[i], rank);
        }
#endif
    held.snapshot[r7::UniformBatches].store(++held.counts[r7::UniformBatches],
                                            std::memory_order_relaxed);
    if (held.size) held.counts[r7::ShortPassHeld] += n;
    // The commands of one connection lie next to each other, so two connections show at the ends.
    srv_->mode_schedule_stats(self_->id())
        .note_reorder(n, {batch[0].client != batch[n - 1].client, held.size != 0});
    exec_batch<IofusedPrivateQueue>(batch, n);
    if (auto* share = srv_->time_share(); share && !share->apart.load(std::memory_order_relaxed)) [[unlikely]]
        long_yield_mixed(*share, n);
}

// WHO HAS TO WAIT FOR A HELD READ. A connection keeps the order of commands that name the same key, and
// no other order (ARCHITECTURE.md). Without reordering the queue from its worker to the owner of the key
// keeps it: both commands arrive there, in the order sent. A held read has left that queue, so its owner
// takes over: whoever names its key, or may touch any key, runs behind it. A read that is set aside as well
// waits behind it in the queue of held reads, which begin in the order they came. Nobody waits in the parser,
// which does not know what is held. A command that reaches an owner over another way than this queue (the
// second wave of a store, a transaction, a flush) waits there until everything before it is finished,
// with and without reordering.
//
// An owner-wide barrier runs behind everything that was held when it came, any other command behind its own
// connection. While such a barrier waits, nothing more is held (HeldOwner::closed).
static bool held_owner_barrier(const Task& task) {
    if (!task.client || task.op_id == UINT64_MAX) return true;
    if (multi_task_tagged(task)) return !multi_task_connection_barrier(task);
    const auto* spec = task.client->rob().at(task.op_id).spec;
    return !spec || (spec->flags & (CmdFlags::Admin | CmdFlags::AllShards | CmdFlags::ConfigRoute |
                                    CmdFlags::PubSub));
}

// One key, after its database is stamped. Only the immutable bytes in a live ROB slot are borrowed.
static bool held_singleton(const Op& op) {
    return command_point_route(op) && !op.local_xshard() &&
           !(op.spec->flags & (r7::kExReorderSpecial | CmdFlags::AlwaysBroad));
}

// A read that this owner sets aside: it may take long, it names one key, and its order against atomic groups
// and the strict gate is settled. Asked when its lane comes to it, and again when its unit runs.
bool ExLoop::held_aside(const Op& op) const {
    if (!held_singleton(op) || op.has_blocking_state() || op.atomic_hazard() ||
        !round_inbox_open() || !(op.spec->flags & CmdFlags::Readonly) ||
        (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)))
        return false;
#if TOMO_STRICT_BUILD
    if ((op.ord_flags & (order::NB | order::Barrier)) || strict_has_gated() ||
        srv_->strict_iop().holds_armed())
        return false;
#endif
    if (!owner_late(op)) return false;
#ifdef TOMO_HELD_UNIT
    if (held_test_control_ == 21) return true;
#endif
    return !srv_->held_owner(self_->id())
                ->closed(srv_->fused_drain_budget(self_->id()).sweep->generation);
}

// `queue`: whether the command can wait among the held reads itself.
unsigned ExLoop::held_dependency(const Task& task, r7::HeldCounter& reason, bool queue) const {
    const auto& held = *srv_->held_owner(self_->id());
    reason = r7::BarrierAdmissions;
    if (!held.size) return r7::kHeldNil;
    if (held_owner_barrier(task)) return held.head;
    const auto first = held.first(task.client);
    if (first == r7::kHeldNil || multi_task_tagged(task)) return first;
    auto& op = task.client->rob().at(task.op_id);
    if (queue && !task.scatter && held_aside(op)) return r7::kHeldNil;
    // What names all the keys that it touches: a command by its arguments, a task of a command over
    // several owners those of its shards (one, or all that the command has here). No keys: it may touch any.
    const bool opaque = op.spec->flags & (r7::kExReorderSpecial | CmdFlags::AlwaysBroad);
    const bool part = task.scatter && !opaque && (op.spec->flags & CmdFlags::MultiShard);
    const auto keys = task.scatter || opaque ? XshardKeyPlan{} : command_keys(op);
    if (!part && !keys.key_count) return first;
    reason = r7::ForcedAdmissions;
    for (unsigned at = first; at != r7::kHeldNil; at = held.queue[at].client_next) {
        const Task& older = held.queue[at].task;
        if (older.op_id >= task.op_id) continue;  // it came later
        Op& prior = older.client->rob().at(older.op_id);
        if (!held_singleton(prior)) return at;
        if (part) {  // as for a parked predecessor. A held read has one key, so its shard is the one to look at.
            const int32_t shard = older.shard >= 0 ? older.shard : prior.shard;
            if (xshard_task_names(task, shard) &&
                xshard_tasks_share_key(older, prior, task, op, shard))
                return at;
            continue;
        }
        const auto named = command_key(prior, command_keys(prior), 0);
        for (uint32_t i = 0; i < keys.key_count; ++i)
            if (command_key(op, keys, i).key_eq(named)) return at;
    }
    return r7::kHeldNil;
}

bool ExLoop::force_held_head(const Task& task) {
    r7::HeldCounter reason;
    const auto slot = held_dependency(task, reason);
    if (slot == r7::kHeldNil) return false;
    auto& held = *srv_->held_owner(self_->id());
    if (reason == r7::BarrierAdmissions) {
        const bool all = held_owner_barrier(task);
        ++held.counts[all ? r7::BarrierAllAdmissions : r7::BarrierConnectionAdmissions];
        if (all) held.barrier_sweep = srv_->fused_drain_budget(self_->id()).sweep->generation;
    } else
        ++held.counts[r7::FollowerHolds];
    held_admit_one(slot, reason, true);
    held.publish();
    return true;
}

template <bool IofusedPrivateQueue>
void ExLoop::held_admit_one(unsigned at, r7::HeldCounter reason, bool slot) {
    auto& held = *srv_->held_owner(self_->id());
    const auto entry = slot ? held.take_slot(at) : held.take(at);
    if (reason < r7::HeldCounters) ++held.counts[reason];
    const uint64_t start = held_clock();
    pull::Unit unit;
    auto* account = pull::local;
    if (account && !account->data().shards.empty())
        account->begin(unit, 1);
    else
        account = nullptr;
    held.counts[r7::HeldWaitMaxNs] = std::max(held.counts[r7::HeldWaitMaxNs], start - entry.since);
    if (auto* share = srv_->time_share()) {
        const auto cell = cost::shape(entry.task.client->rob().at(entry.task.op_id));
        if (!srv_->reorder_learning()->workers[self_->id()].table.longer_than_gather(cell))
            share->waited(share->owner(self_->id()), start - entry.since);
    }
    if (!ordered_deferred_.empty()
#ifdef TOMO_HELD_UNIT
        && held_test_control_ != 30
#endif
    ) {
        ordered_deferred_.push_back(entry.task);
        ++held.counts[r7::OrderedAdmissions];
    } else if (snapshot_owner_state_ != SnapshotOwnerState::None)
        schedule_snapshot_task<IofusedPrivateQueue>(entry.task);
    else {
        ForcedService forced(reason == r7::HeldAdmissions ? Exclusion::None : Exclusion::Forced);
        learn_exec_batch_prefetched<IofusedPrivateQueue>(&entry.task, 1);
    }
    const uint64_t end = held_clock();
    // It had to begin inside a sweep, for a command behind it. That is time of neither side: not a turn of
    // long work, and not work of the others that the next turn has to match.
    if (reason != r7::HeldAdmissions) held.service_end += end - start;
    if (account) {
        const auto elapsed = pull::duration(*account, start, end);
        if (!account->owner_depth) account->owner(elapsed);
        account->end(unit, elapsed);
    }
    held.counts[r7::UnitMaxNs] = std::max(held.counts[r7::UnitMaxNs], end - start);
}

void ExLoop::held_admit_unit(uint64_t start, uint64_t through) {
    // Revision 19: consecutive short followers form one ordinary batch.
    auto& held = *srv_->held_owner(self_->id());
    const auto selected = held.preferred(through);
    if (selected != r7::kHeldNil) {
        held_admit_one(selected, r7::HeldAdmissions, true);
        return;
    }
    auto ordinary_head = [&] {
        const auto& task = held.entry(0).task;
        return !owner_late(task.client->rob().at(task.op_id));
    };
    if (!ordinary_head() || snapshot_owner_state_ != SnapshotOwnerState::None) {
        held_admit_one(0, r7::HeldAdmissions);
        return;
    }
    Task tasks[kExecBatch];
    unsigned count = 0;
    while (held.captured(through) && count < kExecBatch) {
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ != 19)
#endif
            if (!ordinary_head()) break;
        const auto entry = held.take(0);
        tasks[count++] = entry.task;
        held.counts[r7::HeldWaitMaxNs] =
            std::max(held.counts[r7::HeldWaitMaxNs], start - entry.since);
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
    pull::Unit unit;
    auto* account = pull::local;
    if (account && !account->data().shards.empty())
        account->begin(unit, count);
    else
        account = nullptr;
    learn_exec_batch_prefetched(tasks, count);
    if (account) {
        account->service_clocks(1);
        account->end(unit, pull::duration(*account, start, held_clock()));
    }
}

template <bool IofusedPrivateQueue>
void ExLoop::held_admit_all(r7::HeldCounter reason, Client* client) {
    auto* held = srv_->held_owner(self_->id());
    if (!held) return;
    const auto before = held->counts[r7::BarrierAdmissions];
    while (held->size && (!client || held->contains(client))) {
#ifdef TOMO_HELD_UNIT
        if (client && held_test_control_ == 32) {
            unsigned i = held->head;
            while (held->queue[i].task.client != client) {
                ++held->counts[r7::AdmissionTouches];
                i = held->queue[i].next;
            }
            held_admit_one<IofusedPrivateQueue>(i, reason, true);
            continue;
        }
#endif
        if (client)
            held_admit_one<IofusedPrivateQueue>(held->first(client), reason, true);
        else
            held_admit_one<IofusedPrivateQueue>(0, reason);
    }
    if (reason == r7::BarrierAdmissions)
        held->counts[client ? r7::BarrierConnectionAdmissions : r7::BarrierAllAdmissions] +=
            held->counts[r7::BarrierAdmissions] - before;
    held->publish();
}

// What a command that is never held has to wait for. The driver did this for the head of a queue; who
// hands over a command directly comes here.
template <bool IofusedPrivateQueue>
void ExLoop::held_admit_special(const Task& task) {
    auto& held = *srv_->held_owner(self_->id());
    if (!held.size) return;
#ifdef TOMO_HELD_UNIT
    ++held_test_barrier_classifications_;
#endif
    r7::HeldCounter reason;
    if (held_dependency(task, reason) == r7::kHeldNil) {
        ++held.counts[r7::BarrierEmptySpecials];
        return;
    }
#if defined(TOMO_HELD_REMOVE_CONNECTION_BARRIER)
    if (!held_owner_barrier(task)) return;
#endif
#if defined(TOMO_HELD_REMOVE_ALL_BARRIER)
    if (held_owner_barrier(task)) return;
#endif
    while (force_held_head(task)) {
    }
}

template <bool IofusedPrivateQueue>
void ExLoop::held_batch(const Task* batch, uint32_t n, uint32_t ranks, bool multi) {
    auto& held = *srv_->held_owner(self_->id());
    // One command that runs alone. (The units and the two-argument interleaved drain also hand
    // over whole batches.)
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
        // The special branch dispatches a stack copy after forced admissions.
        // Bind just that copy to this gather, never a predecessor it forced.
        auto* unit = RoundUnit::active;
        const bool copy = count == 1 && unit && unit->contains(batch) && !unit->contains(tasks);
        if (copy) unit->copied = tasks;
        learn_exec_batch_prefetched<IofusedPrivateQueue>(tasks, count);
        if (copy) unit->copied = nullptr;
    };
    // Revision 13: constant batch decision after the gather-time task-word fold.
    // Empty uniform-short batches never inspect Ops, memberships or a clock.
    if (!held.size) {
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ == 8)
            for (unsigned i = 0; i < n; ++i) {
                uint8_t rank;
                r7::candidate(batch[i], rank);
            }
#endif
        if (!(ranks & 2u)) {
            ++held.counts[r7::UniformBatches];
            held.snapshot[r7::UniformBatches].store(held.counts[r7::UniformBatches],
                                                    std::memory_order_relaxed);
            ordinary(batch, n);
            note();
            return;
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
        // A long read never begins inside a sweep. Its turn comes right behind the sweep, and when nobody
        // else waits then, that is at once. Membership is funded first: a failure never evicts an older
        // command or creates another held task.
        if (held_aside(op) && held.make_room()) {
            flush();
            if (!held.size && (!long_yield_pending_ || long_yield_pending_->empty()))
                long_yield_restart(held.service_end, held_clock());
#if TOMO_HELD_INFO
            held.info.hold(rank);
#endif
            Task captured = task;
            if (captured.shard < 0) captured.shard = op.shard;
            held.push(captured, held_clock());
        } else {
            // The driver already begins what the head of a lane has to wait for, one at a time, before it
            // takes it out. Whole batches, and a read that found no room among the held ones, do it here.
            const bool storage = held_aside(op);
            if (held.contains(task.client)) {
                r7::HeldCounter reason;
                auto dependency = held_dependency(task, reason, false);
                if (dependency != r7::kHeldNil) {
                    flush();
#ifdef TOMO_HELD_UNIT
                    if (held_test_control_ != 2)
#endif
                        while (dependency != r7::kHeldNil) {
                            held_admit_one<IofusedPrivateQueue>(dependency, reason, true);
                            if (reason == r7::BarrierAdmissions)
                                ++held.counts[r7::BarrierConnectionAdmissions];
                            else
                                ++held.counts[r7::FollowerHolds];
                            dependency = held_dependency(task, reason, false);
                        }
                }
            }
            if (storage) {
                flush();
                ++held.counts[r7::ForcedAdmissions];
                ForcedService forced(Exclusion::Storage);
                ordinary(&task, 1);
                continue;
            }
            if (held.size) {
                ++held.counts[r7::ShortPassHeld];
                evidence.permuted_runs = 1;
            }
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

uint32_t ExLoop::held_owner_service(bool (*ready)(void*), IoLoop* context, Ring* prepared
#ifdef TOMO_SIGNALACCT_WITNESS
                                    ,
                                    void (*submitted)(void*), void* witness
#endif
) {
#ifdef TOMO_HELD_UNIT
    if (held_test_control_ == 5) return 0;
#endif
    auto& held = *srv_->held_owner(self_->id());
    auto pending = [&] {
        return held.size || (long_yield_pending_ && !long_yield_pending_->empty());
    };
    if (servicing_slices_ || held.servicing) return pending();
    if (!pending()) {
        if (held.capacity > r7::kHeldCap) {
            held.release_empty();
            held.publish();
        }
#if TOMO_HELD_INFO
        // Gathers publish little themselves.
        if (!(srv_->fused_drain_budget(self_->id()).sweep->generation % 1024)) held.publish();
#endif
        delete long_yield_pending_;  // empty: the check in front of this function sees it at once
        long_yield_pending_ = nullptr;
        long_yield_idle_ = true;
        return 0;
    }
    // Late arrivals can race the planner's held snapshot. Reach the IO
    // control tail before starting a non-preemptible unit in a shard drain.
    // The debt still vetoes EX acknowledgement until the attempt expires.
    if (lb_controller_armed_ && srv_->lb_dispatch_paused()) return 1;
    pull::OwnerSpan account_owner;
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
        ++diagnostics.frozen;
        return 1;
    }
    if (!held.service_end)
        held.service_end = long_yield_service_end_ ? long_yield_service_end_ : now;
    // The first long work after a quiet time: the account begins when it came (a hold and a pause both
    // restart the clock then), so what the others had since then is its first turn.
    if (std::exchange(long_yield_idle_, false)) long_yield_even();
    // Armed held units and continuations share one budget: no early kernel entry.
    // At 70% load the extra entry raised busy share 72->77% and GET p99
    // 0.69-0.79->0.79-3.58 ms; leave submission to the ordinary IO phase.
    (void)prepared;
#ifdef TOMO_SIGNALACCT_WITNESS
    (void)submitted;
    (void)witness;
#endif
    if (!round_inbox_open()) return 1;
    seed_round_cost();
    auto& sweep = *srv_->fused_drain_budget(self_->id()).sweep;
    const bool own_round = !sweep.active;
    if (own_round) sweep.cost.begin();
    slice_measures(sweep.cost);
    ServiceSet captured;
    const auto through = held.sequence;
    held.servicing = true;
    struct Guard {
        r7::HeldOwner& held;
        ~Guard() { held.servicing = false; }
    } guard{held};
    auto eligible = [&] { return held.captured(through) || captured.pending(); };
    auto competing = [&] {
        return held.sequence != through || captured.arrivals() || fused_owner_ready() ||
               (read_local_enabled() && read_local_impl().lane_count) ||
               (ready ? ready(context) : self_->long_yield_inbound_ready()) ||
               (context && context->r7_held_io_busy());
    };
    const uint32_t rule = kLongYieldRule;
#if TOMO_HELD_INFO
    ++held.info.counts[r7::HeldInfo::ServiceCalls];
    held.info.counts[r7::HeldInfo::ShortPhaseLastNs] = now - held.service_end;
#endif
    // One turn for all long work of this owner, held reads and paused commands: as long as everything
    // else took since the last one, however many there are. Nobody else waits: as long as it is quiet.
    auto turn = long_yield_turn(now, held.service_end, competing);
#ifdef TOMO_HELD_UNIT
    if (held_test_control_ == 9)
        turn.length = std::min<uint64_t>(turn.length, 50);  // a fixed amount per pass
#endif
#if TOMO_HELD_INFO
    held.info.counts[r7::HeldInfo::BudgetLastNs] = std::max(turn.length, turn.quiet);
#endif
    if (!turn.now) {
        // Not worth a slice yet. The account keeps it.
        if (own_round) sweep.cost.finish();
        ++held.counts[r7::TurnsCarried];
        held.service_end = long_yield_service_end_ = now;
        return pending();
    }
    held.sides.turn(held.size && long_yield_pending_ && !long_yield_pending_->empty());
    bool ran = false;
    const uint64_t budget = std::max(turn.length, turn.quiet);
    const auto service = long_yield_service(
        turn.length, budget, [&] { return held_clock(); },
        [&](uint64_t left, uint64_t start) {
            if (!round_inbox_open() || self_->stop_flag().load(std::memory_order_relaxed) ||
                (ran && srv_->drain_control_pending(live_config_version_)))
                return false;
            ran = true;
            const uint64_t started = held_clock();
            // Beginning and going on take equal turns too. Were all held reads to begin first, those that
            // have begun would never be finished; with one per turn a queue of small ones would crawl.
            const bool begin =
#ifdef TOMO_HELD_UNIT
                held_test_control_ == 10
                    ? held.captured(through)
                    :
#endif
                    held.sides.begins(held.captured(through), captured.pending());
            // What begins here begins as in a gather: a command that is long only takes its place among the paused.
            if (begin)
                held_admit_unit(started, through);
            else {
                LongYieldSlice slice(competing, left, budget - std::min(budget, start - now));
#if TOMO_HELD_INFO
                ++held.info.counts[r7::HeldInfo::ContinuationUnits];
#endif
                if (!learn_long_yield_rotation(false, true)) return false;
            }
            const uint64_t took = held_clock() - started;
            held.sides.took(begin, took);
            held.counts[begin ? r7::BegunNs : r7::WentOnNs] += took;
            held.counts[r7::UnitMaxNs] = std::max(held.counts[r7::UnitMaxNs], took);
            return true;
        },
        eligible, competing, rule, LongYieldNoReady{}, slices::tick);
#if TOMO_HELD_INFO
    held.info.counts[r7::HeldInfo::ServiceUnits] += service.slices;
    held.info.counts[r7::HeldInfo::ServiceElapsedNs] += service.elapsed;
    held.info.counts[r7::HeldInfo::ServiceMaxNs] =
        std::max(held.info.counts[r7::HeldInfo::ServiceMaxNs], service.elapsed);
    held.info.counts[r7::HeldInfo::ServiceGaveWay] += service.gave_way;
    held.info.counts[r7::HeldInfo::ServiceTimed] += service.timed;
    held.info.counts[r7::HeldInfo::ServiceDrained] += service.drained;
#endif
    if (own_round) sweep.cost.finish();
    held.release_empty();
    held.counts[r7::Turns] += service.slices != 0;
    held.counts[r7::TurnUnits] += service.slices;
    held.service_end = long_yield_service_end_ = held_clock();
    long_yield_settle(service.elapsed, service.gave_way || competing());
    long_yield_turn_over();
    long_yield_note();
    announce();
    diagnostics.gave_way += service.gave_way;
    if (service.slices)
        ++diagnostics.ran;
    else if (self_->stop_flag().load(std::memory_order_relaxed))
        ++diagnostics.stopped;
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
// now gets what one IO rotation gets: one pass, then the turn of long work.
uint32_t ExLoop::r7_fused_progress_pass() {
    if (auto* held = srv_->held_owner(self_->id())) ++held->counts[r7::ProgressPasses];
    const uint32_t did = r7_fused_baseline_pass();
    return round_inbox_open() ? did + held_owner_service() : did;
}

template void ExLoop::held_admit_all<false>(r7::HeldCounter, Client*);

// clang-format off
// BEGIN R7 GENERATED ENVELOPES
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
                     uint32_t fallback_count = 0, bool intersect_keyset = false,
                     bool intersect_filter_miss = false) {
            // Phase 1: validate the request before early exits.
            if (loop_ || !client) std::abort();
            if (reason == ReadLocalFallbackReason::None) std::abort();
            if ((fallback_ids == nullptr) != (fallback_reasons == nullptr) ||
                (fallback_count != 0) != (fallback_ids != nullptr) ||
                (fallback_count && intersect_keyset) ||
                (intersect_filter_miss && !intersect_keyset))
                std::abort();
            auto& line = loop.self_->task_line();
            if (fallback_count) line.demotion = {};
            Rob<kRobWindow>& rob = client->rob();
            const bool reserve_current = reserve_current_without_reads && reserve_shard >= 0;
            // A caller that already walked a complete precise keyset may pass its authoritative
            // pending-filter miss. Consume it before reloading the same filter; hit/unknown remains
            // false and takes the exact-selection path below.
            if (!reserve_current && !fallback_count && intersect_filter_miss) return true;
            // Current intersect callers also passed a known hit when they reach the exact path.
            // Unknown remains safe without this shortcut: collecting an empty set returns below.
            if (!intersect_keyset && !rob.has_pending_read_local() && !reserve_current) return true;
            // Superset pre-check (ReadLocalPendingFilter, rob.h): the filter holds every key hash
            // any still-pending local read of this connection can touch, so a miss PROVES that no
            // pending read shares the point hash / any declared key of the exact command. The
            // ordinary disjoint write returns here without allocating or walking anything; a hit
            // runs the exact plan below. EX seeds are selected by id, and a reserved
            // current op needs the plan regardless of reads, so neither consults the filter.
            if (!reserve_current && !fallback_count && !intersect_keyset && require_hash_match &&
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
            // Until the last MGET leaves, take only prefixes. Selecting by
            // overlap could move that last MGET past a disjoint one, releasing
            // the fence while the older read can still take a newer view.
            const bool local_run = !kStrictBuild && fallback_count && rob.local_mget_fence_pending();
            if (pending && fallback_count) {
                selective = !local_run;
                if (local_run)
                    std::fill_n(reasons, pending, ReadLocalFallbackReason::ContextRoute);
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
            } else if (pending && intersect_keyset) {
                selective = true;
                exact_known = true;
                for (uint32_t i = 0; i < pending; i++) {
                    selected[i] = read_local_collect(rob.at(ids[i]), exact, [&](uint64_t key) {
                        return rob.staged_keyset_touches(key);
                    });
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
            // Selective waves leave disjoint reads local. A queued MGET
            // instead needs a prefix, even across disjoint keys.
            if (selective && (any_selected || (!fallback_count &&
                                               reason != ReadLocalFallbackReason::InflightWrite)))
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
            // H bounds the whole vector even with every shard on the same owner.
            // The suffix stays armed. Never split a single MGET across waves.
            const auto limit = loop.srv_->nshards();
            uint32_t tasks = 0;
            auto cut_at = [&](uint32_t i) {
                if (!i) std::abort();
                // The published prefix can include the last MGET. A later
                // parser demotion of a remaining point must cover it too.
                if (local_run) {
                    const auto cut = loop.srv_->atomic_snapshot();
                    for (uint32_t j = i; j < count_; ++j)
                        rob.at(storage_->ids[j]).set_read_cut(cut);
                }
                partial_begin_ = i;
                partial_count_ = count_ - i;
                count_ = i;
                partial_ = true;
            };
            for (uint32_t i = 0; i < count_; i++) {
                if (tasks == limit) {
                    cut_at(i);
                    break;
                }
                Op& op = rob.at(storage_->ids[i]);
                // A preceding scatter may have confirmed a newer cut during
                // preparation. Point and single-shard reads use the Op stamp.
                if (local_run) op.set_read_cut(loop.srv_->atomic_snapshot());
                if (read_local_mget(op)) {
                    read_local_clear_reply(op);
                    ScatterDispatch dispatch;
                    dispatch.by_worker = true;
                    const ScatterPrepare prepared =
                        xshard_prepare(*loop.srv_, op, loop.scatter_pool_, loop.self_->id(),
                                       client->id(), dispatch, false, client);
                    if (prepared == ScatterPrepare::Backpressure) {
                        // A local run can contain more cross-shard reads than the
                        // snapshot window admits concurrently. Publish the already prepared ROB
                        // prefix as one ordered wave and leave this op plus the exact selected
                        // remainder tagged in the local lane. The next EX pass continues that
                        // handoff in order. Parser callers reparse their
                        // unconsumed current frame after the same prefix commit.
                        if (i) {
                            cut_at(i);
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
                        if (dispatch.nshards > limit - tasks) {
                            xshard_abandon_unpublished(dispatch.state, loop.scatter_pool_,
                                                       loop.self_->id());
                            read_local_clear_reply(op);
                            cut_at(i);
                            break;
                        }
                        tasks += dispatch.nshards;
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
                ++tasks;
                add_owner(loop.srv_->worker_of_shard(op.shard));
            }
            // Read-local fallback waves are published holders. Only a
            // parser-driven prefix adds physical posts to the fresh visit.
            if (!fallback_count && pass_requests_local) pass_requests_local->used += tasks;
            if (!partial_ && reserve_shard >= 0) {
                const uint32_t tid = loop.srv_->worker_of_shard(reserve_shard);
                uint32_t older = 0;
                for (uint32_t i = 0; i < nowners_; ++i)
                    if (storage_->owners[i] == tid) older = storage_->remaining[i];
                if (tasks == limit ||
                    loop.self_->fresh_task_slots(loop.srv_->thread(tid)) <= older) {
                    if (!count_) {
                        line.refused.set(tid, 1);
                        loop.capacity_wait_join(client);
                        cancel();
                        return false;
                    }
                    cut_at(count_);  // only the unconsumed current frame remains
                } else {
                    reserved_current_worker_ = static_cast<int32_t>(tid);
                    add_owner(tid);
                }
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
                auto& dst = loop.srv_->thread(storage_->owners[reserved]);
                if (fallback_count) {
                    for (uint32_t i = 0; i < nowners_; ++i)
                        line.demotion.set(storage_->owners[i], storage_->remaining[i]);
                }
                if (loop.self_->await_task_room(dst, storage_->remaining[reserved]))
                    loop.self_->signal_task_room(nullptr);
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
                        if (loop_->wb_group_policy())
                            wblat::route(*client_, op, storage_->ids[i], worker, true);
                        loop_->srv_->thread(worker).post_task_reserved_quiet(
                            loop_->self_->id(), Task{client_, storage_->ids[i], shard, state},
                            loop_->self_->sig());
                        consume(worker);
                        loop_->touch_worker(worker);
                    }
                } else {
                    const uint32_t worker = loop_->srv_->worker_of_shard(op.shard);
                    if (loop_->wb_group_policy())
                        wblat::route(*client_, op, storage_->ids[i], worker);
                    loop_->srv_->thread(worker).post_task_reserved_quiet(
                        loop_->self_->id(), Task{client_, storage_->ids[i], -1, nullptr},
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
                // ordinary completion wake in both modes of submission.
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
                wblat::route(*client_, client_->rob().at(task.op_id), task.op_id, worker,
                             task.scatter != nullptr);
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

 template <bool IofusedPrivateQueue>
 void ExLoop::learn_exec_batch_prefetched(const Task* batch, uint32_t n) {
    // Held work also runs outside of a pass, which would hold this scope.
    Server::ClientWorkScope client_work(*srv_, self_->id());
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
#ifdef TOMO_HELD_UNIT
    ++held_test_exec_spans_;
#endif
    // The common owner executor samples actual starts. Splitting this batch
    // around a selected item would change weave eligibility and service.
    exec_batch_prefetched<IofusedPrivateQueue>(batch,n);
 }
 template void ExLoop::learn_exec_batch_prefetched<false>(const Task*, uint32_t);


uint32_t ExLoop::learn_long_yield_rotation(bool abandon, bool oldest) {
    if (abandon) held_admit_all(r7::BarrierAdmissions);
    if (!long_yield_pending_) return 0;
    if (long_yield_pending_->empty()) {
        if (abandon) { delete long_yield_pending_; long_yield_pending_ = nullptr; }
        return 0;
    }
    Server::ClientWorkScope work(*srv_, self_->id());
    uint32_t n = 0;
    for (auto it = oldest ? long_yield_pending_->turn() : long_yield_pending_->begin();
         it != long_yield_pending_->end();) {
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
            const uint64_t given = std::exchange(long_yield_slice_start_, 0);
            const uint64_t stamp = given ? given : now_ns();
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
        pull::Resumption account_slice(p.task.shard, p.last_slice_ns, abandon);
        const uint64_t started = p.arm.latency_tracking ? latency_tracking_start() : 0;
        bool finished = abandon;
        auto wb_slow = wb_slow_scope(!abandon);
        // A resumed slice consumes no new draw. Use the mandatory service
        // bracket, excluding time spent on the continuation list.
        const auto slice_start = p.last_slice_ns;
        slices::Measurement measure{};
        if (!abandon) {
            slice_measures(srv_->fused_drain_budget(self_->id()).sweep->cost);
        }
        // No slice is shorter than a piece, however little of the turn is left.
        slices::Grant whole(std::max(slices::grant, slices::piece));
        auto charge = [&](cost::Ticket& ticket) {
            auto& worker = srv_->reorder_learning()->workers[self_->id()];
            if (abandon) {
                if (ticket) worker.censor();
                return;
            }
            const auto end = now_ns();
            account_slice.finish(end);
            measure.finish(slice_start,end);
            const auto service = end-slice_start;
            worker.charge_slice(service);
            if (service > long_yield_diagnostics.slice_max_ns) {
                long_yield_diagnostics.slice_max_ns = service;
                long_yield_diagnostics.slice_max_kind = measure.kind;
            }
            if (ticket) ticket.add(service);
        };
        if (!abandon) {
            stats.resumptions.fetch_add(1, std::memory_order_relaxed);
            stats.slices.fetch_add(1, std::memory_order_relaxed);
#ifndef TOMO_LONG_YIELD_NO_PROGRESS
            if (p.scan) {
#ifndef TOMO_SCAN_YIELD_NO_PROGRESS
                Shard& sh = srv_->shard(p.task.shard);
                auto& store = sh.store();
                struct ReadScope {
                    FlatStore& store;
                    uint64_t cut, origin;
                    ~ReadScope() { store.atomic_set_read_context(cut,origin); }
                } restore{store,store.atomic_read_epoch(),store.atomic_read_origin_conn_id()};
                // Nobody has kept the cut between two slices if the command came alone.
                store.atomic_set_read_context(std::max(p.scan_cut,store.atomic_cleaned()),p.scan_origin);
                sh.set_cached_now_ms(p.now_ms);
                auto& op = p.task.client->rob().at(p.task.op_id);
                try {
                    finished = scan_slice(sh,op,p,measure);
                } catch (const std::bad_alloc&) {
                    op.clear_reply();
                    reply_err(op.sink(),"ERR out of memory");
                    finished = true;
                }
                sh.set_cached_now_ms(cached_now_ms_);
                sh.publish_size();
#endif
            } else if (p.work) {
                finished = work_slice(p.task.client->rob().at(p.task.op_id),p,measure);
            } else {
                try {
                    finished = bit_slice(p,measure);
                } catch (const std::bad_alloc&) {  // a writer had no memory to keep what it changed
                    p.failed = finished = true;
                }
            }
#endif
        }
        if (p.arm.latency_tracking && !abandon)
            latency_tracking_part(self_->id(), p.task.client->rob().at(p.task.op_id), started);
        if (!finished) {
            charge(p.ticket);
            if (oldest) return n;
            ++it; continue;
        }
        if (p.gather) {
            // Other owners may still be at their parts: the reply belongs to nobody yet. When the
            // server stops, a part that was not finished stays unfinished, like one in a queue.
            const Task part = p.task;
            auto ticket = p.ticket;
            stats.pins.fetch_sub(1,std::memory_order_relaxed);
            it = long_yield_pending_->remove(it);
            long_yield_diagnostics.pending = long_yield_pending_->size();
            if (!abandon) scatter_part_done(part);
            charge(ticket);
            if (!abandon && ticket) complete_sample(ticket);
            if (oldest) return n;
            continue;
        }
        Op& op = p.task.client->rob().at(p.task.op_id);
        if (abandon) {
            op.clear_reply();
            reply_err(op.sink(), "ERR server shutting down");
        } else if (p.failed) reply_err(op.sink(), "ERR out of memory");
        else if (!p.scan && !p.work) reply_int(op.sink(), p.count);
        if (p.work) stats.pins.fetch_sub(1,std::memory_order_relaxed);
        if (p.pin) {
            p.store->unpin_text(p.pin);
            stats.pins.fetch_sub(1, std::memory_order_relaxed);
            // A value that was replaced while this read held it is freed by the line above. No
            // command of this shard is running that would publish its size afterwards.
            srv_->shard(p.task.shard).publish_size();
        }
        if (p.arm.armed())
            slowlog_record(self_->id(), p.task.client->id(), op, now_ns() - p.started,
                           p.now_ms, p.arm, true, p.started);
        if (p.arm.latency_tracking && !p.task.scatter) {  // a scatter's parts are added up when it retires
            if (abandon) latency_tracking_forget(op);
            else latency_tracking_retire(self_->id(), op);
        }
        Client* client = p.task.client;
        const bool scan = p.scan, counted = p.past_read_point();
        auto ticket = p.ticket;
        // Erase all borrowed state before Done permits the IO owner to retire.
        it = long_yield_pending_->remove(it);
        long_yield_diagnostics.pending = long_yield_pending_->size();
        // Before Done: the IO thread must never count a finished command as a paused one.
        if (counted) client->paused_reads().fetch_sub(1);
        if (!(scan && !abandon && aof_manager_ &&
              aof_manager_->defer_completion(self_->id(), op, client))) {
            op.state.store(OpState::Done, std::memory_order_release);
            notify_sender(client);
        } else if (client->wants_executed()) {
            notify_sender(client);
        }
        charge(ticket);
        if (!abandon && ticket) complete_sample(ticket);
        if (oldest) return n;
    }
    if (abandon) { delete long_yield_pending_; long_yield_pending_ = nullptr; }
    return n;
}

uint32_t  ExLoop::/* TOMO_TOOL_BIND r7_fused_baseline_pass */r7_fused_baseline_pass() {
    TOMO_R7_PATH();
        PassSpan account_owner(*this);
        if (read_local_enabled()) return /* TOMO_TOOL_BIND r7_fused_pass_impl */r7_fused_pass_impl<kGenthreadExBatchOps, true, false, true>();
        return r7_fused_pass_impl<kGenthreadExBatchOps, true>();
    }

template <uint32_t BatchOps, bool ConsumeTasks, bool IofusedPrivateQueue,
              bool InterleaveLocalReads>
    uint32_t  ExLoop::r7_fused_pass_impl() {
    TOMO_R7_PATH();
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
                             r7_drain_tasks<BatchOps,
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
                                did +=
                                    r7_drain_tasks_read_local_interleaved<IofusedPrivateQueue,
                                                                       BatchOps>();
                            else
                                did += r7_drain_tasks<BatchOps, IofusedPrivateQueue>();
                        } else if (!storage_holds_intake()) {
                            did += snapshot_owner_state_ == SnapshotOwnerState::None
                                       ? r7_drain_tasks<BatchOps, IofusedPrivateQueue>()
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

uint32_t  ExLoop::/* TOMO_TOOL_BIND r7_fused_baseline_sweep */r7_fused_baseline_sweep() {
    TOMO_R7_PATH();
        PassSpan account_owner(*this);
        if (read_local_enabled())
            return /* TOMO_TOOL_BIND r7_fused_sweep_impl */r7_fused_sweep_impl<kGenthreadExBatchOps, true, false, true>();
        return r7_fused_sweep_impl<kGenthreadExBatchOps, true>();
    }

template <uint32_t BatchOps, bool ConsumeTasks, bool IofusedPrivateQueue,
              bool InterleaveLocalReads>
    uint32_t  ExLoop::r7_fused_sweep_impl() {
    TOMO_R7_PATH();
#if TOMO_STRICT_BUILD
        order::ExecutionScope ord_pass_scope(self_->id(), nullptr);
        srv_->ord_poll(self_->id());
#endif
        seed_round_cost();
        ++exec1s_counters[self_->id()].owner_passes;
        if (lb_controller_armed_ && srv_->lb_dispatch_paused())
            return r7_fused_pass_impl<BatchOps, ConsumeTasks, IofusedPrivateQueue>();
        // Borrows this thread/server until scope exit and seq_cst-publishes quiescence only
        // after nested drains have consumed every foreign capture; no Client lifetime is owned.
        if (read_local_enabled()) self_->require_read_local_quiescent();
        cached_now_ms_ = kClockPending;
        if (lb_rebind_pending_) read_local_rebind_owned_shards_after_lb();
        uint32_t did = /* TOMO_TOOL_BIND r7_sweep */r7_sweep<BatchOps, ConsumeTasks, IofusedPrivateQueue, InterleaveLocalReads>();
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

template <uint32_t BatchOps, bool ConsumeTasks,
              bool IofusedPrivateQueue, bool InterleaveLocalReads>
    uint32_t  ExLoop::r7_sweep() {
    TOMO_R7_PATH();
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
                        n += r7_drain_tasks<BatchOps, IofusedPrivateQueue>(true);
                    } else if (!storage_holds_intake()) {
                        n += snapshot_owner_state_ == SnapshotOwnerState::None
                                 ? r7_drain_tasks<BatchOps, IofusedPrivateQueue>(true)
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

template <bool HasUnix, bool HasTls, bool kEp, bool Fused>
    void  IoLoop::/* TOMO_TOOL_BIND r7_run_loop */r7_run_loop() {
    TOMO_R7_PATH();
        static_assert(Fused);
#if TOMO_STRICT_BUILD
        order::ExecutionScope ord_loop_scope(self_->id(), nullptr);
#endif
        struct BusyBinding {
            BusyBinding(IoLoop* loop) {
                script_bind_busy_pass(loop,
                                      [](void* raw, Op* op, bool function, uint64_t generation) {
                                          static_cast<IoLoop*>(raw)->script_busy_connections<kEp>(
                                              op, function, generation);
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
        Ring::RegisteredFd registered_ex(Fused && fused_executor_ ? &fused_executor_->ring()
                                                                  : nullptr);
        // Thread identity is fixed for this run. Hoist hint addressing out of
        // both boundaries rather than rediscovering it through the executor.
        const auto* const owner_bell = &fused_owner_bells[self_->id()];
        auto* account = srv_->fused_drain_budget(self_->id()).load_account();
        pull::Binding account_binding(account);
        pull::Period account_period(sig);
        auto* const wb_groups = srv_->wb_group_thread(self_->id());
        wblat::Binding wb_binding(wb_groups);
        wb_group_bind();
        Server::DebugSleepWorker sleep_worker(srv_->debug_sleep_coordinator(), self_->id());
        if constexpr (Fused) {
            if (srv_->read_local_enabled()) {
                // Resume BEFORE sampling the epoch, as at the network-wait boundary.
                self_->publish_read_local_quiescent(srv_->read_local_epoch());
                self_->set_read_local_lane_active(true);
            }
        }
        if constexpr (!kEp) {
            if (listen_fd_ >= 0) arm_accept(UrKind::Accept);
            if constexpr (HasTls) arm_accept(UrKind::TlsAccept);
            if constexpr (HasUnix)
                if (unix_listen_fd_ >= 0) arm_accept(UrKind::UnixAccept);
        }
        auto& idle_stats = srv_->idle_stats(self_->id());
        arena_decay_.bind();
        while (!self_->stop_flag().load(std::memory_order_relaxed)) {
            // A pass begins with its number, and what it sends has left before the next one begins.
            // The check of a timer return builds on that (idle_audit_pass).
            sig.iterations++;
            PassRequestWindow request_window;
            // Phase 2: snapshot pass controls and reclaim clients past their grace steps.
            srv_->debug_sleep_poll(self_->id());
            const uint64_t pass_ns = tenure.pass();
            if (request_window.state)
                request_window.state->at(pass_ns, sig.idle_ns, srv_->aof().syncs_replies());
            if (wb_groups) wb_groups->pass(pass_ns);
            if (__builtin_expect(
                    pass_ns >= srv_->window_climb().due_ns.load(std::memory_order_relaxed), false))
                srv_->window_turn(pass_ns, self_->id());
            Server::DatabaseWorkScope database_work(*srv_, self_->id());
#ifdef TOMO_MDBQSBR_TEST
            if (DatabaseMapTestHooks::loop_pass) {
                DatabaseMapTestHooks::loop_pass(*srv_, *self_, 1);
                continue;
            }
#endif

            lb_pass_begin();  // one shared pause snapshot before any connection parsing
            if (account) {
                account_period.beat(pass_ns, account->route());
                account->parse_gate(lb_pause_id_ != 0);
            }
            boundary_pass_begin();  // one acquire before any parser or cron in this IO pass
            refresh_notify_config();
            // One relaxed (unordered) load of the shared feature mask per IO batch;
            // per-operation hooks use the cached armed decision.
            if (__builtin_expect(srv_->climon_armed() != climon_armed_cached_, false))
                climon_pass_begin();
            const bool pause_armed = climon_pause_armed();
            // The elected IO checks periodic saves on the one-second beat and signal stops
            // every pass, so a signal request does not wait for the next save-cron deadline.
            // Election is private: never read Placement's mutable vectors on a hot pass.
            const bool save_cron_armed = save_cron_writer_;
            // A service pause changes scheduling only. Both clocks travel
            // with the Client, including across a cancelled transfer.
            if constexpr (Fused) if (fused_executor_) fused_executor_->long_yield_begin_rotation();
            reap_dead();  // free clients dead for a full iteration -- see close_client
            // The beat (two divisions) is asked for when the pool will use it.
            scatter_pool_.reap_deferred(cached_now_ms_,
                                        scatter_pool_.busy_since_pass() ? 1000 / worker_hz() : 0);

            uint32_t did = srv_->idle_deadlines(self_->id()).service(pass_ns);
            uint32_t wb_completions = 0;
            {
                // The pass-boundary clock is already sampled. Reuse that same cut for
                // every monotonic millisecond consumer instead of issuing separate clock_gettime
                // reads for pause, cron and WAIT. A pass is microseconds; their public granularity
                // is milliseconds or seconds.
                cached_now_ms_ = pass_ns / 1000000ull;
                cached_now_s_ = static_cast<uint32_t>(cached_now_ms_ / 1000);
                if (__builtin_expect(pause_armed && cached_now_ms_ >= climon_pause_deadline_ms_,
                                     false))
                    climon_release_pause();
                if (!client_cron_started_) {
                    client_cron_started_ = true;
                    client_cron_beat_ms_ = cached_now_ms_;
                }
                if (self_->sample_depth(pass_ns / 1000)) {
                    // CLOCK_THREAD_CPUTIME_ID can require a real syscall. cpu_ns is diagnostic
                    // only (model demand uses wall-idle; physical placement uses busy/idle), so sample it
                    // on the 100us signal beat instead of every hot pass.
                    sig.cpu_ns = thread_cpu_ns();
                }
                // Phase 3: drain transport, migrations, owner work, and reply retirement.
                // A dropped accept re-arm means the server stops taking connections entirely, so it
                // is retried every pass until it lands.
                if constexpr (!kEp) {
                    if (accept_pending_) listener_retry_accept(UrKind::Accept);
                    if constexpr (HasTls)
                        if (tls_accept_pending_) arm_accept(UrKind::TlsAccept);
                    if constexpr (HasUnix)
                        if (unix_accept_pending_) arm_accept(UrKind::UnixAccept);
                }
                {
                    // In epoll mode this drains the doorbell mailbox instead of a CQ ring; the tag
                    // stream, and therefore this switch, is identical. See uring.h.
                    did += ring_.for_each_cqe(
                        [&](io_uring_cqe* cqe) { /* TOMO_TOOL_BIND r7_on_cqe */r7_on_cqe<HasTls, kEp, Fused>(cqe); });
                    if constexpr (!kEp) {
                        msr_publish();  // returned provided buffers, one store
                    }
                    if constexpr (kEp) did += /* TOMO_TOOL_BIND r7_epoll_pass */r7_epoll_pass<HasUnix, HasTls, Fused>(0);
                }
                // Take the level before retry. A racing release survives the park audit.
                if (self_->take_task_room()) {
                    // A channel that had refused something has room. What waits for it is tried again
                    // in this pass or, for the executor's part, in the next one: so one must follow.
                    ++did;
                    if (delivery_markers_) pubsub_pass_pending_ = true;
                    if constexpr (Fused) fused_executor_->channel_room_came();
                    if (wb_groups && !wb_groups->room.empty()) wb_groups->room.invalidate(now_ns());
                }
                // CQ intake only appends bytes. Changed waiters take the first
                // turn, before any fresh parse in flush_ready.
                if (__builtin_expect(!capacity_waiters_.empty(), false))
                    did += capacity_wait_retry([this](Client* c) {
                        if constexpr (HasTls)
                            if (c->is_tls())
                                return r7_parse_entry < true, Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        return r7_parse_entry < false, Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    });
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
                // Count the CQ arrivals and the direct bridges they
                // caused together, once all the arms of this pass exist.
                if constexpr (!kEp)
                    if (recv_ring_controls[self_->id()]) msr_ring_pass(pass_ns);
                if constexpr (Fused)
                    if (fused_executor_) did += fused_executor_->r7_learning_owner_service(
                        [](void* context) {
                            auto& loop = *static_cast<IoLoop*>(context);
                            return loop.self_->long_yield_inbound_ready(true) ||
                                   loop.ring_.long_yield_completion_ready();
                        },
                        this, &ring_
#ifdef TOMO_SIGNALACCT_WITNESS
                        ,
                        [](void* witness) { static_cast<IoTenure<>*>(witness)->did_submit(); },
                        &tenure
#endif
                    );
                if constexpr (Fused) {
                    if (fused_executor_ && owner_bell->runnable.load(std::memory_order_relaxed))
                        did += fused_executor_->fused_owner_turn<true>();
                }
                // Phase 4: advance role/load control and deadline-driven maintenance.
                did += boundary_control_pass<kEp>();
                did +=  lb_control_pass();
                did += lb_wake_all_pass();
                did += handoff_pass();
                if (__builtin_expect(did && srv_->client_budget.limit(), false))
                    did += client_budget_pass(did);
                if (__builtin_expect(client_shortage_due(), false)) did += client_shortage_pass();
                if (__builtin_expect(cached_now_ms_ >= client_cron_beat_ms_, false)) {
                    const uint32_t hz = worker_hz();
                    const uint32_t cron = client_cron_pass(hz, did != 0);
                    did += cron;
                    idle_stats.upkeep += cron;
                    client_cron_beat_ms_ = cached_now_ms_ + 1000 / hz;
                }
                if (__builtin_expect(save_cron_armed && (srv_->signal_shutdown_pending() ||
                                                         cached_now_ms_ >= save_cron_beat_ms_),
                                     false)) {
                    const uint32_t cron = srv_->save_cron_pass(*self_, ring_, &save_look_);
                    did += cron;
                    idle_stats.upkeep += cron;
                    if (cron) cron_began();
                    save_cron_beat_ms_ = cached_now_ms_ + 1000;
                }
            }
#if TOMO_STRICT_BUILD
            srv_->ord_poll(self_->id());
#endif
            if (__builtin_expect(idle_stats.audit_state() != IdleStats::Off, false))
                idle_audit_pass(idle_stats, did, false);
            // Phase 5: submit useful work, or sweep all clients before considering a park.
            // Flush prepared SQEs before looping. Recv re-arms and cross-ring wakes are
            // PREPARED during the work section but only reach the kernel on submit; taking
            // the busy path without submitting strands them in the SQ forever, and the peer
            // that is waiting on that wake never runs.
            if (did) {
                awake_.worked(pass_ns);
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
            IdleStats::note(idle_stats.empty_passes);
            // Commands wait here for a step of another worker, and the look at everything found nothing
            // else: go on with short looks for a while. The time counts as idle, as in a sleep.
            if (awake_.until && idle_stats.audit_state() == IdleStats::Off) {
                if (const uint64_t now = now_ns(); awake_.on(now)) {
                    IdleStats::note(idle_stats.spin_passes);
                    sig.idle_ns += now - pass_ns;
                    account_period.audit(now);
                    if (ring_.sq_ready() || ring_.buffered_completion_ready())
                        ring_.submit_and_reap();
                    else
                        __builtin_ia32_pause();
                    continue;
                }
            }
            // The sweep recomputes whether a frame is still waiting for atomic credit.
            self_->atomic_admission_state().credit_wait = false;
            // Before that look: tasks here can wait for a step of another worker.
            StepSleep step_sleep(srv_->step_sleepers(), idle_stats, self_->id(),
                                 fused_executor_->waits_for_steps());
            const uint32_t swept = r7_sweep<HasUnix, HasTls, kEp, Fused>();
            if (idle_stats.audit_state() != IdleStats::Off)
                idle_audit_pass(idle_stats, swept, true);
            if (swept) {
                awake_.worked(pass_ns);
                ring_.submit_and_reap();
#ifdef TOMO_SIGNALACCT_WITNESS
                tenure.sweep_submit();
#endif
                continue;
            }

            Span idle(sig.idle_ns);
            account_period.audit(idle.start_ns());
            // The unmasked sweep has just found nothing. Look for a shard to take before the decision
            // to sleep, even if the check after arming then cancels the sleep.
            if (account && srv_->shard_pulls()) srv_->pull_idle(self_->id(), account->data());
            // Release control messages before advertising sleep. The enter
            // can make local receive, task-run or overflow work visible.
            if constexpr (!kEp)
                if (ring_.sq_ready()) ring_.submit_and_reap();
            if (idle_stats.audit_state() == IdleStats::Off &&
                awake_.begin(idle.start_ns(), waiting_here(), waits_ended()))
                continue;
            if constexpr (Fused) {
                if (__builtin_expect(srv_->read_local_enabled(), false))
                    self_->publish_read_local_parked(srv_->read_local_epoch());
                fused_executor_->note_sleep();
            }
            self_->arm_blocked();
#if TOMO_STRICT_BUILD
            const bool order_pending = srv_->ord_prepare_park(self_->id());
#endif
            wblat::SlowWait slow_wait(wb_groups, idle_stats, self_->id());
            // Fresh credit waiters and a private replacement held by the snapshot bit.
            const bool credit_room = capacity_credit_ready();
            // Offered shards are due at once. This acquire follows arm_blocked().
            const bool offered =
                account && srv_->shard_pulls() && srv_->shard_pulls()->ready(self_->id());
            uint64_t timer_due;
            uint64_t deadline = std::min(idle_deadline_ns(idle.start_ns(), &timer_due),
                                         offered ? idle.start_ns() : UINT64_MAX);
            auto ready = [&] {
                return credit_room || idle_work_pending(wb_groups) || client_shortage_due() ||
                       ring_.buffered_completion_ready() || ring_.sq_ready();
            };
            // The wait looks for ready events before it sleeps, so nobody has to ask ahead of it.
            const bool sleep =
                !ready() &&
                (!fused_executor_ ||
                !fused_executor_->long_yield_park_pending() )
#if TOMO_STRICT_BUILD
                && !order_pending
#endif
                ;
            int events = 0;
            if (sleep) {
                if (wb_groups) wb_groups->awake = 0;
                // Releasing a burst can consume the remainder of this deadline, and leave the rest of
                // the work to the cron.
                if (receive_quiet()) {
                    receive_idle<kEp>();
                    deadline = std::min(deadline, cron_deadline_ns());
                }
                const uint64_t stamp = now_ns();
                if (deadline > stamp) {
                    // Only a blocking wait leaves the map scope and counts as a park.
                    database_work.park();
                    pull::Period::park();
#ifdef TOMO_SIGNALACCT_WITNESS
                    tenure.park();
#endif
                    IdleStats::note(idle_stats.parks);
#ifdef TOMO_PARK_NET_MS
                    const bool selected = ring_.sample().begin(stamp);
#endif
                    const uint64_t left =
                        deadline == UINT64_MAX ? Ring::kNoTimeout : deadline - stamp;
                    idle_stats.waits.store(true, std::memory_order_release);
                    if constexpr (kEp)
                        events = ep_.wait_ns(left);
                    else
                        events = ring_.submit_and_wait_ns(1, left);
                    idle_stats.waits.store(false, std::memory_order_relaxed);
#ifdef TOMO_PARK_NET_MS
                    if (selected)
                        ring_.finish_sample(
                            events,
                            kEp && events == 1 && ur_kind(ep_.event(0).data.u64) == UrKind::Wake);
#endif
                    database_work.resume();
                    if (const uint32_t took = self_->since_rung()) {
                        awake_.woken(took);
                        idle_stats.wake_ns.store(awake_.cost, std::memory_order_relaxed);
                    }
                    if (events == (kEp ? 0 : -ETIME)) idle_timer_return(wb_groups, timer_due);
                }
            } else if constexpr (!kEp) {
                // A task-run or overflow indication requires an enter
                // even if the issuer prepared no SQEs on this pass.
                ring_.submit_and_reap();
            }
            if constexpr (Fused) {
                // Wake itself acquires no foreign pointers. The first capture
                // performs the SC resume and sampling sequence, even in strict v1.
                if (__builtin_expect(srv_->read_local_enabled(), false))
                    self_->require_read_local_quiescent();
            }
            if (idle_stats.audit_state() == IdleStats::Off) self_->clear_blocked();
            // Consume each ET batch once, after reacquiring the map and
            // leaving the read-local parked state.
            if constexpr (kEp)
                if (events > 0) r7_epoll_pass<HasUnix, HasTls, Fused>(events);
        }
        if constexpr (Fused) {
            if (fused_executor_) fused_executor_->long_yield_rotation(true);
        }
        idle_audit_end(idle_stats);  // a stopped worker is not asleep
        // Phase 7: end the tenure, park read-local state, and finish deferred reclamation.
        const auto io_tenure =
            tenure.finish(false, self_->stop_flag().load(std::memory_order_relaxed));
        if (account) account_period.beat(io_tenure.end_ns, account->route());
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
    }

template <bool HasUnix, bool HasTls, bool kEp, bool Fused>
    uint32_t  IoLoop::r7_sweep() {
    TOMO_R7_PATH();
        uint32_t work = 0;
        if constexpr (HasUnix) work += flush_handoffs();
        if constexpr (Fused) {
            work += service_client_migrations<kEp>() + drain_client_transfers<kEp>(true) +
                    flush_borrow_releases() + r7_flush_ready<HasTls, kEp, true, HasUnix, true>();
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
        auto* pass = pass_requests_local;
        if (!active_.size() && !turns_.size()) return work;
        Server::DispatchPass controls(*srv_, self_->id());
        // Predictions need no more than one look per walk. Every owner writes into this mailbox.
        auto& costs = *srv_->reorder_learning();
        costs.workers[self_->id()].hints.collect(costs.generation());
        WalkRound<Client> round(active_, turns_);
        while (Client* c = round.step([pass] { return pass->offer_fresh(); })) {
            if (pass) ++pass->looks;
            controls.renew();
            const auto charged_before = pass ? pass->used : 0;
            const bool retried = pass && !pass->retried.empty() && pass->retried.contains(c);
            Client& conn = *c;
            DispatchResult dispatch_result = DispatchResult::Progress;
            TlsConn* tls = nullptr;
            if constexpr (HasTls) tls = tls_engine(c);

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
                if (c->blocked() && !retried && capacity_resume_move(c)) {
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
                if (!c->rob().quiesced()) stage_before_next<kEp>(c);
                if (c->rob().quiesced()) c->barrier_release_quiesced();
            }
            if (c->atomic_backpressure())
                script_window_resume(*srv_, scatter_pool_, self_->id(), *c);
            // Success, pre-commit rollback, and synchronous validation refusal all end by publishing
            // Idle. The flag travels with a migrated Client, so this runs on whichever IO owns it
            if (c->boundary_backpressure() && !srv_->handoff_sealed(self_->id()) &&
                (!boundary_dispatch_paused() || multidb_dispatch_allowed(*srv_, *c)))
                c->set_boundary_backpressure(false);
            // An epoll edge and a provided-buffer request both leave
            // the private allocation movable. A direct kernel receive
            // needs its terminal CQE before even a quiescent compaction.
            if (c->rob().quiesced() && (kEp || !conn.recv_armed() ||
                                        (__builtin_expect(msr_on_, false) && conn.msr_armed())))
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

            // Only crossing the parser boundary spends a connection's turn.
            bool refused = pass && std::exchange(pass->deferred_move, false);
            if (!c->closing() && conn.has_input() && !c->scatter_barrier() &&
                !c->parse_backpressure() && !c->capacity_wait() && !retried && !c->rob().full()) {
                if (pass && !pass->offer_fresh())
                    refused = true;
                else {
                    if constexpr (HasTls) {
                        if (c->is_tls())
                            dispatch_result = r7_parse_entry < true,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        else
                            dispatch_result = r7_parse_entry < false,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    } else {
                        dispatch_result = r7_parse_entry < false,
                        Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    }
                    work += !parse_waits(dispatch_result);
                }
            }
            const bool had_turn = pass && !refused && pass->used != charged_before;
            if (had_turn) {
                ++pass->fresh_visits;
                pass->fresh = true;
                if (dispatch_result != DispatchResult::Held) turns_.leave(c);
            }

            receive_frontier<kEp>(c, tls);
            if constexpr (!kEp) {
                if constexpr (HasTls) {
                    if (tls && !c->closing() && tls->memory_bio())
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
            const bool stuck =
                (conn.has_input() && c->rob().full()) || (!conn.recv_armed() && !c->closing());

            // NeedInput parks only the read side: the partial bytes stay buffered and a recv is
            // already armed. Unresolved local reads never hold parsing; conflicts reroute them.
            const bool unread =
                (!kEp && conn.msr_held() && conn.receive_room()) ||
                (tls && !conn.recv_armed() && tls->input_pending() && conn.receive_room());
            const bool older = waits_for_older(dispatch_result);
            const bool more_input = (conn.has_input() && !parse_waits(dispatch_result)) || unread;
            const bool tls_output = tls && !c->dead() && !c->output_failed() &&
                                    (tls->output_pending() || c->send_inflight());
            // Whoever stands in line for a turn is not a reason to stay awake by itself (turn_ready).
            receive_work_pending_ |= more_input && !refused && !c->capacity_wait() &&
                                     !c->closing() && !c->rob().full() && !c->scatter_barrier() &&
                                     !c->parse_backpressure() && !boundary_dispatch_paused();
            // A credit stop consumes no readiness edge. An incomplete
            // head has just earned another offer, even without a new CQE.
            // Not one that waits for its older commands: more bytes would not start it.
            if (!conn.recv_armed() && !c->closing() && !c->capacity_wait() && !older &&
                !c->rob().full() && !c->parse_backpressure() && !c->scatter_barrier() &&
                (conn.receive_partial() || (kEp && !tls && conn.receive_room())))
                receive_work_pending_ = true;
            const bool done = c->rob().quiesced() && !more_input && !stuck &&
                              (!tls || (c->nothing_to_write() && !c->serve_pending())) &&
                              !tls_output;
            const bool waits =
                !tls_output && only_waits(*c, more_input, unread, dispatch_result, tls != nullptr);
            if (!round.here(c)) continue;
            if (c->closing()) {
                if (!tls_output && closing_client_ready(c)) {
                    // Both teardown fences need other workers to finish their current passes.
                    // Defer in place: close_client's erase+reinsert retry would revisit this client
                    // forever while this pass holds its own DatabaseWorkScope/ClientWorkScope,
                    // so two closing IOs could each prevent the other's captured epoch from ending.
                    if (!pubsub_disconnect_ready(c) || !client_executor_quiesced(c)) {
                        note_close_fence_wait(c);
                    } else {
                        round.leave(c);
                        close_client(c);
                    }
                } else if (!tls_output) {
                    note_close_fence_wait(c);
                }
                continue;
            }
            // It stands in line. The visit at its turn finds whatever else is to be done, and what
            // happens before brings it back here. Only output through TLS cannot wait: some of it
            // moves on with these visits alone. Without memory for the line it stays here, too.
            if (refused) {
                if (!c->turn_due()) ++pass->skipped;
                if (!turns_.join(c))
                    receive_work_pending_ = true;
                else if (!tls || (c->nothing_to_write() && !tls_output))
                    round.leave(c);
            } else if (done || waits) {
                round.leave(c);
            } else if (had_turn) {
                round.last(c);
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

        // Phase 1: rearm and parse active connections before serving their replies.
        // Receive arming precedes send work so reply backlogs do not leave drained sockets
        // without a receive. Indexed traversal tolerates close/retry mutations of active_.
        work += r7_visit_active_rotating<HasTls, kEp, Fused>();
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

        // Phase 5: serve the captured FIFO once.
        if (wblat::local) wb_group_poll();
        // Under appendfsync always, and in the strict engine under every policy, a reply that shows
        // data waits for the log of the workers that own the data. It is held by itself: whatever
        // shows none, or shows data that the log has, goes. Otherwise no reply waits for the log.
        if (__builtin_expect(srv_->aof().configured(), false) &&
            srv_->aof().holds_replies(self_->id()))
            return work + aof_serve<HasTls, kEp, Fused>();
        if (strict_order_) return work + strict_serve<HasTls, kEp, Fused>();
        return work + wb_rule::Phase2::serve<HasTls, kEp, IoLoop, Fused>(*this);
    }

template <bool kEp, bool Fused>
    void  IoLoop::/* TOMO_TOOL_BIND r7_admit_fd */r7_admit_fd(int fd, UrKind kind) {
    TOMO_R7_PATH();
        /* TOMO_TOOL_BIND r7_admit_retained_fd */r7_admit_retained_fd<kEp, Fused>(fd, kind);
    }

template <bool kEp, bool Fused>
    __attribute__((always_inline)) void  IoLoop::r7_admit_retained_fd(
        int fd, UrKind kind, const NapiIncoming* retained) {
    TOMO_R7_PATH();
        const bool unix_socket = kind == UrKind::UnixAccept;
        const bool tls_socket = kind == UrKind::TlsAccept;
        NapiAccept placement(fd, self_->id(), !unix_socket, retained);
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
        // Redis counts a connection once both refusals above are behind it.
        self_->sig().accepts++;
        if (tls_socket)
            self_->sig().tls_accepts++;
        else
            self_->sig().plain_accepts++;
        auto* c = new (std::nothrow) Client(fd);
        if (!c || !c->rbuf()) {
            delete c;
            ::close(fd);
            self_->sig().accept_err++;
            srv_->client_reserve_cancel();
            return;
        }
        c->set_authenticated(!srv_->requirepass_enabled());
        c->set_acl_user_idx(kAclDefaultUser);
        c->set_id(srv_->next_client_id().fetch_add(1, std::memory_order_relaxed));
        const auto own = self_->id();
        const auto accept_balance_target = [&]() -> uint32_t {
            std::lock_guard guard(AcceptBook::mutex);
            const int cpu = srv_->cfg().pin_threads ? placement.cpu() : -1;
            const auto [chosen, homed] = this->accept_balance_target(cpu);
            if (chosen == own) reserve_accept(own);
            c->set_homed(homed);
            return chosen;
        };
        const uint32_t target = accept_balance_target();
        placement.owner(target);
        c->set_ifid_thread(target);
        if (target != own) {
            // Only fresh accepts use the unclaimed client inbox. This marker
            // names no TLS engine. Consume it before adoption or joined cleanup.
            if (tls_socket) c->set_tls_slot(kPendingAcceptTls);
            if (srv_->thread(target).post<Door::Client>(*self_, ring_, c) == Posted::Kept) {
                try {
                    pending_handoffs_[target].push_back(c);
                } catch (const std::bad_alloc&) {
                    srv_->accept_handoff_landed(target);
                    reject_uninstalled(c);
                }
            }
            return;
        }
        AcceptBook::Landing landing(srv_, target);
        if (!tls_socket || (tls_context_ && attach_tls(c)))
            /* TOMO_TOOL_BIND r7_adopt_client */r7_adopt_client<kEp, Fused>(c, unix_socket, tls_socket);
        else
            reject_uninstalled(c);
    }

template <bool kEp, bool Fused>
    void  IoLoop::r7_adopt_client(Client* c, bool unix_socket,
                                                        bool tls_socket) {
    TOMO_R7_PATH();
        // ARMED ONCE FOR THIS OWNERSHIP TENURE. Both directions are edge triggered. Normal teardown
        // removes the interest at final close. Migration pre-registers destination + rollback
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
            (!script_busy_eligible(c) || c->rob().full()))
            return;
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
        const int avail = tls->reserve_input(dst, SSL3_RT_MAX_PLAIN_LENGTH);
        if (avail <= 0) return;
        if constexpr (kEp) {
            const ssize_t n = retry_interrupted(
                [&] { return ::recv(c->fd(), dst, static_cast<size_t>(avail), MSG_DONTWAIT); });
            if (n > 0) {
                self_->sig().epoll_recvs++;
                /* TOMO_TOOL_BIND r7_on_tls_recv */r7_on_tls_recv<kEp, Fused>(c, static_cast<int>(n));
                return;
            }
            tls->abandon_input();
            if (n == 0) {
                if (!tls->handshaking())
                    receive_tls_end(c);
                else
                    epoll_request_close(c);
                return;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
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
            if (tls->failed()) {  // the peer is gone; accepted commands still run
                receive_tls_end(c);
                return false;
            }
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

        while (tls->connected()) {
            size_t avail = 0;
            char* dst = receive_space(c, avail);
            if (!dst) {
                if (c->receive_failed()) {
                    force_close_client(c);
                    return false;
                }
                break;
            }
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
                mark_active(c);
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
        return !c->dead() && !tls->failed();
    }

template <bool kEp, bool Fused>
    uint32_t  IoLoop::/* TOMO_TOOL_BIND r7_epoll_accept */r7_epoll_accept(UrKind kind) {
    TOMO_R7_PATH();
        const int listener = kind == UrKind::UnixAccept  ? unix_listen_fd_
                             : kind == UrKind::TlsAccept ? tls_listen_fd_
                                                         : listen_fd_;
        if (listener < 0) return 0;
        uint32_t taken = 0;
        for (;;) {
            const int fd = ::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    self_->sig().accept_err++;
                    backoff_accept(kind);
                }
                return taken;
            }
            taken++;
            r7_admit_fd<kEp, Fused>(fd, kind);
            if (taken >= kRobWindow) return taken;
        }
    }

template <bool HasUnix, bool HasTls, bool Fused>
    uint32_t  IoLoop::r7_epoll_pass(int received) {
    TOMO_R7_PATH();
        std::vector<epoll_event> deferred;
        deferred.swap(script_busy_epoll_);
        const int n = received > 0 ? received : ep_.wait(0);
        if (n <= 0 && deferred.empty()) return 0;
        pull::Period::epoll_ready();
        self_->sig().epoll_events += static_cast<uint64_t>(n);
        uint32_t work = 0;
        for (size_t i = 0; i < size_t(n) + deferred.size(); i++) {
            const epoll_event& ev =
                i < deferred.size() ? deferred[i] : ep_.event(i - deferred.size());
            switch (ur_kind(ev.data.u64)) {
                case UrKind::Accept:
                    if (ev.data.u64 != accept_tag(UrKind::Accept)) break;
                    work += r7_epoll_accept<true, Fused>(UrKind::Accept);
                    break;
                case UrKind::TlsAccept:
                    if (ev.data.u64 != accept_tag(UrKind::TlsAccept)) break;
                    if constexpr (HasTls) work += r7_epoll_accept<true, Fused>(UrKind::TlsAccept);
                    break;
                case UrKind::UnixAccept:
                    if (ev.data.u64 != accept_tag(UrKind::UnixAccept)) break;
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
                    self_->sig().wakes_recv++;
                    work++;
                    break;
                case UrKind::Shutdown:
                    signal_shutdown_wake();
                    work++;
                    break;
                case UrKind::Recv: {
                    Client* c = ur_ptr<Client>(ev.data.u64);
                    // ownership is still live. Do not touch even a flag until the owner edge.
                    if (!c || c->ifid_thread() != self_->id() || c->dead() ||
                        c->wb_slot() == Client::kWbMigrationInstalling || find_client_migration(c))
                        break;
                    // EPOLLERR/EPOLLHUP are folded into the read side on purpose: the recv that
                    // follows returns 0 or the real errno, and close_client is then reached through
                    // the one path that already knows how to tear a connection down.
                    if ((ev.events & EPOLLRDHUP) && (!c->is_tls() || !tls_engine(c)))
                        receive_fin(c, false);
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
        if (cqe->user_data != accept_tag(kind)) {
            listener_stale(cqe, kind);
            return;
        }
        if (cqe->res < 0) {
            // Report failed accepts: without the error a resource limit can look like a hung listener.
            self_->sig().accept_err++;
            if (cqe->flags & IORING_CQE_F_MORE) return;
            accept_armed_ref(kind) = false;
            const int error = -cqe->res;
            if (error == EINVAL || error == ENOSYS || error == EOPNOTSUPP) {
                if (!(accept_single_ & accept_bit(kind))) {
                    accept_single_ |= accept_bit(kind);
                    arm_accept(kind);
                    return;
                }
                // A kernel without ACCEPT can still serve the listener via
                // a nonblocking syscall from the owner timer.
                accept_syscall_ |= accept_bit(kind);
            }
            backoff_accept(kind);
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
                    self_->sig()
                        .wakes_recv++;  // a message like any other, on a descriptor of its own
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
                    migration_cancel_result(cqe->user_data, cqe->res);
                    break;
                case UrKind::TlsReadPoll:
                    break;
                case UrKind::TlsWritePoll:
                    break;
                default:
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
                    self_->sig()
                        .wakes_recv++;  // a message like any other, on a descriptor of its own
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
                    migration_cancel_result(cqe->user_data, cqe->res);
                    break;
                default:
                    break;
            }
        }
    }

template <bool HasTls, bool kEp, bool Fused>
    void  IoLoop::r7_on_recv(Client* c, int res) {
    TOMO_R7_PATH();
        c->set_recv_armed(false);  // the kernel has released its pointer
        if (c->bridge_epoch())
            recv_ring_controls[self_->id()]->settle(
                c->bridge_epoch(), res > 0 && static_cast<size_t>(res) < kRbufInitial);
        if (res == -ECANCELED && c->trim_pending() && !c->closing() && !c->dead())
            idle_buffers_.trim_input(*c, false);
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
            } else if (res == -ECANCELED || retryable_socket_completion(res)) {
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
        if (__builtin_expect(c->closing(), false)) {
            // A completion that was already on its way when the close began, or the end of input
            // that the close asked for. It released the buffer; its bytes admit nothing.
            mark_active(c);
            return;
        }
        if (res <= 0) {
            // Only the original Recv CQE releases the kernel's raw buffer pointer. A cancel
            // acknowledgement is insufficient. Migration already consumed its own cancels above.
            if (res == -ECANCELED || retryable_socket_completion(res)) {
                if (res == -ECANCELED) client_buffer_cron(c);
                mark_active(c);
                return;
            }
#ifdef TOMO_CONNRESET_TRACE
            connreset::note(*c, self_->id(), res == 0 ? "recv_eof" : "recv_error",
                            std::source_location::current(), res);
#endif
            if (c->is_tls() && (res == 0 || res == -EIO))
                receive_tls_end(c);
            else if (res == 0)
                receive_fin(c, true);
            else
                close_client(c);
            return;
        }
        c->commit_read(static_cast<size_t>(res));
        // Adaptive receive: count this receive toward the connection's switch back to multishot.
        if constexpr (!kEp)
            if (__builtin_expect(msr_on_, false)) msr_single_recv(c, res);
        if (query_buffer_exceeded(*c)) {
            close_client(c);
            return;
        }
        c->set_last_interaction_s(cached_now_s_);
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
        if (c->dead() || c->closing()) {  // as in on_recv
            tls->abandon_input();
            mark_active(c);
            return;
        }
        if (res <= 0) {
            tls->abandon_input();
            if (retryable_socket_completion(res))
                mark_active(c);
            else if (res == 0 && !tls->handshaking())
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
        if (c->closing()) {
            mark_active(c);  // the active walk sends the rest of an orderly close's output
            return;
        }
        if (retryable_socket_completion(res)) {
            arm_tls_socket_poll<kEp>(c, wanted);
            if (!tls->poll_armed(wanted)) mark_active(c);
            return;
        }
        if (res < 0) {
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
    TOMO_R7_PATH();
        if (__builtin_expect(c->capacity_wait(), false) &&
            (!capacity_turn_ || capacity_turn_->client != c))
            return DispatchResult::NeedInput;
        Server::DispatchPass admission(*srv_, self_->id());
        const auto& controls = admission.controls();
        // While any thread's script is past busy-reply-threshold every thread
        // answers through the restricted busy parser (BUSY / allow-busy commands only).
        if (__builtin_expect(script_busy_active_, false) ||
            __builtin_expect(script_busy_global_->load(std::memory_order_relaxed) != 0, false)) {
            c->discard_parked_head();
            if constexpr (Strict && !kStrictBuild)
                return strict_script_busy_parse(c);
            else
                return script_busy_parse(c);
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
        }
        Rob<kRobWindow>& rob = c->rob();
        wblat::GroupScope wb_group(*c, wb_group_policy());
        LoopSignals& sig = self_->sig();
        const uint32_t pass_rpos = conn.rpos();
        const char* const pass_rbuf = conn.rbuf();
        PassVisit visit(*c, kRobWindow - rob.in_flight());
        limit_wait_visit(c, visit);
        const uint32_t pass_rlen = visit.limit;
        const uint32_t self_id = self_->id();
        auto& costs = *srv_->reorder_learning();
        auto& cost_hints = costs.workers[self_id].hints;
        auto task_free_slots = [&](ThreadCtx& owner) { return self_->fresh_task_slots(owner); };
        auto post_task_quiet = [&](ThreadCtx& owner, const Task& task) {
            if (wb_group_policy())
                wblat::route(*c, rob.at(task.op_id), task.op_id, owner.id(),
                             task.scatter != nullptr);
            return owner.post_task_quiet(self_id, task, sig);
        };
        DispatchResult result = DispatchResult::Progress;
        // Every wait for the connection's own older commands ends the pass through here. After a
        // frame was taken the pass is progress, and the next one gives this answer.
        const auto wait_older = [&](DispatchResult why) {
            if (conn.rpos() == pass_rpos) result = why;
        };
        const bool bounded_output = refresh_output_limit(conn).hard_bytes != 0;
        const uint64_t output_begin = bounded_output ? rob.dispatch_id() : 0;
        bool rotated = false;
        bool head_candidate = !bounded_output;  // only the first unbounded dispatch can be direct
        // Rotate after a request at a window of staged inline buffers. A peer
        // that writes its entire request stream before reading must still be
        // able to feed the oldest command. Shared notifications belong to
        // this IO's scheduler, never to an individual subscriber's omem.
        const bool output_pressure = conn.staged_output_bytes() >= kRobWindow * kWbufInline ||
                                     (controls.live.notify_events && notify_backlog_full());
        // CQ intake and parsing may straddle a completed control command.
        // Refresh before choosing either the clean or observing handlers.
        refresh_notify_config();
        if (__builtin_expect(srv_->climon_armed() != climon_armed_cached_ || climon_pause_armed(),
                             false))
            climon_refresh_armed();
        if (__builtin_expect(notify_config_version_ != controls.live.version ||
                                 (climon_armed_cached_ & ~kClimonRefreshPending) != controls.armed,
                             false))
            return DispatchResult::Progress;
        const uint8_t security_flags = controls.security;
        const bool auth_required = (security_flags & Server::kSecurityAuth) != 0;
        const bool acl_active = (security_flags & Server::kSecurityAcl) != 0;
        const bool notify_armed =
            controls.live.notify_events || controls.live.save_armed || controls.armed;
        const uint64_t pass_max_bulk_len = controls.live.proto_max_bulk_len;
        const bool default_bulk_limit = pass_max_bulk_len == 512ull * 1024 * 1024;
        // IoDrain waits for this whole parse/post pass before opening ExDrain. A task whose
        // owner was sampled here therefore reaches that owner before it can acknowledge.
        const bool lb_pause_this_pass = lb_parse_paused([&] { return c->id(); });
        if (__builtin_expect(lb_pause_this_pass, false)) {
#ifdef TOMO_LB_STALL_DEBUG
            srv_->lb_debug_park(self_id, pass_rlen - pass_rpos);
#endif
            return result;
        }
        // Idle can become a drain while parsing, but that drain cannot commit until this IO's
        // later ACK. A paused sample remains conservative through completion. All per-frame
        // map stamping, demotion and dispatch gates use this same decision; no mixed-stage
        // stamp can escape. The coordinator connection below retains its immediate live gate.
        const bool boundary_pause_this_pass = boundary_dispatch_paused();
        // This IO's own latch on a sealed shard. It cannot change inside a pass, and it shares the
        // one test below that every frame already takes before its first effect.
        const bool sealed_this_pass = srv_->handoff_sealed(self_id);
        const bool gated_this_pass = boundary_pause_this_pass | sealed_this_pass;
        // ONE epoch for the whole parse pass, not one per op. Monotonicity needs the stamps to be
        // non-decreasing along the connection, not distinct: every op this pass parses may share
        // the pass's cut, and the next pass's cut is >= this one because the sequence only moves
        // forward. The freshness floor survives the fold -- the pass starts after the bytes it
        // parses arrived, so no read is ever older than its own arrival, which is what keeps the
        // disjoint-window case (a writer's reply fully precedes the reader's send) correct.
        // EXEC and scripts remain atomic at --atomic 0, including groups admitted after this
        // pass begins. Their future versions must be excluded even if tracking is idle now.
        uint64_t pass_read_cut = srv_->atomic_snapshot();
        // A command that looks at the newest state can have found more than the watermark covers. Then the
        // first read of this pass takes it there.
        bool read_cut_behind = !kStrictBuild && c->seen() > pass_read_cut;
        const auto cover_seen = [&] {
            srv_->atomic_commit_reach(c->seen());
            pass_read_cut = srv_->atomic_snapshot();
            read_cut_behind = false;
        };
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if constexpr (Strict && !kStrictBuild)
            if (test_strict_after_cut_) test_strict_after_cut_();
#endif
        bool pass_hold = false;
        uint8_t pass_hold_bucket = 0;
        uint64_t pass_hold_end = 0;
        uint64_t pass_hold_begun = UINT64_MAX;  // where a hold that this pass took begins
        [[maybe_unused]] bool read_local_batch = false;
        auto begin_hold = [&](uint64_t id) {
            auto& hold = rob.plain_hold();
            if (hold.b_slot == PlainReadHold::kNone) pass_hold_begun = id;
            pass_read_cut = scatter_pool_.plain_hold_begin(
                *srv_, hold, pass_read_cut, static_cast<uint16_t>(id), pass_hold_bucket, self_id);
            pass_hold_end = pass_hold_begun != UINT64_MAX ? pass_hold_begun : hold.b_end;
            pass_hold = true;
        };
        auto prepare_direct = [&](Op& op) {
            head_candidate = false;
            if (rob.in_flight() == 0 && c->nothing_to_write()) {
                auto& fb = c->fill_buf();
                op.arm_direct(fb.data(), fb.cap());
            }
        };
        // One exclusive IO visit. Only its owner can change the connection
        // flags, receive block, ROB frontiers or producer credits. No callback
        // or local command may intervene between opening and posting a lane.
        // The first non-point (including partial input) goes to the normal
        // decoder continuation below, with the actual parser result intact.
        struct Decoded {
            Op* op = nullptr;
            const char* err = nullptr;
            uint32_t pos;
            ParseResult result;
            const CommandSpec* spec = nullptr;
        } tail;
        bool stopped = false;
#if !TOMO_STRICT_BUILD && !defined(TOMO_TORNREG_OFF) && !defined(TOMO_TORNREG_PER_READ)
        if constexpr (!NoBorrow && !Strict) {
            if (!read_local_enabled && !gated_this_pass && !notify_armed && !security_flags &&
                default_bulk_limit && !bounded_output && !output_pressure &&
                !conn.inline_scanned() && !conn.multi_open() && !conn.subscriber_mode() &&
                !conn.blocked() && !conn.has_atomic_group_io() && !conn.scatter_barrier() &&
                !conn.barrier_held_by(BarrierOwner::Publish) && !conn.parse_backpressure() &&
                !conn.capacity_wait() && !capacity_turn_ && !sig.age_sample_rate &&
#ifdef TOMO_CORE_CONCURRENCY_TEST
                !test_owner_publication_ &&
#endif
                pass_rpos < pass_rlen && id_before(visit.begin, visit.end)) {
                using Lane = decltype(self_->task_line().fresh_run(self_id, 0, 0));
                Lane lanes[kMaxThreads];
                bool open[kMaxThreads]{};
                uint32_t owners[kRobWindow], count = 0;
                const auto flags = conn.op_route_flags();
                const bool group = wb_group_policy();
                const auto flush = rob.flush_id();
                OpenWrites* const writes = rob.open_writes();
                if (read_cut_behind) [[unlikely]]
                    cover_seen();
                uint64_t id = visit.begin;
                uint32_t pos = pass_rpos;
                while (pos < pass_rlen && id_before(id, visit.end) && pass_rbuf[pos] == '*') {
                    if (TOMO_TEST_BLOCKED(parser, !admission.current())) {
                        stopped = true;
                        break;
                    }
                    Op* op = rob.prepare_slot<Fused>(id, flags);
                    if (!op) [[unlikely]] {
                        result = DispatchResult::Error;
                        stopped = true;
                        break;
                    }
                    wblat::prepare(*op);
                    const auto pr =
                        resp_parse_t<false, true>(pass_rbuf, pass_rlen, pos, *op, &tail.err, 0, 0,
                                                  &conn.multibulk_frontier());
                    if (pr != ParseResult::Ok) {
                        tail = {op, tail.err, pos, pr};
                        break;
                    }
                    const auto* spec = TOMO_TEST_BEFORE(parser, command_lookup(op->cmd_name()));
                    if (!plain_point(spec, op->argc()) || !command_arity_ok(*spec, op->argc())) {
                        tail = {op, tail.err, pos, pr, spec};
                        break;
                    }
                    if (TOMO_TEST_BLOCKED(selection, !admission.current())) {
                        stopped = true;
                        break;
                    }
                    op->spec = spec;
                    op->cost_width = cost::stamped(cost::parsed_width(*op));
                    if (group) wblat::command(*op, *spec);
                    if constexpr (!kSingleDatabase)
                        multidb_stamp(*srv_, *op, conn.session().db_index);
                    if (TOMO_TEST_BLOCKED(hooks, !admission.current())) {
                        stopped = true;
                        break;
                    }
                    if (srv_->aof().failed()) {
                        tail = {op, tail.err, pos, pr, spec};
                        break;
                    }
                    op->hash = FlatStore::hash_key(op->arg(1));
                    op->shard = srv_->router().shard_of(op->hash);
                    if (TOMO_TEST_BLOCKED(point_commit, !admission.current())) {
                        stopped = true;
                        break;
                    }
                    const auto dst = srv_->worker_of_shard(op->shard);
                    if (!open[dst]) {
                        auto& inbox = srv_->thread(dst).task_line();
                        lanes[dst] = inbox.fresh_run(self_id, self_->task_line().floor(dst),
                                                     uint32_t(visit.end - id));
                        if (lanes[dst].remaining) {
                            open[dst] = true;
                            owners[count++] = dst;
                        }
                    }
                    if (!lanes[dst].append(c, id, -1, nullptr)) [[unlikely]] {
                        // The consumer may have added room. Retry this decoded
                        // frame with the normal fresh check and subscription.
                        tail = {op, tail.err, pos, pr, spec};
                        break;
                    }
                    if (!(spec->flags & CmdFlags::Write)) {
                        if (!pass_hold && id != flush) begin_hold(id);
                        op->set_read_cut(pass_read_cut);
                    } else if (writes) [[unlikely]] {
                        writes->add(
                            flush, id, 1, [&](uint32_t) { return op->hash; },
                            [&] { srv_->atomic_commit_reach(writes->ticket()); });
                    }
                    if constexpr (Fused)
                        if (spec == g_hot_command_specs.set && dst != self_id &&
                            !prebuild::routes.empty())
                            l4prebuild_prepare_set(*op, self_id, dst);
                    if (head_candidate) prepare_direct(*op);
                    wblat::route_first(*op, dst);
                    conn.advance_parse(pos - conn.rpos());
                    ++id;
                }
                if (id != visit.begin) {
                    conn.pin_points(id - 1);
                    rob.publish_points(id);
                    pass_hold_end = id;
                    const auto issued = id - visit.begin;
                    if (visit.pass) visit.pass->used += issued;
                    sig.ops += issued;
                    for (uint32_t i = 0; i < count; ++i) {
                        const auto dst = owners[i];
                        lanes[dst].publish();
                        touch_worker(dst);
                    }
                    mark_active(c);
                }
                if (stopped && result == DispatchResult::Error) force_close_client(c);
                if (stopped && result != DispatchResult::Error && pos != conn.rpos()) {
                    conn.frame_at(pos);
                    if (visit.pass) ++visit.pass->used;
                }
            }
        }
#endif
        // Q gates a visit. Once admitted, the captured bytes and free ROB
        // slots bound this group, including on a resumed capacity turn.
        while (!stopped) {
            if (output_pressure && (conn.rpos() != pass_rpos || rob.dispatch_id() != visit.begin)) {
                rotated = true;
                break;
            }
            if (!conn.has_input(pass_rlen) || !id_before(rob.dispatch_id(), visit.end) ||
                (c->capacity_wait() && !capacity_turn_))
                break;
            // below so live-vs-target remains observable while the dispatch barrier is active.
            // unfinished head must still stop reparsing immediately. Test the private pointer
            // first: all other connections avoid this shared load entirely.
            if (!tail.op &&
                (TOMO_TEST_BLOCKED(parser, !admission.current() || c->scatter_barrier() ||
                                               c->parse_backpressure())))
                break;
            const auto behind_local_mget = [&] {
                return read_local_enabled && rob.local_mget_fence_pending();
            };
            if constexpr (Strict || kStrictBuild)
                if (behind_local_mget()) break;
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
            const bool decoded = tail.op != nullptr;
            Op* op = tail.op;
            bool immediate_stream = false;
            if (!op) {
                if constexpr (Fused) {
                    op = read_local_enabled ? rob.acquire_read_local(conn.op_route_flags())
                                            : rob.acquire<true>(conn.op_route_flags());
                } else {
                    // Unbatched callbacks still use byte replies, including strict dispatch.
                    op = rob.acquire<false>(conn.op_route_flags());
                }
                if (!op) [[unlikely]] {
                    // A full window has a retirement wake. A failed chunk has none.
                    // Still run phase 8 for every older post and its plain read hold.
                    if (!rob.full() && c->has_input()) {
                        force_close_client(c);
                        result = DispatchResult::Error;
                    }
                    break;
                }
                if (bounded_output) op->bind_output(conn.output_account());
                wblat::prepare(*op);
            }
            using DemotionPlan =
                std::conditional_t<Fused, r7_ReadLocalDemotionPlan, EmptyReadLocalDemotionPlan>;
            [[maybe_unused]] std::optional<DemotionPlan> read_local_demotion;
            // A point write can stage its hash without moving any reads.
            // Roll back on every refused attempt, including a partial drain.
            struct StagedWrite {
                Rob<kRobWindow>* target = nullptr;
                ~StagedWrite() {
                    if (target) target->cancel_current_write();
                }
            } staged_write;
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
            // A point needs one lookup. Count every key copied by MGET, including duplicates.
            [[maybe_unused]] uint32_t read_local_lane_demand = 1;
            uint32_t pos = conn.rpos();
            const char* err = nullptr;
            // The authenticated path uses constant-folded parser limits. Pre-AUTH connections
            // use the smaller explicit limits; a nondefault bulk limit selects the bounded parser.
            bool security_check = auth_required && !conn.authenticated();
            ParseResult pr;
            if (tail.op) {
                pos = tail.pos;
                err = tail.err;
                pr = tail.result;
                tail.op = nullptr;
            } else if (__builtin_expect(conn.has_parked_head(), false) &&
                       xshard_restore_head(*srv_, conn, self_id, *op, pos,
                                           security_check ? 0 : pass_max_bulk_len, &err)) {
                pr = err ? ParseResult::Error : ParseResult::Ok;
            } else if (__builtin_expect(conn.has_frame(), false)) {
                pr = conn.rebuild_frame(*op, &err, security_check ? 10 : 1024 * 1024,
                                        security_check ? 16384 : pass_max_bulk_len);
            } else if (__builtin_expect(conn.multibulk_pending(), false)) {
                pr = conn.resume_multibulk(pos, *op, &err, security_check ? 10 : 1024 * 1024,
                                           security_check ? 16384 : pass_max_bulk_len, pass_rlen);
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
                if (behind_local_mget()) break;
                conn.advance_parse(pos - conn.rpos());
                continue;
            }
            if (pr == ParseResult::Incomplete) [[unlikely]] {
                if (pos < pass_rlen && pass_rbuf[pos] == '*') conn.suspend_multibulk();
                conn.note_partial(pass_rlen);
                visit.incomplete = true;
                if (pass_rlen == UINT32_MAX) {
                    if (visit.pass) ++visit.pass->used;
                    finish_locally(c, *op, "ERR command exceeds receive buffer limit");
                    conn.advance_parse(pass_rlen - conn.rpos());
                    c->mark_closing();
                    result = DispatchResult::Error;
                    break;
                }
                // No complete frame was consumed in this pass. The buffered tail is deliberately
                // left in place; only a new recv/readability completion may make it actionable.
                if (conn.rpos() == pass_rpos && pass_rlen == conn.rlen())
                    result = DispatchResult::NeedInput;
                break;
            }
            if (visit.pass) ++visit.pass->used;
            if (pr == ParseResult::Error) [[unlikely]] {
                if (behind_local_mget()) break;
                if (op->reply.size())
                    finish_prebuilt(c, *op);
                else {
                    if (auth_required && !conn.authenticated())
                        err = conn.has_frame()
                                  ? resp_preauth_error(conn.frame_data(), conn.frame_size(), 0,
                                                       pass_max_bulk_len, err)
                                  : resp_preauth_error(pass_rbuf, pass_rlen, conn.rpos(),
                                                       pass_max_bulk_len, err);
                    finish_locally(c, *op, err ? err : "ERR protocol error");
                }
                conn.advance_parse(pass_rlen - conn.rpos());
                c->mark_closing();
                result = DispatchResult::Error;
                break;
            }
            // A refusal keeps this exact range ahead of the unparsed suffix.
            const uint32_t consumed = conn.frame_at(pos);

            // Phase 3: validate command grammar, choose handlers, and stamp the database map.
            const CommandSpec* spec =
                decoded ? tail.spec : TOMO_TEST_BEFORE(parser, command_lookup(op->cmd_name()));
            if (TOMO_TEST_BLOCKED(selection, !admission.current())) break;
            if (!spec) [[unlikely]] {
                if (behind_local_mget()) break;
                conn.advance_parse(consumed);
                if (command_is_cross_protocol(*op)) {
                    close_cross_protocol(c);
                    result = DispatchResult::Error;
                    break;
                }
                command_reply_unknown(*op);
                finish_prebuilt(c, *op);
                continue;
            }
            if (!command_arity_ok(*spec, op->argc())) {
                if (behind_local_mget()) break;
                // Routed containers and SLOWLOG keep a broad container bound in the registry so
                // malformed requests are rejected before ACL and MULTI. On this already-taken
                // cold error path, recover Redis's more specific subcommand name/grammar.
                const bool container_reply = command_reply_container_outer_arity(
                    *op, *spec, auth_required && !conn.authenticated());
                // EXEC ends its transaction also when it is refused for its arguments.
                if (__builtin_expect(conn.multi_session() != nullptr, false))
                    multi_exec_refused_entry(*this, conn, spec);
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
            // frame_at keeps these exact bytes for reparse. Only a local
            // candidate can proceed to the classifier behind a queued MGET.
            if (!(spec->flags & (CmdFlags::ReadLocalEligible | CmdFlags::ReadLocalHash)) &&
                behind_local_mget())
                break;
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
                                              !conn.multi_open() &&
                                              (!Strict || !conn.multi_session()) &&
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
            op->cost_width = cost::stamped(cost::parsed_width(*op));
            if (wb_group_policy()) wblat::command(*op, *spec);
            auto arm_broad = [this](Client* client) { barrier_arm(client, BarrierOwner::Broad); };
            BroadOrderPublication<!Strict || kStrictBuild, decltype(arm_broad)> broad_order(
                arm_broad);
            if constexpr (!Strict || kStrictBuild) {
#ifndef TOMO_BROAD_ORDER_NEGATIVE_CONTROL
                // One predictable test of the already-hot barrier field. The
                // keyed path never scans the ROB, including while publications wait.
                if (__builtin_expect(c->barrier_held_by(BarrierOwner::Publish), false) &&
                    !command_is_publish(*op)) {
                    wait_older(DispatchResult::Waits);
                    break;
                }
                if (__builtin_expect(command_is_broad_admission(*op), false)) {
#if TOMO_STRICT_BUILD
                    if (!strict_older_writes_performed(*c)) {
                        wait_older(wait_performed(*c));
                        break;
                    }
#endif
                    // A broad route conflicts with the entire older prefix, including
                    // local reads and unbarriered scatters. Wait before hooks, snapshot
                    // capture or demotion; owner queue order alone is insufficient.
                    // Completion is enough: replies need not have been flushed.
                    if (command_is_publish(*op)) {
                        // Only older non-publishes order this channel-home FIFO.
                        if (!broad_all_finished<true>(rob)) {
                            wait_older(wait_executed(*c));
                            break;
                        }
                    } else {
                        if (!broad_all_finished(rob)) {
                            wait_older(wait_executed(*c));
                            break;
                        }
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
                if (boundary_pause_this_pass && !multidb_dispatch_allowed(*srv_, *c)) {
                    c->set_boundary_backpressure(true);
                    break;
                }
                multidb_stamp(*srv_, *op, conn.session().db_index);
            }
            // Phase 4: plan local-read admission/demotion before any stateful command hooks.
            if constexpr (Fused)
                if (read_local_enabled && TOMO_TEST_BLOCKED(local_read, !admission.current()))
                    break;
#include "read_local_parse.inc"
            if constexpr (Fused) {
                if (read_local_demotion && read_local_demotion->active() &&
                    read_local_demotion->partial()) {
                    if (__builtin_expect(boundary_pause_this_pass, false) &&
                        !multidb_dispatch_allowed(*srv_, *c)) {
                        c->set_boundary_backpressure(true);
                        break;
                    }
                    // Only older, already-admitted reads are published here. The current frame is
                    // crossed MONITOR/tracking or ACL, so it can be reparsed after the bounded wave
                    // without replaying stateful hooks.
                    read_local_demotion->commit_reads();
                    break;
                }
            }
            if (__builtin_expect(gated_this_pass, false) &&
                ((boundary_pause_this_pass && !multidb_dispatch_allowed(*srv_, *c)) ||
                 (sealed_this_pass && !handoff_admits(*c, *op)))) {
                // No ordinary request may create IO-local fanout or executor work after the first
                // drain acknowledgement, and none that could touch a sealed shard after the latch.
                // Keep the framed head unpublished. Its pin keeps younger frames behind it without
                // a ROB barrier.
                c->set_boundary_backpressure(true);
                break;
            }
            if (TOMO_TEST_BLOCKED(hooks, !admission.current())) break;
            // Phase 5: apply security/persistence gates and lower transactions and IO commands.
            // reparse this frame; the armed gate keys its receipt by ROB number.
            if (__builtin_expect(notify_armed, false)) {
                if (__builtin_expect(climon_armed_gate(c, *op), false)) {
                    if (rob.dispatch_id() == visit.begin && held_at_gate(c)) result = DispatchResult::Held;
                    break;
                }
                // A tracked read is on record now, so whoever changes its keys finds it. What was
                // announced before is shown (notify_shown_first), and this cut covers it.
                if (climon_local_trackers_ != 0) pass_read_cut = srv_->atomic_snapshot();
            }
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
                // Tasks. Non-point routes may touch any key, so move every unresolved local read
                // before any of their lowering paths can publish.
                if (read_local_enabled && read_local_commit_before_lowering) {
                    if (read_local_demotion->active() && !read_local_write_hazard) {
                        rob.extend_current_read_local_owner();
                    }
                    read_local_demotion->commit_reads();
                }
            }
            // A RESP2 subscriber may open no transaction: the subscriber check below refuses it.
            if ((__builtin_expect((spec->flags & CmdFlags::Transaction) != 0, false) &&
                 (!conn.subscriber_mode() || op->resp3() || conn.multi_open())) ||
                __builtin_expect(conn.multi_open(), false)) {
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
                    if (spec->verb() == CommandVerb::Exec && !rob.quiesced() &&
                        (notify_config_armed_ ||
                         (srv_->climon_armed() & Server::kClimonTracking))) {
                        note_strict_wait(StrictOrderEvent::Publish);
                        wait_older(DispatchResult::Waits);
                        break;
                    }
                }
#if TOMO_STRICT_BUILD
#ifndef TOMO_STRICT3_EXEC_NO_WAIT
                if (spec->verb() == CommandVerb::Exec && multi_session_writes(conn) &&
                    !strict_older_writes_performed(conn)) {
                    wait_older(wait_performed(conn));
                    break;
                }
#endif
#endif
                const bool adding_watch = spec->verb() == CommandVerb::Watch;
                if (multi_dispatch_entry(*this, conn, *op, consumed)) {
                    // The Exec barrier is acquired only on a successful post.
                    // WatchAdd keeps the session list until a later reset.
                    if (conn.barrier_held_by(BarrierOwner::Exec) && !adding_watch)
                        conn.release_watch_list();
                    continue;
                }
            }
            const bool config_scatter =
                (spec->flags & CmdFlags::ConfigRoute) && command_config_routes_all_shards(*op);

            // RESP2 enters subscribed mode after its first subscription acknowledgement. Only the
            // Redis subscriber command set is legal until the last subscription is removed.
            const bool subscriber_mode = __builtin_expect(c->subscriber_mode(), false);
            if (subscriber_mode) {
                if (spec->verb() == CommandVerb::Reset) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    climon_reset_client(c, *op);
                    pubsub_start_reset(c, *op);
                    sig.ops++;
                    mark_active(c);
                    break;
                }
                if (op->resp3()) goto subscriber_checks_done;
                const bool subscription_control = spec->verb() >= CommandVerb::Subscribe &&
                                                  spec->verb() <= CommandVerb::Sunsubscribe;
                if (spec->verb() == CommandVerb::Ping) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    pubsub_reply_ping(*op);
                    finish_prebuilt(c, *op);
                    continue;
                }
                if (!subscription_control && spec->verb() != CommandVerb::Quit) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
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
                    const bool publish = (spec->flags & CmdFlags::Publish) != 0;
                    if (publish && (notify_config_armed_ ||
                                    (srv_->climon_armed() & Server::kClimonTracking))) {
                        if (!rob.quiesced()) {
                            note_strict_wait(StrictOrderEvent::Publish);
                            wait_older(DispatchResult::Waits);
                            break;  // Retirement runs in this IO's serve phase.
                        }
                        conn.advance_parse(consumed);
                        self_->note_command(spec->id);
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
                // A FUNCTION form that logs also waits while the log has no room, as an owner's
                // commands do.
                if (__builtin_expect((spec->flags & CmdFlags::OrderedLocal) != 0, false)) {
                    if (rob.in_flight() != 0) {
                        wait_older(DispatchResult::Waits);
                        break;
                    }
                    // Nobody announces to a connection that the log has room again: it stays in
                    // the walk and asks once more in the next pass.
                    if (srv_->aof().configured() && function_logs(*op) &&
                        srv_->aof().holds_command())
                        break;
                }
                // SAVE and a saving SHUTDOWN wait out a client move that can no longer be withdrawn.
                if (__builtin_expect((spec->flags & CmdFlags::Admin) != 0, false) &&
                    server_tail_capture_waits(*srv_, *op))
                    break;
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
                    if (op->argc() == 3 && op->arg(1).eq_icase("sleep") && !rob.quiesced()) {
                        wait_older(DispatchResult::Waits);
                        break;
                    }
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
                // An ACL change that waits for the commands under way has armed its barrier;
                // the last result finishes the slot (climon_fence_begin).
                if (!(acl_command && c->barrier_held_by(BarrierOwner::Climon)))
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
                               (spec->flags & CmdFlags::StreamRoute) &&
                               !blocking_wants_dispatch(*op);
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
                        (__builtin_expect(!(spec->flags & CmdFlags::Blocking) || immediate_stream,
                                          true))) {
                        if (read_cut_behind) [[unlikely]]
                            cover_seen();
                        if (__builtin_expect(
#ifdef TOMO_TORNREG_PER_READ
                                true,
#else
                            !pass_hold,
#endif
                                false) &&
                            (rob.in_flight() != 0 || (spec->flags & CmdFlags::YieldEligible)))
                            [[unlikely]] {
                            begin_hold(rob.dispatch_id());
                        }
                        op->set_read_cut(pass_read_cut);
                        if (immediate_stream) srv_->s1a_note(self_id, 0);
                    }
            }

            if (spec->flags & CmdFlags::Blocking) [[unlikely]] {
                // Only forms that may park need blocking lowering and its connection barrier.
                if (immediate_stream) goto nonblocking_dispatch;
                // A blocking command is a connection barrier, including against older frames.
                // Waiting to issue it until the ROB head preserves same-connection program order
                // without teaching the owner registry about younger operations.
                if (rob.in_flight() != 0) {
                    wait_older(DispatchResult::Waits);
                    break;
                }
                if (read_cut_behind) [[unlikely]]
                    cover_seen();  // XREAD takes the watermark for its cut
                BlockingDispatch dispatch;
                const BlockingPrepare prepared =
                    blocking_prepare(*srv_, *c, *op, rob.dispatch_id(), dispatch);
                if (prepared == BlockingPrepare::Error) {
                    conn.advance_parse(consumed);
                    finish_prebuilt(c, *op);
                    continue;
                }
                pass_fanout(dispatch.nshards);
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
                    self_->task_line().refused.assign(needed, srv_->nthreads());
                    blocking_destroy_unpublished(dispatch.state);
                    capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                    break;
                }
                if (TOMO_TEST_BLOCKED(registration, !admission.current())) {
                    blocking_destroy_unpublished(dispatch.state);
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
                // A unit has no tasks of its own (BlockingState::unit). Refused, it is tried again in every pass.
                if (!dispatch.nshards) (void)capacity_resume_move(c);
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
                                op->arm_direct(fb.data(), fb.cap());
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
                scatter_dispatch.by_worker = true;
                ScatterRoom preflight;
                auto scatter_prepared =
                    xshard_prepare_head(*srv_, conn, *op, scatter_pool_, self_id, scatter_dispatch,
                                        consumed, preflight);
                if (TOMO_TEST_BLOCKED(scatter_commit, !admission.current())) {
                    if (scatter_prepared == ScatterPrepare::Ready)
                        xshard_abandon_unpublished(scatter_dispatch.state, scatter_pool_, self_id);
                    if (preflight.full) self_->task_line().refused = {};
                    c->discard_parked_head();
                    break;
                }
                if (preflight.full) {
                    capacity_wait_join(c);
                    break;
                }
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
                if (scatter_prepared == ScatterPrepare::PrefixWait) [[unlikely]] {
                    wait_older(wait_executed(
                        *c));  // a read of several keys needs no more (own_writes_open)
                    break;
                }
                if (scatter_prepared == ScatterPrepare::Backpressure) [[unlikely]] {
                    // Keep this frame pinned and retry it when a window slot retires. TCP framing
                    // naturally keeps younger frames behind it; no ROB-quiescence barrier is needed.
#if !TOMO_STRICT_BUILD
                    // The line alone pins a refused read. The active walk's script and
                    // group backpressure check would also hold it for a group barrier.
                    if (scatter_dispatch.read_admission) {
                        capacity_wait_join(c, false, false, atomic_window::Wait::Read);
                        break;
                    }
#endif
                    c->set_atomic_backpressure(true);
                    if (!srv_->atomic_can_admit(self_id, scatter_dispatch.force_admission))
                        capacity_wait_join(c);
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
                    // Wait for the ROB head before starting the scatter, keep its frame pinned while
                    // waiting, and arm the barrier against younger frames after publication. Plain
                    // single-wave scatters such as MGET, MSET/DEL groups and direct RENAME post every
                    // task from this IO and do not need this barrier.
                    if (scatter_dispatch.barrier && rob.in_flight() != 0) [[unlikely]] {
                        xshard_abandon_unpublished(scatter_dispatch.state, scatter_pool_, self_id);
                        wait_older(DispatchResult::Waits);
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
                            // The same uninterrupted producer as dispatch_atomic_scatter.
                            if (!preflight.covers(tid, needed[tid]) &&
                                task_free_slots(srv_->thread(tid)) < needed[tid]) {
                                room = false;
                                break;
                            }
                        }
                        if (!room) self_->task_line().refused.assign(needed, srv_->nthreads());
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
                        if (spec->flags & CmdFlags::Write) note_write(*c, *op);
#if TOMO_STRICT_BUILD
                        if constexpr (Fused)
                            if (scatter_dispatch.barrier) order::mark_barrier(*op);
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

                    if (!dispatch_atomic_scatter(c, *op, scatter_dispatch, preflight)) {
                        capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                        break;
                    }
                    self_->note_command(
                        spec->id);  // one public command, not one count per shard task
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
                if (!command_prepare_scan_route(*srv_, *op, self_->id(), c->id(), c)) {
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
            if (TOMO_TEST_BLOCKED(point_commit, !admission.current())) break;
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
                                auto& fb = c->fill_buf();
                                op->arm_direct(fb.data(), fb.cap());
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
                            // Room was proved by local_read_lane_has_room()
                            // above for this very op (run extension at the top of the frame, run head
                            // in the gate chain); nothing between there and here consumes lane room.
                            fused_executor_->enqueue_local_read(c, op_id, read_local_lane_demand);
                            conn.advance_parse(consumed);
                            sig.ops++;
                            mark_active(c);
                            read_local_batch = !read_local_mget_candidate;
                            if constexpr (Strict || kStrictBuild)
                                if (read_local_mget_candidate) break;
                            continue;
                        }
                    }
                }
            }

            // Phase 7. Reserve before assigning a direct region, prebuilding
            // an owner value, stamping a strict ticket or publishing the ROB.
            const uint32_t worker_id = srv_->worker_of_shard(op->shard);
            ThreadCtx& worker = srv_->thread(worker_id);
            bool demotion_reserved = false;
            if constexpr (Fused)
                demotion_reserved = read_local_demotion && read_local_demotion->current_reserved();
            if (!demotion_reserved && !self_->reserve_fresh_task(worker)) {
                self_->task_line().refused.set(worker_id, 1);
                op->disarm_direct();
                if ((pos == pass_rlen || rob.dispatch_id() + 1 == visit.end) &&
                    worker_id != self_id && !self_->task_line().floor(worker_id) &&
                    !worker.task_free_slots(self_id) && op->wb_class != wblat::Heavy) {
                    const auto& slow = srv_->wb_group_thread(worker_id)->slow;
                    const auto starts = slow.starts.load(std::memory_order_acquire);
                    const auto cell = cost::shape(*op);
                    if (!slow.running.load(std::memory_order_acquire) &&
                        !cost_hints.late(worker_id, cell))
                        wb_group.room = {worker_id, unsigned(op->shard), cell,
                                         starts,    srv_->lb_epoch(),    srv_->dispatch_version()};
                }
                capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                break;
            }
            if constexpr (Fused) {
                if (spec->id == g_hot_command_specs.set->id && !prebuild::routes.empty() &&
                    worker_id != self_id && !read_local_enabled)
                    l4prebuild_prepare_set(*op, self_id, worker_id);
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
                prepare_direct(*op);
            }
            if (!demotion_reserved) wblat::route_first(*op, worker_id);
            if (spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) note_write(*c, *op);
            Task t{c, rob.dispatch_id(), -1, nullptr};
#if TOMO_STRICT_BUILD
            if constexpr (Fused) order::publish_nb(*c, *op, false, srv_->atomic_snapshot());
#endif
            rob.publish();
            if (demotion_reserved) {
                if constexpr (Fused) read_local_demotion->post_current(t, worker_id);
            } else {
                worker.post_task_reserved_quiet(self_id, t, sig);
            }
            pass_hold_end = rob.dispatch_id();
#ifdef TOMO_CORE_CONCURRENCY_TEST
            if (test_owner_publication_) test_owner_publication_(t);
#endif
            if constexpr (Fused) {
                // A retry may still take the local lane. Charge only a committed post.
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
            touch_worker(worker_id);
            mark_active(c);
        }
        {
            // Phase 8: notify each touched owner once and finish the pass fingerprint.
            // A read is refused after it has taken its hold. If nothing was dispatched under a new
            // hold, the hold goes at once: only the retirement of a command would give it back
            // later. A FLUSH waits for every hold from before its ticket, and the refused read
            // may be waiting for that very FLUSH.
            if (pass_hold_end == pass_hold_begun)
                scatter_pool_.plain_hold_drop(*srv_, rob.plain_hold(), pass_hold_bucket, self_id);
            else if (pass_hold)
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
        if (bounded_output &&
            conn.output_turn(rob.dispatch_id() - output_begin, rotated && conn.rpos() < pass_rlen))
            enqueue_serve(c);
#if TOMO_STRICT_BUILD
        // A frame that waits until older commands of its connection are finished or retired. The walk
        // asks for that (strict_order_still_held), so the connection stays in it.
        if (conn.strict_order_parked()) wait_older(DispatchResult::WaitsInWalk);
#endif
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
    // Every worker receives accept handoffs, even without a UNIX listener.
    auto run = [&] {
        if (epoll_) {
            if (tls_context_)
                r7_run_loop<true, true, true, true>();
            else
                r7_run_loop<true, false, true, true>();
        } else {
            if (tls_context_)
                r7_run_loop<true, true, false, true>();
            else
                r7_run_loop<true, false, false, true>();
        }
    };
    // Fused owner-batch prefetch is independent of the ordinary IO loop.
    // This thread's owner turns run CONFIG fragments; they apply maxmemory through this binding.
    const FusedExLoop::MemoryConfigBinding memory_config_binding(fused_executor_);
    run();
}

namespace {
void  pin_fused_thread(int cpu, int& error) {
    hw::CpuMask allowed;
    error = allowed.read() ? allowed.pin(cpu) : errno;
}
}

static int  run_fused_server_reordered(Server& srv,
                                                           std::unique_ptr<BootRecovery>& recovery,
                                                           TlsContext* tls_context,
                                                           LateUnixListener& unix_listener,
                                                           ShutdownReportFinalLine& final_report) {
    // Phase 1: allocate loop lifetimes and the stop-aware boot rendezvous.
    const Config& cfg = srv.cfg();
    const uint32_t nthreads = srv.nthreads();
    print_boot_presentation(srv);

    std::vector<std::thread> pool;
    if (g_ring_epoll_mode && !g_ring_boot_fallback) {
        void ring_explicit_epoll(unsigned);
        ring_explicit_epoll(nthreads);
    }
    std::vector<IoLoop> ios(nthreads);
    std::vector<FusedExLoop> executors(nthreads);
    // Goes before the rings: no sync may report to a mailbox that is no more.
    struct SyncsEnd {
        ~SyncsEnd() { storage::Syncer::stop(); }
    } syncs_end;
    // Every parked worker reports either readiness or giving up. Waits and
    // phase advances observe stop, so shutdown during recovery cannot leave
    // main waiting for a readiness arrival from a worker that has exited.
    FusedBootGate boot(nthreads);
    // The Unix owner is placement().ifid_threads().front() with a configured unixsocket,
    // UINT32_MAX otherwise. Read Server's field so the listener attach point and the
    // LB exclusions on unix_owner_tid_ cannot drift.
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
            const int cpu = srv.placement().cpu_of_thread(tid);
            if (cfg.pin_threads) {
                int rc;
                pin_fused_thread(cpu, rc);
                if (rc) {
                    boot.arrive_loaded(tid, false, boot_error("worker pin", tid, cpu, rc));
                    return;
                }
            }
            ThreadCtx& self = srv.thread(tid);
            self.latch_placement(srv.topo());
            bind_thread_arena();
            multi_bind_retry_lane(srv, tid);
            // Bind each physical issuer before its ring is set up, including workers
            // without shards. Neither affinity nor requested size names an owner.
            executors[tid].ring().bind_entry_counters(tid, true);
            ios[tid].ring().bind_entry_counters(tid, false);
            std::string local_error;
            errno = 0;
            bool ok = self.init_task_inbox_local_fused(task_lane_slots(nthreads, srv.nshards()));
            if (!ok) local_error = boot_error("task inbox", tid, cpu, errno);
            if (ok) {
                errno = 0;
                ok = executors[tid].init(&srv, &self);
                if (!ok) local_error = boot_error("owner ring/setup", tid, cpu, errno);
            }
            const bool loading = ok;
            if (ok && recovery->snapshot)
                ok = snapshot_load_owned(*recovery->snapshot, srv, self, local_error);
            if (ok) {
                for (const auto& plan : recovery->increments) {
                    if (!aof_load_owned(*plan, srv, self, local_error)) {
                        ok = false;
                        break;
                    }
                }
            }
            if (loading && !ok) local_error = "persistence load failed: " + local_error;
            if (ok) {
                errno = 0;
                ok = ios[tid].init(&srv, &self, cfg.bind_addr, cfg.port, -1, tls_context);
                if (!ok) local_error = boot_error("IO ring/setup", tid, cpu, errno);
            }
            if (ok) self.bind_io_context(&ios[tid]);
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
            errno = 0;
            if (!ios[tid].activate()) {
                const int code = errno;
                boot.give_up(tid, boot_error("listener activation", tid, cpu, code) +
                                      " port=" + std::to_string(cfg.port) +
                                      " tls-port=" + std::to_string(cfg.tls_port));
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
        if (!error.empty()) std::fprintf(stderr, "startup failed: %s\n", error.c_str());
        const bool interrupted = srv.shutting_down().load(std::memory_order_relaxed);
        if (interrupted) report_graceful_shutdown();
        return interrupted ? 0 : 1;
    }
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
    // Every loader published its last use under the boot mutex. On any
    // earlier failure the caller retains the generation until after join.
    std::string recovery_error;
    if (!recovery->finish(srv.aof(), cfg, recovery_error)) {
        std::fprintf(stderr, "recovery activation failed: %s\n", recovery_error.c_str());
        stop_workers();
        return 1;
    }
    recovery.reset();
    srv.set_loading(false);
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
int run_fused_server_selected(Server& srv, std::unique_ptr<BootRecovery>& recovery,
                              TlsContext* tls_context, LateUnixListener& unix_listener,
                              ShutdownReportFinalLine& final_report) {
    // Keep the boot selector outside the FIFO fused translation unit so priority
    // bodies and callbacks do not enter its unit-wide inlining budget.
    if (srv.cfg().reorder)
        return run_fused_server_reordered(srv, recovery, tls_context, unix_listener, final_report);
    return run_fused_server(srv, recovery, tls_context, unix_listener, final_report);
}
}  // namespace tomo
