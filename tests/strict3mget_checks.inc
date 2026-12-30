// L2b: force real version resolution and validation without a wall-clock race.
#if TOMO_STRICT_BUILD
static void strict3mget_script_gc(Server& server) {
    for (unsigned tid = 0; tid < server.nthreads(); ++tid)
        require(server.thread_mode() == ThreadMode::Fused
                    ? server.thread(tid).init_task_inbox_local_fused()
                    : server.thread(tid).init_task_inbox_local(server.placement().ifid_threads(),
                                                             server.placement().ex_threads()),
                "script fallback inbox initialized");
    const auto a = key_on(server, 0, "strict-script-gc-a-");
    const auto b = key_on(server, 1, "strict-script-gc-b-");
    require(local(server, {"SET", a, "0"}) == "+OK\r\n" &&
            local(server, {"SET", b, "0"}) == "+OK\r\n", "script GC seed");
    ScatterRun run(server, {"EVAL_RO", "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}",
                           "2", a, b});
    for (const auto& key : {a, b})
        require(server.shard(sid(server, key)).store().atomic_script_pin(
                    FlatStore::hash_key(slice(key)), slice(key)), "script history pin ARMED");
    server.strict_m_hold(true);
    require(local(server, {"SET", a, "1"}) == "+OK\r\n" &&
            local(server, {"SET", b, "1"}) == "+OK\r\n", "future script images installed");
    require(server.atomic_commit_drawn() > server.atomic_snapshot(), "script M gap ARMED");
    for (const auto& key : {a, b}) {
        auto& store = server.shard(sid(server, key)).store();
        require(store.atomic_has_record(FlatStore::hash_key(slice(key)), slice(key)),
                "future script version is retained ARMED");
        store.atomic_script_unpin(FlatStore::hash_key(slice(key)), slice(key));
    }
    run.state->pending.store(0);
    Ring ring;
    require(script_escalate_handoff(server, server.thread(0), ring,
                Task{&run.client, 0, 0, run.state}, run.request.op) == ScatterFinish::Waiting,
            "real RO escalation handoff");
    auto* old_attempt = run.state->group_attempt();
    require(server.multi_retry_lane(0).head.exchange(nullptr) == &old_attempt->retry,
            "RO retry queued exactly once");
    auto* carrier = run.client.rob().acquire(); require(carrier, "RO script carrier");
    for (const auto& arg : run.request.args) require(carrier->push_arg(slice(arg)), "RO argv");
    carrier->spec = run.request.op.spec; carrier->attach_scatter_state(run.state);
    carrier->state.store(OpState::Issued); run.client.rob().publish();
    script_escalate_redispatch<false>(server, server.thread(0), ring, run.pool, *run.state);
    run.state = static_cast<ScatterState*>(carrier->scatter_state());
    require(run.state->snapshot_registered && run.state->snapshot != UINT64_MAX,
            "RO fallback MUST retain its immutable registered GC floor");
    std::vector<Task> tasks;
    for (unsigned tid = 0; tid < server.nthreads(); ++tid)
        server.thread(tid).drain_tasks([&](const Task& task) { tasks.push_back(task); });
    require(tasks.size() == 2, "two RO owner tasks ARMED");
    const auto execute = [&](unsigned sid) {
        auto task = *std::find_if(tasks.begin(), tasks.end(),
                                 [sid](const Task& t) { return t.shard == int(sid); });
        auto& shard = server.shard(sid); shard.set_cached_now_ms(now_realtime_ms());
        return xshard_execute(task, shard, *carrier, server.worker_of_shard(sid));
    };
    require(execute(0) == ScatterTaskResult::Defer, "first claim waits for common instant");
    require(execute(1) == ScatterTaskResult::Complete && run.state->strict_script_cut_ready.load(),
            "last claim samples old M and collects one owner ARMED");
    const auto cut = run.state->strict_script_claim_cut;
    server.strict_m_hold(false);
    require(server.atomic_snapshot() > cut, "M advances between claimed owner collections ARMED");
    (void)xshard_cleanup_shard(server, server.shard(0), 256);
    require(execute(0) == ScatterTaskResult::Complete, "remaining owner retains predecessor");
    run.phase(ScriptPhase::Run);
    if (run.request.reply() != "*2\r\n$1\r\n0\r\n$1\r\n0\r\n")
        std::fprintf(stderr, "claimed RO script cut=%llu floor=%llu reply=%s\n",
                     static_cast<unsigned long long>(cut),
                     static_cast<unsigned long long>(server.atomic_read_floor()), run.request.reply().c_str());
    require(run.request.reply() == "*2\r\n$1\r\n0\r\n$1\r\n0\r\n",
            "claimed RO script MUST NOT tear after M advance and cleanup");
    server.strict_m_hold(true);
    require(script_group_final(server, server.thread(0), ring, Task{&run.client, 0, 0, run.state},
                               run.request.op, WorkError::None) == ScatterFinish::Final,
            "RO script finalizes across unrelated M gap");
    require(!run.request.op.ord_x.load(), "read-only script bookkeeping MUST NOT become a write X");
    server.strict_m_hold(false);
    for (const auto& key : {a, b})
        require(server.shard(sid(server, key)).watch_write_ready(slice(key)), "RO claims released");
    carrier->detach_scatter_state();
    // ScatterRun's older write fixtures inspect every completion slot during
    // teardown. RO scripts never construct these slots in production. Give
    // this fixture valid empty slots without inventing any completion refs.
    require(!run.state->record_refs.load(), "RO script installed no value records");
    for (unsigned slot = 0; slot < run.state->owner_slots; ++slot)
        new (&run.state->owner_record_refs[slot]) OwnerRecordRefs;
    std::puts("ARMED strict3mget-script-gc current-cut retention and read-only completion PASS");
}

