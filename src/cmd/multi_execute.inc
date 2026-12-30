// Shared ordinary/tracked EXEC body. The ordinary function keeps its original
// compiler context; Tracked=false erases every timing scope at compile time.
struct DeferBlockingPublication {
    DeferBlockingPublication() { blocking_defer_plain_publication(true); }
    ~DeferBlockingPublication() { blocking_defer_plain_publication(false); }
} defer_blocking_publication;
// A carrier-less fragment is not an error: multi_close_entry posts the watch-release fragment
// of a vanished connection with client=nullptr and op_id=UINT64_MAX, and this function's own
// tail already destroys the state on that path. Only the notify scope wanted an Op, and a
// fragment with no client raises no notifications, so it takes the pointer form.
Op* carrier =
    task.client && task.op_id != UINT64_MAX ? &task.client->rob().at(task.op_id) : nullptr;
#if TOMO_STRICT_BUILD
order::ExecutionScope ord_multi_scope(owner_thread_id, carrier);
#endif
MultiLatencyPart<Tracked> latency_parent(owner_thread_id, carrier);
// Whether there are events is decided here, by the owner's mask. The rows can be older than its last change.
const bool notify =
    carrier && ((carrier->spec->flags & CmdFlags::NotifySelected) || shard.notify_mask());
NotifyExecutionScope notify_scope(shard, carrier, notify);
// Children name themselves as the source of their events even while no scope is open here,
// because their claims count as watches. Take that name back before the child can be freed: a
// later lookup that removes a lapsed key on this shard would follow it.
struct ForgetChildSource {
    Shard& shard;
    ~ForgetChildSource() {
        if (!shard.notify_carrier()) shard.set_notify_context(nullptr, nullptr, 0);
    }
} forget_child_source{shard};
const uintptr_t tagged = reinterpret_cast<uintptr_t>(task.scatter);
auto& state = *reinterpret_cast<MultiExecState*>(tagged & ~kMultiTaskTag);
LiveUntil lifetimes(state.kind == MultiStateKind::Execute &&
#if !TOMO_STRICT_BUILD
                            !multi_only_reads(state) &&  // it has drawn its cut and its instant together
#endif
                            !state.execution_joined[state.slot(shard.id())]
                        ? &state.live_until
                        : nullptr,
                    state.origin_conn_id);
if ((!Arrival || state.first_visit) && state.kind == MultiStateKind::Execute && !state.read_only &&
    state.shards.size() > 1)
    server.note_exec_onewave(owner_thread_id, Server::ExecOnewaveCounter::Invocations);
[[maybe_unused]] auto observation = [&] {
    if constexpr (Diagnostic)
        return ExecPollObservation(state, shard.id(), owner_thread_id);
    else
        return ExecPollOff{};
}();
// ONE EXPIRY CUT FOR THE WHOLE TRANSACTION, on every owner and for every fragment including the
// WATCH phase below -- redis validates watches inside EXEC's own call, under EXEC's snapshot.
// Without this, two identical reads in one EXEC could disagree about the same key. The IO
// registered the instant, so no owner has removed what it still sees. Eviction needs the keys.
const int64_t owner_now_ms = shard.now_ms();
#if TOMO_STRICT_BUILD
// The fallback's time cut is published by the last placer below.
PinnedNowMs now_cut(shard, strict_read_fallback(state) ? 0 : state.now_cut_ms);
#else
PinnedNowMs now_cut(shard, state.now_cut_ms);
#endif
uint8_t& noted = state.execution_noted[state.slot(static_cast<uint32_t>(shard.id()))];
if (!(noted & 1u)) {
#if !TOMO_STRICT_BUILD
    if (state.kind == MultiStateKind::Execute) multi_shield_claims(state, shard);
#endif
    shard.note_execution(owner_domain);
    noted |= 1u;
}
#if TOMO_STRICT_BUILD
if (state.kind == MultiStateKind::Execute && state.read_only && state.shards.size() == 1 &&
    !state.read_cut_sampled) {
    // A single-shard unit samples on its owner, before its first read.
    if (!state.snapshot_registered) state.snapshot = server.atomic_snapshot();
    state.read_cut_sampled = true;
    for (const auto& command : state.commands)
        if (command->scatter) command->scatter->snapshot = state.snapshot;
}
#endif
if (__builtin_expect(atomic_tripwire_enabled(), false) && !(noted & 2u)) {
    multi_tripwire_fragment_begin(state, shard);
    noted |= 2u;
}
step_wait_known = false;
const auto retry = [&](ExecPollWait wait = ExecPollWait::Dependency) {
    MultiOwnerRetryNode& node =
        state.owner_retries[state.slot(shard.id())];  // read by multi_waits_for_step
    node.wait_reason = static_cast<uint8_t>(wait);
    node.wait_rings = step_wait_known;
    if constexpr (Diagnostic) observation.record(wait);
    const auto sid = static_cast<uint32_t>(shard.id());
    bool arriving = false;
    if constexpr (Arrival)
        arriving = !state.first_visit && state.kind == MultiStateKind::Execute &&
                   (!state.read_only TOMO_STRICT_LEAN_ARRIVING(state)) &&
                   state.shards.size() != 1 &&
                   state.watch_arrived.load(std::memory_order_acquire) != state.shards.size();
    return state.watch_shard_done[state.slot(sid)] || arriving ||
                   (state.execution_noted[state.slot(sid)] & 16u)
               ? MultiTaskResult::RetrySoon
               : MultiTaskResult::Retry;
};
MultiWatchMapScope transaction_map(state.database_watch.empty() ? nullptr
                                                                : state.database_map.get());
