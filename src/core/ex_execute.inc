// Shared ExLoop task-dispatch body. ex_loop.h includes it inside execute/execute_timed;
// cmd/latency_tracking.cc includes it inside execute_latency. It is not a translation unit.
// The enclosing templates supply Fused, IofusedPrivateQueue, Timed and
// LatencyTracking, plus the Task named t and the executor's fields/helpers.
//
// Contract: the active executor thread may call this with a live Task/Client/ROB generation.
// Recheck routing before any store access; only the current shard owner executes a write.
// Park same-connection predecessors before installing transaction state. true means this
// invocation has handled or transferred responsibility (possibly to a retry/commit/AOF queue),
// not necessarily completed the reply. false leaves retry ownership with the caller, which
// must hold younger ordered work. Done is release-published only after the reply is complete;
// the IO owner's acquire permits retirement. Queue allocation exceptions are not handled here.
// With `others`, t is one part of a unit, and they are the parts that have not been started yet.
if constexpr (!Yielding)
    if (t.scatter && !others && execute_unit<IofusedPrivateQueue, Timed, LatencyTracking>(t))
        return true;
#if TOMO_STRICT_BUILD
order::ExecutionScope ord_scope(self_->id(), t.client ? &t.client->rob().at(t.op_id) : nullptr);
#endif
// Phase 1: validate ownership before dispatching tagged transaction or cleanup work.
Server::ClientWorkScope client_work(*srv_, self_->id());
if (read_local_enabled()) srv_->drain_local_access(self_->id());
// Forwarding, rather than a request epoch, resolves the route-read/enqueue race.  This check
// must precede every shard dereference, including tagged MULTI and ownerless cleanup tasks.
if (forward_stale_task<IofusedPrivateQueue>(t)) {
    cost_gap();
    return true;
}
#if TOMO_STRICT_BUILD
if (strict_gate_or_park(t)) {
    cost_gap();
    return true;
}
#endif
if (multi_task_tagged(t)) {
    cost_gap();
    Shard& shard = srv_->shard(t.shard);
    shard.set_cached_now_ms(cached_now_ms_);
    // A remote decision may arrive midway through an inbox batch. Give
    // a previously refused markless waiter the newly opened gap before
    // this fresh unit places. A refusal closes chaining only; the note
    // never becomes an additional placement predicate.
    if (shard.txn_boundary_notes() && !multi_retries_.chaining && !multi_task_continuation(t))
        service_txn_boundary<IofusedPrivateQueue>();
    // A transaction fragment must not pass an older same-connection task parked in either
    // retry index on this shard. Otherwise EXEC can read before an earlier cross-shard DEL.
    // An ownerless WATCH teardown (null client) has no connection order or ROB to consult.
    //
    // It is asked once, before the part does anything here. After that it can stand in the line of a key, or
    // hold the key, and others wait for it. If it then waited for an older command of its own connection, and
    // that one for one of the others, nobody would ever go on (docs/design/key-claims.md, rule 1). An older command
    // can turn up late: while a save is under way, single writes wait beside the lane that brought them. It
    // shares no key with this part, or this part would have come after it on the same shard.
    if (t.client && !multi_task_begun(t)) {
        Op& carrier = t.client->rob().at(t.op_id);
        if (has_parked_predecessor(t, carrier, t.shard)) {
            if (__builtin_expect(srv_->debug_exec_poll(self_->id()), false))
                multi_exec_poll_dispatch_wait(t, self_->id());
            park_atomic_task(t);
            return true;
        }
        // An older same-connection unit may already have installed here without deciding,
        // leaving nothing in the parked indexes. Its candidate can still be withdrawn:
        // MSETNX can find a key on another owner, and any group can fail on OOM/maxmemory.
        // atomic_resolve_internal's own_private overlay is connection-scoped, so this
        // transaction could otherwise copy that undecided value and commit it permanently.
        //
        // Park at dispatch before this fragment installs anything, never holding a half-applied
        // command. The older unit can never wait on this fragment: its fragment drains first
        // on every shard, and parked_predecessor_in keeps this one behind it if it is deferred.
        // Parking in prepare_write_key deadlocked: the transaction held partial installs while
        // waiting on an older group whose order-blind key probe waited on those installs.
        if (TOMO_STRICT_LEAN_OWN_PARK(t)
                __builtin_expect(shard.store().atomic_has_records(), false) &&
            shard.store().atomic_has_foreign_unit_undecided(
                t.client->id(),
                [&t](const AtomicEntry& entry) { return multi_task_owns_record(t, entry); })) {
            shard.stats().atomic_exec_order_holds++;
            if (__builtin_expect(srv_->debug_exec_poll(self_->id()), false))
                multi_exec_poll_dispatch_wait(t, self_->id());
            step_wait_known = true;  // the older unit's decision
            park_atomic_task(t);
            return true;
        }
    }
    // The no-touch answer is PER TASK; a MULTI body inherits the transaction owner's.
    if (__builtin_expect(maxmemory_enabled_, false)) {
        const bool no_touch = t.client && t.client->rob().at(t.op_id).no_touch();
        shard.store().set_task(no_touch, false);  // an EXEC sets the memory rule (MemoryRuleScope)
        if (no_touch) srv_->climon_note_no_touch();
    }
    if (aof_manager_) aof_manager_->open_receipts(self_->id());
    const MultiTaskResult result = finish_multi_store(
        shard, execute_multi_unit(t, shard, [](void* loop, MultiOwnerRetryNode& next) {
            static_cast<ExLoop*>(loop)->promote_multi_retry(next);
        }));
    if (result == MultiTaskResult::RetrySoon) {
        queue_fast_multi_retry(t);
        service_multi_chain<IofusedPrivateQueue>();
        return true;
    }
    if (result == MultiTaskResult::Retry) {
        queue_multi_retry(t);
        service_multi_chain<IofusedPrivateQueue>();
        return true;
    }
    if (result == MultiTaskResult::Final) {
        Op& public_op = t.client->rob().at(t.op_id);
        if constexpr (Timed) slowlog_complete(public_op);
        if (aof_manager_) {
            AofManager::Owners participants;
            multi_participants(*srv_, public_op, participants.words);
            if (aof_manager_->defer_completion(self_->id(), public_op, t.client, &participants)) {
                if (t.client->wants_executed()) notify_sender(t.client);
                return true;
            }
        }
        public_op.state.store(OpState::Done, std::memory_order_release);
        notify_sender(t.client);
    }
    if (!multi_retries_.chaining) service_txn_boundary<IofusedPrivateQueue>();
    service_multi_chain<IofusedPrivateQueue>();
    return true;
}
if (!t.client) {
    cost_gap();
    Shard& cleanup = srv_->shard(t.shard);
    cleanup.set_cached_now_ms(cached_now_ms_);
    // An ownerless cleanup pass belongs to no connection: clear the per-task no-touch
    // answer so a NO-TOUCH client cannot leave it armed for whatever runs next.
    if (__builtin_expect(maxmemory_enabled_, false)) cleanup.store().set_task(false, false);
    xshard_cleanup_shard(*srv_, cleanup, rounds::width);
    cleanup.publish_size();
    return true;
}
// Phase 2: bind the ordinary task and park dependency conflicts.
Op& op = t.client->rob().at(t.op_id);
// Before any effect: another thread can see the value before its record is staged.
if (__builtin_expect(aof_manager_ != nullptr, false) &&
    (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)))
    aof_manager_->open_receipts(self_->id());