static void strict3mget_attempts(Server& server, bool hot) {
    const auto a = key_on(server, 0, "strict3mget-a-");
    const auto b = key_on(server, 1, "strict3mget-b-");
    require(server.worker_of_shard(0) != server.worker_of_shard(1), "two owners ARMED");
    require(local(server, {"SET", a, "0"}) == "+OK\r\n" &&
            local(server, {"SET", b, "0"}) == "+OK\r\n", "instant seed");
    Client reader(-1); reader.set_id(888); reader.set_ifid_thread(0);
    Request request({"MGET", a, b});
    auto* carrier = reader.rob().acquire(); require(carrier, "read carrier");
    carrier->spec = request.op.spec;
    auto* state = allocate_state(server, reader, 0, MultiStateKind::Execute);
    require(state, "read attempt"); state->strict_single_reply = true;
    MultiQueuedCommand queued; require(queued_copy(request.op, queued), "queued reader");
    std::vector<MultiQueuedCommand> queue; queue.push_back(std::move(queued));
    require(prepare_commands(server, *state, queue), "prepare reader");
    ScatterArenaPool cuts;
    const auto initialize = [&] {
        state->snapshot = server.atomic_snapshot(); state->now_cut_ms = now_realtime_ms();
        require(cuts.register_snapshot(server, state, 0), "read GC floor registered ARMED");
        state->watch_pending.store(state->shards.size());
        state->lists_pending.store(state->shards.size());
        state->tasks_pending.store(state->shards.size());
        state->strict_claim_first = false;  // the schedule of a whole-shard reader
        initialize_multi_owner_record_refs(*state);
        carrier->attach_multi_state(state);
    };
    const auto run = [&](unsigned sid) {
        auto& shard = server.shard(sid); shard.set_cached_now_ms(now_realtime_ms());
        return multi_execute_task(server, multi_make_task(&reader, 0, sid, state), shard,
                                  server.worker_of_shard(sid), 0, nullptr);
    };
    initialize();
    unsigned retries = 0, blocked = 0; bool finished = false;
    const auto timeout = now_ns() + 1000000000ull;
    while (now_ns() < timeout && !finished) {
        const bool claimed = strict_read_fallback(*state);
        const auto gc_cut = state->snapshot;
        if (claimed) {
            // Finish an unrelated reserved ticket after this attempt registered
            // its floor, as a peer's atomic completion would do.
            server.atomic_commit_publish(server.atomic_commit_reserve());
            require(server.atomic_snapshot() > gc_cut,
                    "fallback cut advances beyond GC floor ARMED");
        }
        require(multi_task_retry(run(1)), "first participant waits for placement");
        (void)run(0); // a is collected before b
        if (claimed) { (void)run(1); (void)run(0); }
        require(state->strict_reads[state->slot(0)].started, "first owner read ARMED");
        if (!claimed) {
            require(!state->strict_reads[state->slot(0)].reads.empty(), "visible identity captured ARMED");
            const auto value = std::to_string(retries + 1);
            require(local(server, {"SET", a, value}) == "+OK\r\n" &&
                    local(server, {"SET", b, value}) == "+OK\r\n", "ordered intervening writes");
        } else {
            require(!server.shard(0).watch_write_ready(slice(a)),
                    "read claim parks the hot writer");
            ++blocked;
        }
        bool done[2] = {};
        for (unsigned pass = 0; pass < 32 && !(done[0] && done[1]); ++pass)
            for (unsigned sid : {1u, 0u}) if (!done[sid])
                done[sid] = !multi_task_retry(run(sid));
        require(done[0] && done[1], "read attempt owners finish");
        require(state->snapshot == gc_cut, "fallback MUST NOT replace the registered GC floor");
        if (!state->doomed) {
            require(claimed || retries > 0, "first mixed collect MUST NOT be accepted");
            finished = true;
            set_state_reply(*state, request.op);
        } else {
            ++retries;
            auto* node = server.multi_retry_lane(0).head.exchange(nullptr);
            require(node == &state->retry, "production retry queued exactly once");
            state->retry.next = nullptr;
            auto* next = multi_rebuild_attempt(*state);
            require(next, "production retry rebuild");
            cuts.unregister_snapshot(server, state, 0);
            destroy_multi_state(state); state = next; initialize();
            if (!hot) {
                // The next collect is quiet; use the actual fallback/validation
                // join, without injecting another mutation.
                bool complete[2] = {};
                for (unsigned pass = 0; pass < 32 && !(complete[0] && complete[1]); ++pass)
                    for (unsigned sid : {0u, 1u}) if (!complete[sid])
                        complete[sid] = !multi_task_retry(run(sid));
                require(complete[0] && complete[1] && !state->doomed, "quiet retry finishes");
                set_state_reply(*state, request.op); finished = true;
            }
        }
    }
    require(finished, "hot-writer livelock: no claim fallback before test timeout");
    if (hot) require(retries == order::kReadCollectAttempts && blocked == 1,
                     "exact bounded retry count then a claimed read");
    else require(request.reply() == "*2\r\n$1\r\n1\r\n$1\r\n1\r\n", "retry returns one instant");
    carrier->detach_scatter_state();
    cuts.unregister_snapshot(server, state, 0);
    require(server.atomic_read_floor() == UINT64_MAX, "read GC floor fully released");
    release_records(server); destroy_multi_state(state);
    std::printf("ARMED strict3mget-%s retries=%u blocked=%u PASS\n", hot ? "hot" : "instant", retries, blocked);
}
static void strict3mget_certificate(Server& server, const std::string& test) {
    if (test == "strict3mget-script-gc") { strict3mget_script_gc(server); return; }
    if (test == "strict3mget-instant" || test == "strict3mget-hot") {
        strict3mget_attempts(server, test == "strict3mget-hot"); return;
    }
    const auto key = key_on(server, 0, "strict3mget-cert-");
    auto& shard = server.shard(0);
    auto& store = shard.store();
    const auto hash = FlatStore::hash_key(slice(key));
    require(local(server, {"SET", key, "0"}) == "+OK\r\n", "certificate seed");
    if (test == "strict3mget-validate-expiry") {
        const auto at = now_realtime_ms() + 100000;
        require(local(server, {"PEXPIREAT", key, std::to_string(at)}) == ":1\r\n", "validation TTL");
        shard.set_cached_now_ms(at + 10);
        // D-W1 binds the observer of physical deletion to the store.
        // The registry retains its pointer, so keep both objects alive.
        static std::vector<std::string> expired;
        static FlatNotifySink sink{&expired, [](void*, uint32_t cls) { return cls == NOTIFY_EXPIRED; },
            [](void* context, uint32_t, NotifyEventId event, Slice name) {
                if (event == NotifyEventId::Expired)
                    static_cast<decltype(expired)*>(context)->emplace_back(name.p, name.n);
            }};
        expired.clear();
        const auto previous = store.notify_binding();
        notify_bind_flat_store(&store, &sink);
        require(store.notify_binding() && store.notify_binding() != previous,
                "physical expiry observer bound ARMED");
        store.atomic_set_read_context(server.atomic_snapshot(), 888);
        order::ReadCollect collect;
        strict_collect_enter(collect, shard, server.atomic_snapshot(), at + 10, false);
        {
            order::ReadCollectScope scope(&collect);
            require(!store.atomic_resolve(hash, slice(key), collect.cut) && store.size() == 1,
                    "expired physical census value retained ARMED");
        }
        require(collect.reads.size() == 1, "expired identity captured ARMED");
        require(strict_collect_validate(collect, shard, server, 888), "stable expired identity validates");
        require(store.size() == 1 && expired.empty(),
                "validation neither reaps nor reports the physically resident key");
        order::ReadCollect claimed;
        strict_collect_enter(claimed, shard, collect.cut, at - 1, true);
        require(claimed.now == at - 1, "later watermark MUST NOT move one claimed participant's instant");
        store.strict_expiry_pin();
        require(!store.find_notify(hash, slice(key), nullptr) && store.size() == 1 && expired.empty(),
                "claimed logical expiry MUST NOT announce a physical deletion");
        store.strict_expiry_unpin();
        require(!store.find_notify(hash, slice(key), nullptr) && store.size() == 0 &&
                    expired.size() == 1 && expired.front() == key,
                "released expiry deletes and announces exactly once");
        require(!store.find_notify(hash, slice(key), nullptr) && expired.size() == 1,
                "a later miss cannot repeat the physical expiry");
        store.bind_notify(previous);
        store.atomic_clear_read_epoch();
        std::puts("ARMED strict3mget-validate-expiry observational validation PASS");
        return;
    }
    if (test.starts_with("strict3mget-expiry")) {
        const int64_t at = now_realtime_ms() + 100000;
        require(local(server, {"PEXPIREAT", key, std::to_string(at)}) == ":1\r\n", "future TTL");
        struct Cache { KvBlockCache blocks; ~Cache() { blocks.release_all(); } };
        static Cache cache;
        require(store.prepare_read_local(), "expiry read-local state");
        bool retirement = true;
        ReadLocalRetireSink sink{&retirement,
            [](void*, void* owner, void* p, size_t n, ReadLocalRetireSink::ReclaimFn reclaim) {
                reclaim(owner, p, n);
            }, &cache.blocks, [](void* p) { return *static_cast<bool*>(p); }};
        store.configure_read_local(true, sink);
        require(!store.atomic_has_records(), "expiry test must not pass through MVCC refusal");
        require(store.read_local_prefetch_capture(hash, slice(key)).result ==
                FlatStore::ReadLocalProbeResult::Hit, "future TTL local hit ARMED");
        const bool snapshot = test.ends_with("-snapshot"), pause = test.ends_with("-pause"),
                   unavailable = test.ends_with("-retirement"), version = test.ends_with("-versioned");
        const bool claimed = !snapshot && !pause && !unavailable && !version;
        const auto* saved_pause = client_pause_expiry_clock.load();
        std::atomic<uint64_t> held_pause{now_ns() / 1000000 + 100000};
        if (pause) client_pause_expiry_clock.store(&held_pause);
        if (snapshot) require(store.snapshot_prepare(1, now_realtime_ms()) == FlatStore::SnapshotWriteResult::Ready &&
                              store.snapshot_mark(0, now_realtime_ms()), "old snapshot table ARMED");
        if (unavailable) retirement = false;
        if (version) {
            server.publish_atomic_read_floor(0, server.atomic_snapshot());
            require(store.atomic_script_pin(hash, slice(key)), "expiry version pin");
            require(local(server, {"SET", key, "1", "KEEPTTL"}) == "+OK\r\n" &&
                    store.atomic_has_record(hash, slice(key)), "expiry version record ARMED");
        }
        if (claimed) store.strict_expiry_pin();
        shard.set_cached_now_ms(at + 10);
        store.atomic_set_read_context(server.atomic_snapshot(), 888);
        require(!store.find(hash, slice(key)) && store.size() == 1,
                "owner expired without deletion ARMED");
        store.atomic_clear_read_epoch();
        require(store.strict_expired_through() >= at + 10, "expired observation publishes sticky watermark");
        if (claimed) store.strict_expiry_unpin();
        shard.pin_now_ms(at - 1000);
        require(store.read_local_prefetch_capture(hash, slice(key)).result ==
                FlatStore::ReadLocalProbeResult::AtomicPending,
                "lagging reader refuses expired-but-undeleted key");
        client_pause_expiry_clock.store(saved_pause);
        if (snapshot) store.snapshot_cancel();
        sink.context = nullptr; sink.available = nullptr;
        store.rebind_read_local_retire_sink(sink);
        if (version) {
            store.atomic_script_unpin(hash, slice(key));
            server.publish_atomic_read_floor(0, UINT64_MAX);
            release_records(server);
        }
        std::printf("ARMED %s skew=1010ms sticky-watermark PASS\n", test.c_str());
        return;
    }
    const bool versioned = test != "strict3mget-bundle";
    if (versioned) require(store.atomic_script_pin(hash, slice(key)), "retained versions ARMED");
    uint64_t held = 0;
    if (test == "strict3mget-visible") {
        held = server.atomic_commit_reserve();
        require(local(server, {"SET", key, "1"}) == "+OK\r\n", "candidate installed");
        require(server.atomic_snapshot() < server.atomic_commit_drawn(), "M gap ARMED");
    }
    if (test == "strict3mget-current") {
        Request read({"GET", key});
        read.op.hash = hash; read.op.shard = 0;
        read.op.set_read_cut(server.atomic_snapshot());
        server.publish_atomic_read_floor(0, server.atomic_snapshot());
        require(local(server, {"SET", key, "1"}) == "+OK\r\n", "write after read publication");
        require(store.atomic_has_record(hash, slice(key)), "current-cut witness retains MVCC records ARMED");
        PlainForeignReadScope scope;
        require(xshard_plain_prepare(server, shard, read.op, 888, scope), "current read prepared");
        require(store.atomic_has_record(hash, slice(key)), "old version survived owner cleanup ARMED");
        read.op.spec->handler(shard, read.op);
        xshard_plain_finish(shard, scope);
        require(read.reply() == "$1\r\n1\r\n", "versioned read samples CURRENT M");
        server.publish_atomic_read_floor(0, UINT64_MAX);
    } else if (test == "strict3mget-fallback") {
        MultiExecState state;
        state.read_only = true;
        state.strict_reads = std::make_unique<order::ReadCollect[]>(1);
        state.attempt = order::kReadCollectAttempts;
        require(strict_read_fallback(state), "bounded failed collects enter claim fallback");
        require(multi_uses_claims(state), "fallback acquires actual EXEC read claims");
    } else {
        order::ReadCollect collect;
        shard.set_cached_now_ms(now_realtime_ms());
        strict_collect_enter(collect, shard, server.atomic_snapshot(), shard.now_ms(), false);
        {
            order::ReadCollectScope scope(&collect);
            store.atomic_set_read_context(collect.cut, 888);
            auto* value = store.find(hash, slice(key));
            require(value && (value->is_int() ? value->int_value() == 0 : value->str_value().sv() == "0"),
                    "first visible identity is OLD, ARMED");
            store.atomic_clear_read_epoch();
        }
        if (held) server.atomic_commit_publish(held);
        else require(local(server, {"SET", key, "1"}) == "+OK\r\n", "intervening write");
        require(!strict_collect_validate(collect, shard, server, 888),
                "changed visible identity MUST reject the collect");
    }
    if (versioned) store.atomic_script_unpin(hash, slice(key));
    release_records(server);
    std::printf("ARMED %s PASS\n", test.c_str());
}
#endif