if (!state.watch_phase_done.load(std::memory_order_acquire)) {
    ExecPollWait diagnostic_wait = ExecPollWait::Dependency;
    if (!execute_watch_phase<Arrival>(state, shard, promoter, &diagnostic_wait))
        return retry(diagnostic_wait);
    if (!state.watch_phase_done.load(std::memory_order_acquire))
        return retry(ExecPollWait::Placement);
}
#if !TOMO_STRICT_BUILD
// An EXEC that only reads has a cut and an instant of its own, drawn when all its owners had
// got to it. Until then its instant was the IO's.
const bool only_reads = multi_only_reads(state);
if (only_reads && !multi_read_ready(state, shard, noted, owner_now_ms))
    return retry(ExecPollWait::Dependency);
#endif
// It has all its places, and the last placer has drawn its instant. With one owner that is the clock of the step in
// which the first command runs.
if (state.kind == MultiStateKind::Execute && !state.read_only && state.shards.size() == 1 &&
    state.shard_cursors[state.slot(static_cast<uint32_t>(shard.id()))] == 0)
    multi_judge_at(state, owner_now_ms);
PinnedNowMs unit_time(shard, state.instant_ms);

if (state.kind == MultiStateKind::Execute &&
    state.decision.phase.load(std::memory_order_acquire) == TxnPhase::Executing)
    noted |= 8u;  // owner-local start: plain writers may no longer pass this shard

// TEST HOOK (DEBUG ATOMIC-FANOUT-DEFER), the MULTI half. Park every fragment of this
// transaction except the one on its lead shard until the deadline, so the foreign transaction
// the battery races really does commit BETWEEN two fragments of one in-EXEC read. It sits
// AFTER the watch phase and this owner's start bit deliberately: the order permits plain writes
// before owner start, so parking earlier does not hold the read claims being tested.
// The watch phase is an all-participants barrier, so parking
// ahead of it would hold the lead back too and no fragment would run early. A park, not a
// stall -- Retry re-queues the task on multi_retries_ and the owner returns to its queue, so
// the writer is free to execute and publish its ticket inside the window. Off, this is one
// load of a word the task has already touched.
if (__builtin_expect(state.debug_fanout_deadline != 0, false) &&
    shard.id() != state.debug_fanout_lead && now_ns() < state.debug_fanout_deadline)
    return retry(ExecPollWait::Delay);

#if TOMO_STRICT_BUILD
order::ReadCollect* strict_read =
    state.strict_reads ? &state.strict_reads[state.slot(shard.id())] : nullptr;
if (strict_read) {
    if (!strict_read->started) strict_read->broad = state.strict_broad;
    strict_collect_enter(
        *strict_read, shard,
        strict_read_fallback(state) ? state.strict_claim_cut : server.atomic_snapshot(),
        state.now_cut_ms, strict_read_fallback(state));
}
PinnedNowMs strict_time(shard, strict_read ? strict_read->now : 0);
order::ReadCollectScope strict_collect_scope(strict_read);
#endif