// Eligibility is registry metadata on the flags word dispatch already consumes.
// Arming never selects a different batch body for ordinary commands.
if constexpr (!Yielding) {
#ifdef TOMO_LONG_YIELD_ARM_ALL_CONTROL
    const bool can_yield = true;
#else
    // A row that is a write in some of its forms (SORT, GEORADIUS) is one to the strict engine in all
    // of them, and there the completion of a write wakes its successor: it completes in one step.
    const bool can_yield = (op.spec->flags & (CmdFlags::YieldEligible | CmdFlags::Pausable)) &&
                           !(kStrictBuild && (op.spec->flags & CmdFlags::Write));
#endif
    if (__builtin_expect(can_yield, false)) {
        if (!t.scatter && (long_yield_limit_ || long_yield_scan_limit_)) {
#ifndef TOMO_LONG_YIELD_ARM_ALL_CONTROL
            // A pausable row stays on this path: it may ask for slices once it has found its
            // object large, and the test after the handler collects the request. Exact timing
            // brackets a whole command, so there it takes the hook like the eligible rows.
            if constexpr (!Timed) {
                if (op.spec->flags & CmdFlags::YieldEligible)
                    return execute_long_yield<IofusedPrivateQueue>(t);
                long_yield_hook.plain = &op;
            } else
#endif
                return execute_long_yield<IofusedPrivateQueue>(t);
        }
    }
}
const int32_t shard_id = t.shard >= 0 ? t.shard : op.shard;
Shard& sh = srv_->shard(shard_id);
const bool moves = may_move(*op.spec);
announce_task(sh, op, moves);
if (op.has_blocking_state()) {
    cost_gap();
    auto wb_slow = wb_slow_scope(true);
    auto sample = sample_dispatch(t, op, true);
    sh.note_execution(self_->domain());
    // The next step waits for room in a task lane. It parks with the polled tasks, never in
    // xshard_retries_: that queue closes the inbox, and the full lane can be this worker's own.
    step_wait_known = false;  // a lane without room says otherwise: it rings when it has some
    if (!blocking_execute(*srv_, *self_, ring_, t, sh, op)) {
        sample.censor();
        park_atomic_task(t, true);
    }
    return true;
}
// Armed tripwire sampling precedes scheduler parking. Preserve the first answer across
// retries so execution can detect a change from a plain-read classification.
if (__builtin_expect(atomic_tripwire_enabled(), false)) xshard_tripwire_fragment_begin(t, sh, op);
// The helper's plain/no-hazard arm is an immediate false. Keep that
// predicate here so ordinary commands do not enter its scatter frame.
// A WATCH-blocked writer acquires the hazard bit below before retry;
// scatter tasks still enter even without it (including debug holds).
// The exact-timed fused path hints that ordinary tasks have no atomic hazard.
if (has_parked_predecessor(t, op, shard_id) ||
    ((Timed ? __builtin_expect(t.scatter || op.atomic_hazard(), false)
            : (t.scatter || op.atomic_hazard())) &&
     xshard_task_should_defer(*srv_, sh, t, op))) {
    cost_gap();
    // No handler runs now: the permission to ask for slices must not outlive this dispatch.
    long_yield_hook.plain = nullptr;
    park_atomic_task(t);
    return true;
}
if (!t.scatter && (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) &&
    __builtin_expect(sh.has_watches(), false) && !multi_plain_write_ready(sh, op)) {
    cost_gap();
    return false;
}
if (others) park_waiting(t, op, *others);
#if TOMO_STRICT_BUILD
StrictReadContext strict_read_context(sh.store(), *srv_, op, t.client->id());
#endif
// Included from ex_execute.inc. No ticket is consumed by a dispatch-time park.
auto wb_slow = wb_slow_scope(owner_long(op));
auto sample = sample_dispatch(t, op, false, others);
if constexpr (Yielding) {
    if (sample.loop)
        sample.measure(static_cast<LongYieldContext*>(long_yield_hook.context)->measure);
}
// Records the op AND whether it was executed from this shard's home L3 domain. One compare
// and one increment, no atomics — the shard has a single owner.
sh.note_execution(self_->domain());

