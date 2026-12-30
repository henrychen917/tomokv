// Included by the serverless F1 unit inside its fixture namespace.
unsigned drain_publications(Server& s, Client& c, std::vector<Task>* collect = nullptr) {
    unsigned tasks = 0;
    for (uint32_t i = 0; i < s.nthreads(); ++i)
        s.thread(i).drain_tasks_unmasked([&](const Task& t) {
            require(t.client == &c && t.op_id == 0, "foreign publication");
            if (collect) collect->push_back(t);
            ++tasks;
        });
    return tasks;
}

void exec_freeze(Server& s, bool retry) {
    Client c(-1);
    c.set_id(85);
    ScatterArenaPool pool;
    const auto a = key_on(s, 0, "first"), b = key_on(s, 1, "second");
    require(multi_io(s, c, {"MULTI"}) == "+OK\r\n" &&
            multi_io(s, c, {"MGET", a, b}) == "+QUEUED\r\n", "queue two-shard read");
    auto& op = *c.rob().acquire();
    require(op.push_arg(Slice("EXEC")), "EXEC argument");
    op.spec = command_lookup(op.arg(0));
    MultiExecState* state = nullptr;
    auto stage = [&] {
        require(multi_handle_io(s, c, op, 0, state) == MultiIoAction::Dispatch && state &&
                state->shards.size() == 2 && state->admitted, "EXEC staged");
    };
    stage();
    MultiExecState* old = nullptr;
    if (retry) {
        // Enter at the retry consumer after the prior owner's abort and close.
        old = state;
        c.multi_session()->pending = nullptr;
        old->published = true;
        old->exec_op_id = 0;
        op.attach_multi_state(old);
        c.rob().publish();
    }
    auto post = [&] {
        if (retry) {
            state = multi_rebuild_attempt(*old);
            require(state && state->attempt == 1, "wounded EXEC rebuilt");
            state->admitted = std::exchange(old->admitted, false);
            state->admission_generation = old->admission_generation;
        } else stage();
        bool touched[kMaxThreads]{};
        uint32_t list[kMaxThreads], count = 0;
        const bool ok = multi_dispatch_attempt<false>(s, s.thread(0), pool, c, op, state, 0,
            touched, list, count, [&] { if (!retry) c.rob().publish(); });
        if (!ok && retry) {
            old->admitted = std::exchange(state->admitted, false);
            destroy_multi_state(state);
        }
        return ok;
    };
    freeze_next_open = &s;
    const bool published = post();
    require(!freeze_next_open && s.txn_retry_held(), "freeze before EXEC open");
    require(!published && !s.atomic_apply_inflight() && !drain_publications(s, c) &&
            c.rob().in_flight() == unsigned(retry) && s.atomic_read_floor() == UINT64_MAX &&
            (!retry || (op.multi_state() == old && old->admitted)), "freeze missed EXEC open");
    s.set_snapshot_atomic_barrier(false);
    c.set_atomic_backpressure(false);
    require(post() && state->snapshot_registered && s.atomic_apply_inflight() == 1 &&
            c.rob().in_flight() == 1 && drain_publications(s, c) == 2, "one EXEC reopen");
    s.set_snapshot_atomic_barrier(true);
    require(s.atomic_apply_inflight() == 1, "later freeze must drain the winning open");
    pool.unregister_snapshot(s, state, 0);
    clear_unpublished_multi_record_refs(*state); // tasks captured before any owner ran
    op.detach_scatter_state();
    destroy_multi_state(state);
    destroy_multi_state(old);
    require(!s.atomic_apply_inflight() && !s.atomic_inflight(), "EXEC close balanced");
    s.set_snapshot_atomic_barrier(false);
}