const uint32_t shard_id = static_cast<uint32_t>(shard.id());
std::vector<uint32_t>& command_list = state.shard_commands[state.slot(shard_id)];
uint32_t& cursor = state.shard_cursors[state.slot(shard_id)];
if (state.kind != MultiStateKind::Execute || state.final_reply == MultiFinalReply::ExecAbort ||
    state.watch_failed.load(std::memory_order_acquire)) {
    cursor = static_cast<uint32_t>(command_list.size());
}

// Stack-local only. A deferred SET is the sole command of a single-shard
// transaction. No task boundary separates preparation from the winning CAS.
KvObj* deferred_set = nullptr;
const bool in_place = cursor == 0 && !command_list.empty() &&
                      multi_runs_in_place(state, shard, command_list);
while (cursor < command_list.size()) {
    MultiCommand& command = *state.commands[command_list[cursor]];
    MemoryRuleScope memory_rule(shard.store(), command.queued.spec, state.memory_admitted);
    MultiWatchMapScope command_map(command.watch_map.get());
    if (command.finished.load(std::memory_order_acquire)) {
        cursor++;
        continue;
    }
    const uint32_t stage = command.stage.load(std::memory_order_acquire);
    uint8_t& done = command.shard_done[command.shard_done.size() == 1 ? 0 : shard_id];
    if (command.kind == MultiCommandKind::Xshard) {
        if (!state.decision.aborted.load(std::memory_order_acquire) &&
            command.scatter->kind == Kind::Sort && command.scatter->sort_options.deref &&
            !multi_touch_key(state, shard, 0, {}, false, true))
            return retry();
        // Membership is published with `stage`, not discovered from ScatterState::groups.
        // The latter is a reusable table: source/gather/apply transitions rewrite it on the
        // last owner of the old stage.  Reading it from a barrier-only task before the release
        // store below races that rewrite and can execute a partially built SORT gather group.
        if (!multi_xshard_stage_has_group(command, stage, shard.id())) {
            if (command.finished.load(std::memory_order_acquire)) continue;
            return retry(ExecPollWait::Stage);
        }
        if (done == stage + 1) {
            if (command.finished.load(std::memory_order_acquire)) continue;
            return retry(ExecPollWait::Stage);
        }
        if (!state.decision.aborted.load(std::memory_order_acquire)) {
            ShardGroup& group = *group_for(*command.scatter, shard.id());
            const bool writes =
#if TOMO_STRICT_BUILD
                strict_command_writes(command);
#else
                command.queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite);
#endif
            if (group.count == 0 || command.scatter->kind == Kind::DatabaseInfo) {
                if (!multi_touch_key(state, shard, 0, {}, false, true)) return retry();
            } else if (!sort_deref_gathering(*command.scatter)) {
                for (uint32_t i = 0; i < group.count; ++i) {
                    const KeyRef& key =
                        command.scatter->keys[command.scatter->key_order[group.begin + i]];
                    const Slice bytes = command.op->arg(key.arg);
                    // A source can become a phase-two write (pop/move/rename).
                    // Conservatively resolve all keyed write-child roles as Write.
                    if (!multi_touch_key(state, shard, key.hash, bytes, writes) ||
                        (writes && !shard.watch_txn_write_ready(bytes, state)))
                        return retry();
                    // Its phase-one image is a read dependency until install.
                    if (!multi_touch_key(state, shard, key.hash, bytes, false)) return retry();
                }
            }
            // The other children ask the gate of a save key by key (prepare_write_key).
            if (writes) switch (xshard_snapshot_prepare(*command.scatter, *command.op, shard)) {
                    case FlatStore::SnapshotWriteResult::Pending:
                        return retry();
                    case FlatStore::SnapshotWriteResult::Error:
                        state.decision.aborted.store(true, std::memory_order_release);
                        command.scatter->aborted.store(true, std::memory_order_release);
                        break;
                    case FlatStore::SnapshotWriteResult::Ready:
                        break;
                }
        } else
            command.scatter->aborted.store(true, std::memory_order_release);
        if (notify) multi_notify_source(shard, *command.op, command.notify_order_base);
        const Task child_task{state.client, task.op_id, shard.id(), command.scatter};
        bool execute_child = !state.decision.aborted.load(std::memory_order_acquire);
        if (execute_child && command.scatter->atomic_pop && command.scatter->phase == 2) {
            ShardGroup* group = group_for(*command.scatter, shard.id());
            if (!group || group->count != 1) std::abort();
            const uint32_t pos = command.scatter->key_order[group->begin];
            const KeyRef& selected = command.scatter->keys[pos];
            const MultiPrepareWrite prepared = prepare_write_key(
                server, state, shard, command.op->arg(selected.arg), selected.hash, owner_thread_id,
                command.scatter, &command.scatter->watch_refs);
            if (prepared == MultiPrepareWrite::Retry) return retry();
            if (prepared == MultiPrepareWrite::Error) {
                state.decision.aborted.store(true, std::memory_order_release);
                command.scatter->aborted.store(true, std::memory_order_release);
                execute_child = false;
            }
        }
        ScatterTaskResult executed = ScatterTaskResult::Complete;
        const uint64_t slow_started =
            execute_child ? multi_slowlog_start(state, owner_thread_id) : 0;
        if (execute_child) {
            MultiLatencyPart<Tracked> latency_child(owner_thread_id, command.op.get());
            if (command.scatter->kind == Kind::DatabaseInfo)
                multi_collect_database_stats(state, command, shard);
            else
                executed =
                    shard.has_watches()
                        ? watch_execute_scatter(child_task, shard, *command.op, owner_thread_id)
                        : xshard_execute(child_task, shard, *command.op, owner_thread_id);
        }
        multi_slowlog_part(command, slow_started);
        if (executed != ScatterTaskResult::Complete) return retry();
        done = static_cast<uint8_t>(stage + 1);
        const MultiChildFinish finished =
            xshard_multi_child_complete(*command.scatter, *command.op, owner_thread_id);
        if (finished == MultiChildFinish::PhaseAdvanced) {
            const uint32_t next_stage = stage + 1;
            if (next_stage >= MultiCommand::kXshardStages) std::abort();
            // xshard_multi_child_complete has finished rebuilding groups.  Snapshot their
            // membership first; the release store then publishes both the group contents and
            // this immutable routing decision to every retrying transaction fragment.
            xshard_multi_child_capture_groups(*command.scatter,
                                              (*command.xshard_stage_groups)[next_stage]);
            command.stage.store(next_stage, std::memory_order_release);
            multi_local_runnable(state, shard.id(), promoter);
            if (command.participants.size() > 1)
                multi_ring_participants(state, owner_thread_id, true, MultiWaveBell::General,
                                        &command.participants);
        } else if (finished == MultiChildFinish::Final) {
            if (notify) notify_xshard_finished(shard, *command.op, *command.scatter);
            if (!kSingleDatabase && command.scatter->kind == Kind::DatabaseInfo &&
                command.watch_map) {
                // SWAPDB publishes the live map only at the transaction's final decision.
                // INFO must label this command's physical counts using the map at its own
                // position in EXEC, including earlier swaps but excluding later ones.
                WorkError error;
                if (first_error(*command.scatter, error)) {
                    reply_work_error(*command.op, error);
                } else {
                    DatabaseStatsTable physical{}, visible{};
                    for (uint32_t i = 0; i < command.scatter->nsub; ++i) {
                        const auto* aux = command.scatter->groups[i].aux;
                        if (!aux || !aux->database_stats) continue;
                        for (unsigned db = 0; db < physical.size(); ++db) {
                            const auto& row = (*aux->database_stats)[db];
                            physical[db].keys += row.keys;
                            physical[db].expires += row.expires;
                            physical[db].ttl += row.ttl;
                            physical[db].subexpiry += row.subexpiry;
                        }
                    }
                    for (uint32_t db = 0; db < server.cfg().databases; ++db)
                        visible[(*state.database_map)[db]] = physical[(*command.watch_map)[db]];
                    command_info_with_databases(server, *command.op, visible);
                }
            } else {
                assemble_final(*state.client, *command.op, *command.scatter, nullptr, nullptr,
                               nullptr);
            }
            multi_slowlog_finish(state, command, owner_thread_id);
            command.finished.store(true, std::memory_order_release);
            multi_local_runnable(state, shard.id(), promoter);
            if (command.participants.size() > 1)
                multi_ring_participants(state, owner_thread_id, true, MultiWaveBell::General,
                                        &command.participants);
        }
        continue;
    }
    if (done == stage + 1) {
        if (command.finished.load(std::memory_order_acquire)) continue;
        return retry(ExecPollWait::Stage);
    }
    MultiLatencyPart<Tracked> latency_child(
        owner_thread_id, command.kind == MultiCommandKind::IoLocal ? nullptr : command.op.get());
    const uint64_t slow_started = multi_slowlog_start(state, owner_thread_id);
    bool executed = true;
    if (state.decision.aborted.load(std::memory_order_acquire)) {
        // Still join the command barrier; another owner may already have installed a
        // private candidate which the shared abort flag will hide.
    } else if (command.kind == MultiCommandKind::Local || command.kind == MultiCommandKind::Scan) {
        executed = !(in_place && TOMO_EXEC_IN_PLACE_REFUSE(command)) &&
                   execute_local_command(server, state, command, shard, owner_thread_id,
                                         &deferred_set, in_place);
    } else {
        executed = execute_cross_command(server, state, command, shard, owner_thread_id, stage);
    }
    multi_slowlog_part(command, slow_started);
    if (!executed) {
        if (!in_place) return retry();
        multi_refused_in_place(state, command, shard);
    }
    done = static_cast<uint8_t>(stage + 1);
    latency_child.finish();
    const bool advanced = finish_command(state, command, stage, owner_thread_id);
    if (advanced) multi_local_runnable(state, shard.id(), promoter);
    multi_ring_participants(state, owner_thread_id, advanced && command.participants.size() > 1,
                            MultiWaveBell::General, &command.participants);
}