if (!t.scatter) self_->note_command(op.spec->id);
if (__builtin_expect(srv_->climon_armed() & Server::kClimonTracking, false))
    tracking_observe_read(sh, op);

// Phase 3: execute scatter or point handlers and assign continuation/commit ownership.
bool changed = false;  // with the log on: what Phase 4 has to log, if anything
if (__builtin_expect(sh.has_blocking_waiters(), false) &&
    (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) &&
    (t.scatter || op.local_xshard()))
    blocking_before_replacement(t, sh, op);
if (t.scatter) {
    if (others) run_others<LatencyTracking>(t, op, *others, moves);
    const ScatterTaskResult result = run_part<LatencyTracking>(t, sh, op, moves);
    if (result != ScatterTaskResult::Complete) {
        if (result == ScatterTaskResult::Defer) {
            sample.censor();
            park_atomic_task(t, true);
            return true;
        }
        if (result == ScatterTaskResult::Retry) {
            sample.censor();
            return false;
        }
        // Paused: this part goes on in slices, and scatter_part_done does what follows here.
        if (scatter_capture(t, op, true)) {
            sample.suspend(long_yield_pending_->newest->ticket);
            return true;
        }
    }
    const ScatterFinish finished = [&] {
        if constexpr (IofusedPrivateQueue) {
            return xshard_complete_iofused(*srv_, *self_, ring_, t, op);
        } else {
            return xshard_complete(*srv_, *self_, ring_, t, op);
        }
    }();
    if (finished == ScatterFinish::Waiting) return true;
    // Retry is a script wave refused for task-lane room (script_resume_post). Park it with
    // the polled atomic tasks, never in xshard_retries_: that queue switches the inbox
    // drain off, and the lane the re-post waits for can be this executor's own (livelock).
    // Its connection holds the scatter barrier, so no younger task can overtake it.
    if (finished == ScatterFinish::Retry) {
        sample.censor();
        step_wait_known = true;  // the refused wave has asked for room
        park_atomic_task(t, true);
        return true;
    }
    if (finished == ScatterFinish::CommitQueued) {
        xshard_queue_commit(*srv_, *self_, t);
        xshard_commit_pending_ = true;
        return true;
    }
    if (finished == ScatterFinish::Paused && scatter_capture(t, op, false)) {
        sample.suspend(long_yield_pending_->newest->ticket);
        return true;
    }
} else if (__builtin_expect((op.spec->flags & CmdFlags::DenyOom) ||
                                ((op.spec->flags & CmdFlags::SubcmdRoute) &&
                                 sh.store().maxmemory_enabled() && command_metadata_deny_oom(op)),
                            false) &&
           !sh.store().budget_admit(op.arg(static_cast<uint32_t>(op.spec->first_key)))) {
    // Collection growth can mutate behind a stable KvObj without passing insert admission.
    // This gate enforces maxmemory for those commands. Scatter writes replace whole objects
    // and therefore use insert-level admission in their owner pass.
    reply_maxmemory_oom(op);
    l4prebuild_discard_set(op);
} else {
#if TOMO_STRICT_BUILD
    // STRICT4MK: a registry read-only command declares its lookups as reads, so
    // they leave every key change mark untouched. Any other row bumps the marks
    // of the keys it looks up (a possible in-place edit).
    order::LookupReadScope strict_read_lookups(
        (op.spec->flags & CmdFlags::Readonly) &&
        !(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)));
