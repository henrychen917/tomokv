// Included in CoreConcurrencyTest. block11 (TomoKV 1.1 stabilization), chaos11 class B1:
// `BLMOVE a b RIGHT LEFT 0.01` never answered. A woken BLMOVE/BRPOPLPUSH continuation is
// prepared by its IO with no connection (blocking_resume_move -> xshard_prepare with a null
// origin_client). At atomic 1 a two-key move needs a read cut, so it consults this IO's
// plain-cut FIFO through cut_window_wait(client = null). A member whose frame has completed
// stays in that FIFO until a lookup made for a connection removes it (cut_window_head); the
// continuation never made that lookup, so one stale member held cut_waiting -- and the move --
// forever, and MoveRequested has no deadline check. Serverless and deterministic: one
// connection, the shape of the minimal chaos11 reproduction
// (--scenario order,blocking --workers 1 --conns-per-worker 1 --keys 2).
static void block11_resume_cut_fifo(unsigned databases) {
    Fixture f(false, 8, 16, databases, 6, false, -1, 1);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "block11 default ACL");
    auto& pool = f.io.scatter_pool_;
    auto& lane = f.server.multi_retry_lane(f.io_id);
    Client client(-1);
    f.client(client);
    const auto key = f.key(f.sid());
    const auto dest = f.key(f.server.thread(f.destination).shards().front()->id());

    // 1. The connection's own cross-shard read meets a full eight-cut window and joins the FIFO.
    uint64_t generation = 0;
    require(f.server.atomic_try_admit(f.io_id, generation, 1), "active atomic work arms the cut window");
    SnapshotCut cuts[8];
    for (auto& cut : cuts) {
        cut.snapshot = f.server.atomic_snapshot();
        require(pool.register_snapshot(f.server, &cut, f.io_id), "fill the eight-cut window");
    }
    Op& read = prepare(client, {Slice("MGET"), slice(key), slice(dest)}, f.server);
    ScatterDispatch scatter;
    require(xshard_prepare(f.server, read, pool, f.io_id, client.id(), scatter, false, &client) ==
                    ScatterPrepare::Backpressure &&
                lane.cut_waiting && f.server.atomic_cut_window_refusals() == 1,
            "a full window queues the connection's cross-shard read");
    // 2. A slot frees; the head is admitted and its frame is consumed. Its member is now stale:
    //    admission leaves it in place, and only a later head lookup removes it.
    pool.unregister_snapshot(f.server, &cuts[0], f.io_id);
    require(xshard_prepare(f.server, read, pool, f.io_id, client.id(), scatter, false, &client) ==
                ScatterPrepare::Ready,
            "the FIFO head takes the freed slot");
    xshard_abandon_unpublished(scatter.state, pool, f.io_id);
    read.state.store(OpState::Done, std::memory_order_release);
    client.rob().publish();
    require(client.rob().drain([](Op&) {}) == 1, "the admitted read frame is consumed");
    for (unsigned i = 1; i < 8; ++i) pool.unregister_snapshot(f.server, &cuts[i], f.io_id);
    f.server.atomic_retire_group(f.io_id, generation);
    require(lane.cut_waiting && pool.can_register_snapshot() && f.server.atomic_can_admit(f.io_id),
            "only the stale member remains: the window has room and credit");

    // 3. The same connection's BLMOVE parks; an LPUSH wakes it. The move retains queue priority
    //    and is handed to its IO as MoveRequested.
    Op& op = prepare(
        client,
        {Slice("BLMOVE"), slice(key), slice(dest), Slice("LEFT"), Slice("RIGHT"), Slice("0")},
        f.server);
    const uint64_t id = client.rob().dispatch_id();
    BlockingDispatch dispatch;
    require(blocking_prepare(f.server, client, op, id, dispatch) == BlockingPrepare::Ready &&
                dispatch.nshards == 1,
            "real BLMOVE registration");
    const int32_t sid = blocking_dispatch_shard(dispatch, 0);
    auto& owner = f.server.thread(f.server.worker_of_shard(sid));
    client.set_blocked(true);
    client.barrier_acquire(BarrierOwner::Blocking);
    op.attach_blocking_state(dispatch.state);
    op.state.store(OpState::Free);
    client.rob().publish();
    blocking_start(dispatch.state, 1);
    require(blocking_execute(f.server, owner, f.io.ring_,
                             Task{&client, id, sid, reinterpret_cast<ScatterState*>(dispatch.state)},
                             f.server.shard(sid), op),
            "initial empty probe");
    unsigned registered = 0;
    owner.drain_tasks([&](const Task& task) {
        require(blocking_execute(f.server, owner, f.io.ring_, task, f.server.shard(sid), op),
                "owner installs the blocking registry");
        ++registered;
    });
    require(registered == 1 && f.server.blocking_waiters() == 1, "parked waiter registered");
    Op push;
    push.reset();
    for (Slice arg : {Slice("LPUSH"), slice(key), Slice("v")})
        require(push.push_arg(arg), "wake argument");
    push.spec = command_lookup(push.arg(0));
    push.hash = FlatStore::hash_key(slice(key));
    push.shard = sid;
    blocking_bind_executor(&f.server, &owner, &f.io.ring_);
    push.spec->handler(f.server.shard(sid), push);
    require(std::string(push.reply.data(), push.reply.size()) == ":1\r\n" &&
                f.server.blocking_waiters() == 1,
            "LPUSH preserves queue position until move retirement");

    // 4. The IO retries the continuation on every pass. A stale member must not refuse it.
    bool resumed = false;
    unsigned passes = 0;
    for (; passes < 64 && !resumed; ++passes)
        resumed = blocking_resume_move(f.server, f.server.thread(f.io_id), f.io.ring_, client, pool);
    require(resumed, "woken BLMOVE continuation refused on every IO pass by a stale cut-window "
                     "member (no deadline can fire in MoveRequested)");
    require(!lane.cut_waiting, "the continuation's lookup removed the stale member");

    // 5. The move completes with Redis's exact reply and releases the connection.
    bool finished = false;
    std::vector<Task> deferred;
    for (unsigned pass = 0; pass < 128 && !finished; ++pass) {
        for (auto tid : f.server.placement().ex_threads())
            f.server.thread(tid).drain_tasks([&](const Task& task) { deferred.push_back(task); });
        auto pending = std::move(deferred);
        deferred.clear();
        for (const Task& task : pending) {
            const auto tid = f.server.worker_of_shard(task.shard);
            const auto executed = xshard_execute(task, f.server.shard(task.shard), op, tid);
            if (executed != ScatterTaskResult::Complete) {
                deferred.push_back(task);
                continue;
            }
            const auto outcome =
                xshard_complete(f.server, f.server.thread(tid), f.io.ring_, task, op);
            if (outcome == ScatterFinish::Final)
                finished = true;
            else if (outcome == ScatterFinish::CommitQueued) {
                xshard_queue_commit(f.server, f.server.thread(tid), task);
                xshard_flush_commits(
                    f.server, f.server.thread(tid), f.io.ring_, &finished,
                    [](void* context, Client*) { *static_cast<bool*>(context) = true; });
            } else
                require(outcome == ScatterFinish::Waiting, "blocking scatter phase completion");
        }
    }
    require(finished && deferred.empty(), "resumed move completes");
    op.state.store(OpState::Done);
    xshard_retire(f.server, f.server.thread(f.io_id), f.io.ring_, client, op, f.io.scatter_pool_,
                  f.io_id, nullptr, nullptr, nullptr);
    require(std::string(op.reply.data(), op.reply.size()) == "$1\r\nv\r\n" && !client.blocked() &&
                !client.scatter_barrier(),
            "exact BLMOVE reply and barrier release");
    client.rob().drain([](Op&) {});
    drain_owner_sessions(f);
    blocking_owner_cycle(f.server, owner, f.io.ring_, 0, false);
    require(!f.server.blocking_waiters(), "settled move leaves the registry");
    script_window_forget(f.server, f.io_id, client);
    f.server.thread(f.io_id).release_wb_slot(client.wb_slot());
    blocking_bind_executor(nullptr, nullptr, nullptr);
    acl_shutdown();
    command_bind_server(nullptr);
    pool.reap_deferred();
    std::printf("ARMED block11 resume-cut-fifo db%u passes=%u\n", databases, passes);
}