#if TOMO_STRICT_BUILD
if (strict_read && !strict_multi_read_join(state, shard)) return retry(ExecPollWait::Stage);
#endif
uint8_t& joined = state.execution_joined[state.slot(shard_id)];
if (!joined) {
    joined = 1;
    // Refused, by this part or by another. Whoever waits for its keys need not wait for the last part.
    if (__builtin_expect(state.decision.aborted.load(std::memory_order_relaxed), false))
        multi_ring_participants(state, owner_thread_id);
    // An EXEC that only reads can read at a later instant than its watches were checked at. A
    // deadline in between is a change of the key, and the last join below looks for those.
    if (multi_only_reads(state)) (void)multi_check_watches(state, shard);
#if !TOMO_STRICT_BUILD
    multi_keep_reads(state, shard, false);  // this owner has read all it had to
#endif
    // Each shard emits its AOF fragment exactly once, under the same join guard that
    // publishes its list's owner work; a failed emit is this owner's vote to abort, which the
    // finalizer turns into the transaction's decision.
    if (!multi_aof_emit_fragment(state, shard)) aof_abort_group(state.aof_group);
    lifetimes.hand_over();
    // This first barrier publishes every list's owner work before the one commit decision.
    // tasks_pending remains the post-decision lifetime barrier for state and reservations.
    if (state.lists_pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        bool expected = false;
        if (state.finalizer_claimed.compare_exchange_strong(expected, true,
                                                            std::memory_order_acq_rel)) {
            // A read-only unit has no validation claim. All fragment reads
            // happen-before this last join; catch a write after placement
            // before discarding WATCH entries or publishing a non-null reply.
            // The cleanup of a closed connection's watches also ends here. It has no reply, and the
            // owners that removed them may have dropped the client's last reference.
            if (state.kind == MultiStateKind::Execute && state.read_only &&
                !state.watched.empty() && state.client->watch_dirty()) {
#if TOMO_STRICT_BUILD && !defined(TOMO_STRICT3_WATCH_NO_X)
                // Close/RESET also release WATCH through this join, with no
                // reply carrier. Rule W applies only to an actual EXEC reply.
                if (carrier) carrier->ord_record_x(server.atomic_commit_drawn());
#endif
                state.watch_failed.store(true, std::memory_order_release);
            }
            if (state.watch_failed.load(std::memory_order_acquire))
                state.decision.aborted.store(true, std::memory_order_release);
            // One of its keys has ended since it was judged alive: start over.
            CommandClock::Deciding deciding;
            if (state.kind == MultiStateKind::Execute && !in_place &&
                !state.decision.aborted.load(std::memory_order_acquire) &&
                !LiveUntil::still(state.live_until, deciding, owner_thread_id) &&
                multi_starts_over(state)) {
                uint64_t undecided = 0;
                state.decision.epoch.compare_exchange_strong(undecided, kAtomicCancelledEpoch,
                                                             std::memory_order_acq_rel);
                state.decision.aborted.store(true, std::memory_order_release);
            }
            // Every owner has staged its fragment or voted. What the log cannot carry whole must
            // not commit: no reply of a child, notification or ticket has left this join yet.
            // strict13aof: the GCMT's commit-order slot, before the decision can be visible, is
            // the last thing the log can refuse.
            if (state.aof_group && !state.decision.aborted.load(std::memory_order_acquire) &&
                state.final_reply == MultiFinalReply::Exec &&
                (state.aof_group->aborted.load(std::memory_order_acquire)
#if TOMO_STRICT_BUILD
                 || !aof_context || !aof_prepare_commit(server.aof(), state.aof_group, *aof_context)
#endif
                     )) {
                state.final_reply = MultiFinalReply::ExecDiskError;
                state.decision.aborted.store(true, std::memory_order_release);
            }
            if (!state.decision.aborted.load(std::memory_order_acquire) &&
                state.final_reply == MultiFinalReply::Exec) {
                assemble_ownerless_replies<Tracked>(state, owner_thread_id);
                // All owners joined their notification records. Stamp these
                // writes before publishing the decision: maintenance can reap
                // an elapsed TTL as soon as the transaction becomes visible.
                // Sealing only at IO retirement would give the older self-write
                // a newer stamp than that expiry, suppressing it under NOLOOP.
                if (notify) notify_tracking_commit(*carrier);
#if TOMO_STRICT_BUILD
                const uint64_t ticket = [&]() -> uint64_t {
                    // STRICT4MK item 2: a strict read-only unit (optimistic or
                    // claimed) installs no version, publishes nothing and has no
                    // WATCH or AOF group: it decides at the current prefix, an
                    // already published ticket, instead of reserving a new one.
                    // The CAS still arbitrates against a wound; claims die when
                    // the decision word is non-zero, exactly as with a ticket.
                    if (strict_read_decides_without_ticket(state)) {
                        if (const uint64_t m = server.atomic_snapshot()) {
                            uint64_t undecided = 0;
                            if (!state.decision.epoch.compare_exchange_strong(
                                    undecided, m, std::memory_order_acq_rel))
                                return 0;
                            return m;
                        }
                    }
                    // A read-only unit still uses the existing decision/lifetime
                    // protocol. Its bookkeeping ticket is not a performed write
                    // and must not make its reply wait behind an unrelated M gap.
                    // A dirty WATCH's explicit X, recorded above, is retained.
                    order::ExecutionScope completion_scope(
                        owner_thread_id,
                        state.strict_reads && !state.has_publication ? nullptr : carrier);
                    return
#else
                aof_deciding(state.aof_group);
                const uint64_t ticket =
#endif
                        server.atomic_commit_group_cas(state.decision.epoch, [&] {
                            // Install a queued pause before publishing the read/GC
                            // watermark. Otherwise a committed TTL can be reaped
                            // between the owner decision and IO reply retirement.
                            // Only the winning attempt may change global pause state.
                            for (const auto& command : state.commands) {
                                if (command->kind != MultiCommandKind::IoLocal) continue;
                                const uint64_t started =
                                    multi_slowlog_start(state, owner_thread_id);
                                if (command_client_pause(server, *command->op,
                                                         state.now_cut_mono_ms, owner_thread_id)) {
                                    command->io_effect_done = true;
                                    multi_slowlog_part(*command, started);
                                    multi_slowlog_finish(state, *command, owner_thread_id);
                                }
                            }
                            if (deferred_set)
                                shard.store().exec_commit_overwrite(
                                    deferred_set, state.commands.front()->op->arg(2));
                            if (state.database_publish)
                                server.databases().publish_prepared(
                                    std::move(state.database_publish));
                        });
#if TOMO_STRICT_BUILD
                }();
#endif
                deciding.done();
                if (!ticket) {
                    state.decision.aborted.store(true, std::memory_order_release);
                    abort_multi_children(state);
#if TOMO_STRICT_BUILD
                    if (aof_context && aof_context->ring)
                        aof_abort_prepared(server.aof(), state.aof_group, *aof_context->ring);
                    else
                        aof_abort_group(state.aof_group);
#else
                    if (aof_context && aof_context->ring)
                        aof_abort_decided(server.aof(), state.aof_group, *aof_context->ring);
                    else
                        aof_abort_group(state.aof_group);
#endif
                } else {
                    if (state.aof_group) state.aof_reads.give_to(*state.aof_group);
                    if (aof_context)
                        (void)aof_commit_group(server.aof(), state.aof_group, ticket, *aof_context);
                    // Private pushes must never claim a blocked client. Once
                    // the CAS wins, sweep participant registries on their owners.
                    // Order this commit's data before the waiter-count reads, so a
                    // concurrently registering waiter is either seen here or sees the data in
                    // its own post-add reprobe (Shard::blocking_publish_fence / has_waiters).
                    Shard::blocking_publish_fence();
                    ThreadCtx& self = server.thread(owner_thread_id);
                    for (int32_t sid : state.shards) {
                        Shard& participant = server.shard(sid);
                        if (participant.has_blocking_waiters())
                            blocking_post_ready(server, self, self.ring(), participant);
                    }
                }
            } else {
                // Child entries no longer point at the parent's abort word, because doing so
                // made a normal child error abort every other command. A genuine transaction
                // abort still has to decide all of them before reservations are finalized.
                abort_multi_children(state);
                aof_abort_group(state.aof_group);
            }
            state.doomed =
                state.decision.epoch.load(std::memory_order_acquire) == kAtomicCancelledEpoch;
#if TOMO_STRICT_BUILD
            if (state.strict_reads && state.kind == MultiStateKind::Execute) {
                // Item 7: one count per event, once per attempt (finalizer).
                strict_order_note(server, owner_thread_id, StrictOrderEvent::MkreadAttempts);
                if (strict_read_fallback(state)) {
                    if (!state.strict_claim_first || state.strict_lean_fallback)
                        strict_order_note(server, owner_thread_id,
                                          StrictOrderEvent::MkreadFallbacks);
                } else if (state.strict_collect_failed.load(std::memory_order_acquire))
                    strict_order_note(server, owner_thread_id, StrictOrderEvent::MkreadRetries);
            }
#endif
            state.finalized.store(true, std::memory_order_release);
            multi_local_runnable(state, shard.id(), promoter);
            multi_ring_participants(state, owner_thread_id);
            // Every owner has joined and the one commit decision is made: nothing this
            // transaction writes can land on a shard after this point, so it can no longer
            // straddle a snapshot cut. Closed here, on an OWNER, not at reply retirement.
            server.atomic_apply_close(owner_thread_id, state.apply_open);
        }
    }
}
if (!state.finalized.load(std::memory_order_acquire)) return retry(ExecPollWait::Decision);
finalize_reservations(state, shard, promoter);
#if TOMO_STRICT_BUILD
if (strict_read && !strict_read->cardinalities.empty() && !state.doomed)
    pfcount_refresh_accepted(shard, *strict_read);