void redispatch_freeze(Server& s, std::string_view name) {
    const bool script = name == "retry_script", flush = name == "retry_flush";
    Client c(-1);
    c.set_id(86);
    Ring ring;
    ScatterArenaPool pool;
    const auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b");
    const std::vector<std::string> args = script ?
        std::vector<std::string>{"EVAL", "return 1", "2", a, b} : flush ?
        std::vector<std::string>{"FLUSHALL"} :
        std::vector<std::string>{"MSETNX", a, "one", b, "two"};
    auto& op = *c.rob().acquire();
    for (auto& arg : args) require(op.push_arg(slice(arg)), "retry arguments");
    op.spec = command_lookup(op.arg(0));
    ScatterDispatch d;
    require(xshard_prepare(s, op, pool, 0, c.id(), d, false, &c) == ScatterPrepare::Ready &&
            d.state->admitted && d.state->apply_open, "original admitted");
    auto& old = *d.state;
    clear_unpublished_owner_record_refs(old);
    if (script && !old.group_attempt())
        require(script_group_prepare(old, s, 0, op), "script escalation prepared");
    require(old.group_attempt(), "retry state");
    old.commit_client = &c;
    old.commit_op_id = 0;
    old.aborted.store(true);
    old.epoch.store(kAtomicCancelledEpoch);
    if (old.snapshot_registered) pool.unregister_snapshot(s, &old, 0);
    s.atomic_apply_close(0, old.apply_open);
    op.attach_scatter_state(&old);
    c.rob().publish();
    auto resume = [&] {
        if (script) script_escalate_redispatch<false>(s, s.thread(0), ring, pool, old);
        else txn_group_redispatch<false>(s, s.thread(0), ring, pool, old);
    };
    freeze_next_open = &s;
    resume();
    require(!freeze_next_open && s.txn_retry_held(), "freeze before redispatch open");
    require(!s.atomic_apply_inflight() && !drain_publications(s, c) &&
            op.scatter_state() == &old && old.admitted && s.atomic_inflight() == 1 &&
            s.atomic_read_floor() == UINT64_MAX, "freeze missed redispatch open");
    auto* node = s.multi_retry_lane(0).head.exchange(nullptr);
    require(node && node == &old.group_attempt()->retry && !node->next, "one retry queued");
    s.set_snapshot_atomic_barrier(false);
    resume();
    auto* next = op.scatter_state();
    require(next && next != d.state && next->admitted && next->apply_open &&
            s.atomic_apply_inflight() == 1 && s.atomic_inflight() == 1 &&
            !s.multi_retry_lane(0).head.load() &&
            drain_publications(s, c) == (flush ? s.nshards() : 2), "exact retry bundle");
    op.detach_scatter_state();
    xshard_abandon_unpublished(next, pool, 0);
    require(!s.atomic_apply_inflight() && !s.atomic_inflight(), "retry close balanced");
}