#endif
    auto execute_handler_body = [&] {
        if (__builtin_expect(aof_manager_ != nullptr, false)) {
            AofOwnerContext context{self_->id(), &ring_, &self_->sig(), t.client->id()};
            changed = aof_execute_handler(sh, op, context);
        } else if (__builtin_expect(sh.has_watches(), false)) {
            watch_execute_handler(sh, op);
        } else {
            op.spec->handler(sh, op);
        }
    };
    // A null pending-entry list is the sole common-path branch. With no cross-shard window,
    // handlers run without MVCC epoch loads, scope allocations, or cleanup work.
    const bool scoped_foreign_write =
        read_local_enabled() && (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) &&
        (op.local_xshard() || (op.spec->flags & CmdFlags::ScriptRoute));
    if (__builtin_expect(sh.store().atomic_has_records() || scoped_foreign_write, false)) {
        PlainForeignReadScope foreign_scope;
        const bool defer_blocking = __builtin_expect(sh.has_blocking_waiters(), false);
        if (defer_blocking) {
            // Own undecided predecessors were parked above. Observe a
            // decided predecessor before this command installs its
            // replacement: a pipelined CREATE cannot inherit DEL's
            // group waiter. Do this before entering the plain view.
            blocking_plain_mutation_published(sh, op);
            blocking_defer_plain_publication(true);
        }
        const bool execute_handler =
            xshard_plain_prepare(*srv_, sh, op, t.client->id(), foreign_scope);
#if !TOMO_STRICT_BUILD
        // What a command that writes finds or makes here, its connection has seen.
        if (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))
            if (const uint64_t at = sh.store().atomic_read_epoch(); at != UINT64_MAX)
                t.client->saw(at);