#endif
#if !TOMO_STRICT_BUILD
if (state.kind == MultiStateKind::Execute) state.claims[state.slot(shard.id())].shield.drop();
#endif
complete_multi_owner_record_refs(state, owner_thread_id);
latency_parent.finish();
if constexpr (Diagnostic) observation.record(ExecPollWait::Complete);
if (state.tasks_pending.fetch_sub(1, std::memory_order_acq_rel) != 1)
    return MultiTaskResult::Complete;
expiry_instant_close(state);  // before a retry or the reply can retire the state

if (task.op_id == UINT64_MAX) {
    destroy_multi_state(&state);
    return MultiTaskResult::Complete;
}
#if TOMO_STRICT_BUILD
if (state.strict_blocking_origin && !state.doomed && state.commands.size() == 1) {
    const auto& reply = state.commands.front()->op->reply;
    const std::string_view bytes(reply.data(), reply.size());
    if (bytes == "*-1\r\n" || bytes == "_\r\n" ||
        (blocking_last_look(state.strict_blocking_origin) && bytes.starts_with("-WRONGTYPE"))) {
        // A concurrent delete can remove every ready stream before the new
        // instant. Resume waiting with the original deadline and cursors.
        state.strict_blocking_repark = true;
        state.exec_op_id = task.op_id;
        multi_post_retry(state, owner_thread_id);
        return MultiTaskResult::Complete;
    }
}
#endif
if (state.doomed ||
    (state.has_publication && !state.decision.aborted.load(std::memory_order_acquire) &&
     state.final_reply == MultiFinalReply::Exec)) {
    state.exec_op_id = task.op_id;
    multi_post_retry(state, owner_thread_id);
    return MultiTaskResult::Complete;
}
return MultiTaskResult::Final;