// Drive one real fragment, request freeze, then drain owners and round-trip
// every marked store section through the production snapshot loader.
void recover_generation(Server& s, bool exec) {
    Client c(-1);
    c.set_id(87);
    Ring ring;
    ScatterArenaPool pool;
    std::vector<std::string> args{exec ? "EXEC" : "MSET"};
    std::vector<std::string> keys;
    if (exec) require(multi_io(s, c, {"MULTI"}) == "+OK\r\n", "MULTI");
    for (uint32_t i = 0; i < s.nshards(); ++i) {
        auto& key = keys.emplace_back(key_on(s, i, "generation-"));
        require(local(s, {"SET", key, "old"}) == "+OK\r\n", "seed shard");
        if (exec)
            require(multi_io(s, c, {"SET", key, "new"}) == "+QUEUED\r\n", "queued SET");
        else args.insert(args.end(), {key, "new"});
    }
    auto& op = *c.rob().acquire();
    for (auto& arg : args) require(op.push_arg(slice(arg)), "generation arguments");
    op.spec = command_lookup(op.arg(0));
    std::vector<Task> tasks;
    MultiExecState* state = nullptr;
    if (exec) {
        require(multi_handle_io(s, c, op, 0, state) == MultiIoAction::Dispatch, "stage generation");
        bool touched[kMaxThreads]{};
        uint32_t list[kMaxThreads], count = 0;
        require(multi_dispatch_attempt<false>(s, s.thread(0), pool, c, op, state, 0,
                touched, list, count, [&] { c.atomic_group_started(); c.rob().publish(); }),
                "publish generation");
        drain_publications(s, c, &tasks);
    } else {
        ScatterDispatch d;
        require(xshard_prepare(s, op, pool, 0, c.id(), d, false, &c) == ScatterPrepare::Ready,
                "prepare MSET");
        op.attach_scatter_state(d.state);
        op.state.store(OpState::Issued);
        c.atomic_group_started();
        c.rob().publish();
        for (uint32_t i = 0; i < d.nshards; ++i)
            tasks.push_back(Task{&c, 0, xshard_dispatch_shard(d, i), d.state});
    }
    require(tasks.size() == s.nshards(), "all shards participating");
    bool frozen = false;
    unsigned completions = 0;
    for (unsigned pass = 0; pass < kRobWindow && !tasks.empty(); ++pass) {
        auto wave = std::exchange(tasks, {});
        for (auto& t : wave) {
            const auto owner = s.worker_of_shard(t.shard);
            Shard& shard = s.shard(t.shard);
            if (exec) {
                if (multi_task_retry(multi_execute_task(s, t, shard, owner, 0, nullptr)))
                    tasks.push_back(t);
            } else {
                require(xshard_execute(t, shard, op, owner) == ScatterTaskResult::Complete,
                        "MSET participant");
                const auto result = xshard_complete(s, s.thread(owner), ring, t, op);
                if (result == ScatterFinish::CommitQueued) {
                    xshard_queue_commit(s, s.thread(owner), t);
                    xshard_flush_commits(s, s.thread(owner), ring, &completions,
                        [](void* n, Client*) { ++*static_cast<unsigned*>(n); });
                } else require(result == ScatterFinish::Waiting, "MSET join");
            }
            if (!frozen) {
                s.set_snapshot_atomic_barrier(true);
                require(s.atomic_apply_inflight() == 1, "cut cannot pass partial application");
                frozen = true;
            }
        }
    }
    require(frozen && tasks.empty() && !s.atomic_apply_inflight() &&
            (exec ? state->finalized.load() && !state->doomed : completions == 1),
            "one decision before mark");

    SnapshotLoadPlan plan;
    plan.shard_count = s.nshards();
    plan.sections.resize(plan.shard_count);
    plan.database_map = s.databases().capture();
    plan.cut_ms = now_realtime_ms();
    for (uint32_t i = 0; i < plan.shard_count; ++i) {
        auto& store = s.shard(i).store();
        // A sparse shard can still be resizing. Each Pending step must
        // consume old slots, including the last step before Ready.
        auto remaining = store.rehash_progress().old_capacity;
        auto result = store.snapshot_prepare(1, plan.cut_ms);
        while (result == FlatStore::SnapshotWriteResult::Pending) {
            const auto progress = store.rehash_progress();
            const auto left = progress.old_capacity - progress.cursor;
            require(left < remaining, "snapshot preparation stalled");
            remaining = left;
            result = store.snapshot_prepare(1, plan.cut_ms);
        }
        require(result == FlatStore::SnapshotWriteResult::Ready, "store prepare");
        require(store.snapshot_mark(i, plan.cut_ms), "store mark");
        store.snapshot_progress(kSnapshotChunkBytes, UINT32_MAX);
        auto chunk = store.snapshot_take_chunk();
        require(chunk && chunk->sid == int32_t(i) && (chunk->flags & SnapshotFrameEnd) &&
                !chunk->bytes.empty(), "completed section");
        plan.sections[i] = std::move(chunk->bytes);
        store.snapshot_handoff_complete();
    }
    s.set_snapshot_atomic_barrier(false);
    release_records(s);
    if (exec) {
        op.detach_scatter_state();
        c.atomic_group_finished();
        destroy_multi_state(state);
    } else xshard_retire(s, s.thread(0), ring, c, op, pool, 0, nullptr, nullptr, nullptr);
    require(!s.atomic_inflight(), "application retired");
    Server restored;
    Config cfg = s.cfg();
    CoreConcurrencyTest::init(restored, cfg);
    std::string error;
    for (uint32_t i = 0; i < plan.shard_count; ++i) {
        require(snapshot_load_shard(plan, restored, restored.shard(i), error), "load shard");
        require(local(restored, {"GET", keys[i]}) == "$3\r\nnew\r\n", "torn generation");
    }
    std::printf("recovered %u/%u new values\n", plan.shard_count, s.nshards());
}