#endif
        if (execute_handler)
            execute_handler_body();
        else
            l4prebuild_discard_set(op);
        xshard_plain_finish(sh, foreign_scope);
        if (defer_blocking) {
            blocking_defer_plain_publication(false);
            if (execute_handler) blocking_plain_mutation_published(sh, op);
        }
    } else {
#if TOMO_STRICT_BUILD
        // An in-place NB write installs here, without candidates or tickets; it
        // must have passed G on this owner. Reads never touch their strict tail here.
        if (strict_may_gate(op)) order::assert_install("in-place write");
#endif
        execute_handler_body();
    }
}
// Only the study specialization inspects continuation ownership. Ordinary
// executors compile this out, including exact slowlog and histogram executors.
if constexpr (Yielding) {
    if (long_yield_suspended()) {
        sample.suspend(long_yield_pending_->newest->ticket);
        // Read observers belong to the first-slice execution,
        // even though reply completion will be owned by the continuation list.
        if (__builtin_expect(op.spec->flags & CmdFlags::NotifySelected, false))
            notify_tracking_commit(op);
        return true;
    }
}
// Phase 4: finish observers and persistence, then release Done and notify the IO owner.
if (!t.scatter && __builtin_expect(changed, false)) {
    AofOwnerContext context{self_->id(), &ring_, &self_->sig(), t.client->id()};
    if (op.local_xshard())
        xshard_aof_emit_local(sh, op, context);
    else
        aof_record_local_op(sh, op, context);
}

// One test for both rare rows. A pausable reader that found its object large has left a request:
// the first slice runs here, the rest is captured as under the hook (ex_long_yield.inc).
if (__builtin_expect(op.spec->flags & (CmdFlags::NotifySelected | CmdFlags::Pausable), false)) {
    if constexpr (!Yielding && !Timed) {
        if (long_yield_hook.plain == &op) {
            long_yield_hook.plain = nullptr;
            if (long_yield_hook.request && plain_capture(t, op)) {
                sample.suspend(long_yield_pending_->newest->ticket);
                if (op.spec->flags & CmdFlags::NotifySelected) notify_tracking_commit(op);
                return true;
            }
        }
    }
    if (op.spec->flags & CmdFlags::NotifySelected) notify_tracking_commit(op);
}

if constexpr (Timed) slowlog_complete(op);

// The optional persistence path owns Done until this pass's post and durability
// boundary. Merely delaying notify_sender cannot protect an IO already serving.
#if TOMO_STRICT_BUILD
// Only a possible NB write loads its strict tail; a read's completion leaves it to IO.
const bool strict_nb_completion = strict_may_gate(op) && (op.ord_flags & order::NB);
#endif
if (__builtin_expect(aof_manager_ != nullptr, false)) {
    AofManager::Owners participants;
    const bool known =
        op.has_scatter_state() && xshard_participants(*op.scatter_state(), participants.words);
    if (aof_manager_->defer_completion(self_->id(), op, t.client,
                                       known ? &participants : nullptr)) {
#if TOMO_STRICT_BUILD
        if (strict_nb_completion)
            order::wake_successor(srv_->strict_iop(), *t.client, t.op_id, self_->id());
#endif
        // The reply is held for the log, but a frame behind it may need only that this one has run.
        if (t.client->wants_executed()) notify_sender(t.client);
        return true;
    }
}

// Release pairs with the IO thread's acquire on Done: everything the handler wrote into
// op.reply becomes visible through this one store.
op.state.store(OpState::Done, std::memory_order_release);
#if TOMO_STRICT_BUILD
if (strict_nb_completion)
    order::wake_successor(srv_->strict_iop(), *t.client, t.op_id, self_->id());
#endif
#ifdef TOMO_CORE_CONCURRENCY_TEST
if (test_after_done_) test_after_done_(t.client);
#endif

// The connection's IO owner retires and sends replies. notify_sender coalesces completion
// notices; this executor publishes readiness without taking over socket sends.
notify_sender(t.client);
return true;
