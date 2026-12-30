// Included in CoreConcurrencyTest after block11_snapshot_checks.inc.
// snapstall11 (TomoKV 1.1 stabilization; chaos11 class N3, chaosnew11): the whole-server stall
// when a background snapshot runs beside a connection's pipelined plain and atomic multi-key
// writes. One connection, atomic 1, no timing; every step is a production owner pass.
//
// The cycle needs two ingredients, both on one owner A that captures shard s1:
//  1. ORDER INVERSION. An older plain write W (SET k1) meets the capture and waits for k1's
//     pre-image in snapshot_backlogs_[s1]. A YOUNGER atomic group G (MSET k1 . k3 .) must not
//     install its k1 record before W runs. Before block11's B2 candidate a scatter part never
//     looked at the backlog: G's k1 part waited for the same pre-image in xshard_retries_, which
//     every pass services before the backlog, so it installed first.
//  2. OLDEST-ONLY POLLING. W then runs from the backlog and parks behind G's undecided record on
//     k1 (atomic_has_own_undecided is age-blind), while G's other part (k3) is parked in the same
//     atomic_deferred_ behind an older group G2 (MSET k3 . x .) whose decision needs owner B.
//     service_atomic_deferred polls only each connection's OLDEST parked op, which is now W, held
//     by G forever: G's k3 part is never polled again, G never decides, its apply window never
//     closes, and the next BGSAVE/BGREWRITEAOF waits in drain_atomic_groups on its IO thread.
//
// Asserts: every command completes, the replies and final values follow program order, no apply
// window stays open, and drain_atomic_groups (bounded here) returns. 1s and 2s fixtures, 1 and 16
// databases.
template <bool Fused>
static void snapstall11_cycle(unsigned databases) {
    const char* mode = Fused ? "1s" : "2s";
    Fixture<Fused> f(false, 8, 16, databases, 6, false, -1, 1);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "snapstall11 default ACL");
    Client client(-1);
    f.client(client);
    auto& a_shards = f.server.thread(f.source).shards();
    require(a_shards.size() >= 2, "owner A holds two shards");
    const int32_t s1 = a_shards[0]->id();
    const int32_t s3 = a_shards[1]->id();
    const int32_t t = f.server.thread(f.destination).shards().front()->id();
    const std::string k1 = f.key(s1), k3 = f.key(s3), x = f.key(t);
    // Many frames long: its pre-image takes many owner passes, and W waits for it in the backlog.
    const std::string old_value(900'000, 'k');
    require(command(f, client, {Slice("SET"), slice(k1), slice(old_value)}) == "+OK\r\n" &&
                command(f, client, {Slice("SET"), slice(k3), Slice("k3-old")}) == "+OK\r\n" &&
                command(f, client, {Slice("SET"), slice(x), Slice("x-old")}) == "+OK\r\n",
            "seed the connection's keys");
    // A background capture is active on k1's shard; k1 is ahead of its traversal cursor. k3's
    // shard has no capture in progress here (in production: its slot is behind the cursor).
    FlatStore& store1 = f.server.shard(s1).store();
    require(store1.snapshot_prepare(1, 1000) == FlatStore::SnapshotWriteResult::Ready &&
                store1.snapshot_mark(s1, 1000),
            "background snapshot capture active on k1's shard");
    auto& owner = f.loops[f.source];
    owner.snapshot_backlogs_.resize(f.server.nshards());
    using OwnerState = typename std::remove_reference_t<decltype(owner)>::SnapshotOwnerState;
    owner.snapshot_owner_state_ = OwnerState::Capturing;

    auto post = [&](const Task& task) {
        const int32_t shard = task.shard >= 0 ? task.shard : client.rob().at(task.op_id).shard;
        require(f.server.thread(f.server.worker_of_shard(shard))
                    .post_task_quiet(f.io_id, task, f.io.self_->sig()),
                "post owner work");
    };
    // One owner pass in the production order (ex_loop.h, split run() and fused pass): parked
    // tasks, scatter retries, held suffixes, then the inbox (the capturing owner drains it through
    // the snapshot scheduler and its backlogs), then queued commits.
    auto pass = [&](uint32_t tid) {
        auto& loop = f.loops[tid];
        loop.service_multi_retries();
        loop.service_atomic_deferred();
        loop.service_xshard_retries();
        if (loop.xshard_retries_.empty()) loop.service_ordered_deferred();
        if (loop.xshard_retries_.empty() && loop.ordered_deferred_.empty()) {
            if (loop.snapshot_owner_state_ != OwnerState::None)
                loop.drain_tasks_snapshot(true);
            else
                loop.drain_tasks(true);
        }
        loop.flush_xshard_commits();
    };
    auto pump_a = [&] { pass(f.source); };
    auto pump_all = [&] {
        for (auto tid : f.server.placement().ex_threads()) pass(tid);
        multi_owner_pass_entry(f.io);
    };
    // The IO stamps the owner hazard on every op parsed while the connection has an atomic group
    // in flight (io_loop.h, phase 6), before the op's own group is counted.
    auto plain = [&](std::initializer_list<Slice> args) -> Op& {
        Op& op = prepare(client, args, f.server);
        if (client.has_atomic_group_io()) op.mark_atomic_hazard();
        const uint64_t id = client.rob().dispatch_id();
        client.rob().publish();
        post(Task{&client, id, -1, nullptr});
        return op;
    };
    auto scatter = [&](std::initializer_list<Slice> args) -> Op& {
        Op& op = prepare(client, args, f.server);
        if (client.has_atomic_group_io()) op.mark_atomic_hazard();
        const uint64_t id = client.rob().dispatch_id();
        ScatterDispatch dispatch;
        require(xshard_prepare(f.server, op, f.io.scatter_pool_, f.io_id, client.id(), dispatch,
                               false, &client) == ScatterPrepare::Ready &&
                    dispatch.nshards == 2 && dispatch.atomic_write,
                "an atomic two-shard MSET group");
        op.attach_scatter_state(dispatch.state);
        client.atomic_group_started();
        client.rob().publish();
        for (uint32_t i = 0; i < dispatch.nshards; ++i)
            post(Task{&client, id, xshard_dispatch_shard(dispatch, i), dispatch.state});
        return op;
    };

    // 1. G2 = MSET k3 . x .: its k3 part installs on owner A; owner B has not run its x part.
    Op& g2 = scatter({Slice("MSET"), slice(k3), Slice("g2-k3"), slice(x), Slice("g2-x")});
    pump_a();
    require(g2.state.load() != OpState::Done && f.server.shard(s3).store().atomic_has_records() &&
                f.server.atomic_apply_inflight() == 1,
            "G2's k3 record is installed and G2 is undecided");
    // 2. W = SET k1: meets the capture and waits for k1's pre-image in the snapshot backlog.
    Op& w = plain({Slice("SET"), slice(k1), Slice("w")});
    pump_a();
    require(owner.snapshot_backlogs_[s1].size() == 1 && store1.snapshot_preimages() == 1 &&
                w.state.load() != OpState::Done,
            "the SET waits in the snapshot backlog for k1's pre-image");
    // 3. G = MSET k1 . k3 .: both parts on owner A, younger than W.
    Op& g = scatter({Slice("MSET"), slice(k1), Slice("g-k1"), slice(k3), Slice("g-k3")});
    pump_a();
    // 4. k1's pre-image completes; owner A runs its passes (owner B still has not run).
    store1.snapshot_progress(1 << 20, 0);
    for (unsigned i = 0; i < 4; ++i) pump_a();
    // 5. Owner B runs G2's x part, G2 decides; then every owner runs.
    unsigned passes = 0;
    for (; passes < 2000 && (w.state.load() != OpState::Done || g.state.load() != OpState::Done ||
                             g2.state.load() != OpState::Done ||
                             f.server.atomic_apply_inflight() != 0);
         ++passes)
        pump_all();
    if (w.state.load() != OpState::Done || g.state.load() != OpState::Done ||
        g2.state.load() != OpState::Done || f.server.atomic_apply_inflight() != 0) {
        // The next save's cut drain, bounded here: in production it has no deadline.
        const bool drained = f.server.snapshot().drain_atomic_groups(
            f.server, f.server.thread(f.io_id), now_ns() + 50'000'000ull);
        std::fprintf(stderr,
                     "snapstall11 %s db%u: after %u passes SET done=%d MSET(G) done=%d "
                     "MSET(G2) done=%d apply_inflight=%llu owner A parked=%zu xretries=%zu "
                     "backlog[s1]=%zu drain=%s\n",
                     mode, databases, passes, w.state.load() == OpState::Done,
                     g.state.load() == OpState::Done, g2.state.load() == OpState::Done,
                     static_cast<unsigned long long>(f.server.atomic_apply_inflight()),
                     owner.atomic_deferred_.size(), owner.xshard_retries_.size(),
                     owner.snapshot_backlogs_[s1].size(), drained ? "returned" : "timed out");
        require(false,
                "N3 cycle: the older SET is parked behind the younger MSET's undecided k1 record, "
                "the MSET's k3 part is never polled behind it, the group never decides and the "
                "next snapshot's drain_atomic_groups cannot return");
    }
    require(f.server.snapshot().drain_atomic_groups(f.server, f.server.thread(f.io_id),
                                                    now_ns() + 50'000'000ull),
            "the next snapshot's cut drain returns");
    std::string replies;
    client.rob().drain([&](Op& done) {
        if (done.has_scatter_state())
            xshard_retire(f.server, *f.io.self_, f.io.ring_, client, done, f.io.scatter_pool_,
                          f.io_id, nullptr, nullptr, nullptr);
        replies.append(done.reply.data(), done.reply.size());
    });
    require(replies == "+OK\r\n+OK\r\n+OK\r\n", "MSET, SET, MSET acknowledged in order");
    // Program order W then G: k1 holds G's value; G2 then G: k3 holds G's value.
    Op& r1 = plain({Slice("GET"), slice(k1)});
    Op& r3 = plain({Slice("GET"), slice(k3)});
    Op& rx = plain({Slice("GET"), slice(x)});
    for (unsigned pass = 0; pass < 100 && (r1.state.load() != OpState::Done ||
                                           r3.state.load() != OpState::Done ||
                                           rx.state.load() != OpState::Done);
         ++pass)
        pump_all();
    replies.clear();
    client.rob().drain([&](Op& done) { replies.append(done.reply.data(), done.reply.size()); });
    if (replies != "$4\r\ng-k1\r\n$4\r\ng-k3\r\n$4\r\ng2-x\r\n") {
        std::fprintf(stderr, "snapstall11 %s db%u final values=%s\n", mode, databases,
                     replies.c_str());
        require(false, "final values contradict the connection's program order");
    }
    owner.snapshot_owner_state_ = OwnerState::None;
    multi_owner_reap_entry(f.io);
    store1.snapshot_cancel();
    for (unsigned pass = 0; pass < 100; ++pass) {
        for (auto tid : f.server.placement().ex_threads()) {
            f.loops[tid].service_multi_retries();
            f.loops[tid].atomic_cleanup_cycle(256);
        }
        multi_owner_reap_entry(f.io);
    }
    for (unsigned shard = 0; shard < f.server.nshards(); ++shard)
        f.server.shard(shard).store().atomic_shutdown_release_records();
    f.io.scatter_pool_.reap_deferred();
    script_window_forget(f.server, f.io_id, client);
    f.server.thread(f.io_id).release_wb_slot(client.wb_slot());
    acl_shutdown();
    command_bind_server(nullptr);
    std::printf("ARMED snapstall11 cycle %s db%u passes=%u\n", mode, databases, passes);
}

// snapstall11 drain bound (second commit): a save that is not a shutdown save no longer waits in
// drain_atomic_groups forever. The fixture's group is an atomic MSET whose second owner never runs,
// so its apply window cannot close; the drain must give up once the open-group count has not
// changed for a whole Server::kShutdownSaveWaitNs window (not earlier), and return at once after
// the group closes. Before the bound it never returned: the watchdog below fails the row.
template <bool Fused>
static void snapstall11_drain_bound() {
    const char* mode = Fused ? "1s" : "2s";
    Fixture<Fused> f(false, 8, 16, 1, 6, false, -1, 1);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "snapstall11 drain default ACL");
    Client client(-1);
    f.client(client);
    const int32_t s = f.server.thread(f.source).shards().front()->id();
    const int32_t t = f.server.thread(f.destination).shards().front()->id();
    const std::string k = f.key(s), x = f.key(t);
    Op& op = prepare(client, {Slice("MSET"), slice(k), Slice("v"), slice(x), Slice("w")}, f.server);
    const uint64_t id = client.rob().dispatch_id();
    ScatterDispatch dispatch;
    require(xshard_prepare(f.server, op, f.io.scatter_pool_, f.io_id, client.id(), dispatch, false,
                           &client) == ScatterPrepare::Ready &&
                dispatch.nshards == 2 && dispatch.atomic_write,
            "an atomic two-owner MSET group");
    op.attach_scatter_state(dispatch.state);
    client.atomic_group_started();
    client.rob().publish();
    for (uint32_t i = 0; i < dispatch.nshards; ++i) {
        const int32_t shard = xshard_dispatch_shard(dispatch, i);
        require(f.server.thread(f.server.worker_of_shard(shard))
                    .post_task_quiet(f.io_id, Task{&client, id, shard, dispatch.state},
                                     f.io.self_->sig()),
                "post the group's parts");
    }
    auto pass = [&](uint32_t tid) {
        auto& loop = f.loops[tid];
        loop.service_multi_retries();
        loop.service_atomic_deferred();
        loop.service_xshard_retries();
        if (loop.xshard_retries_.empty()) loop.service_ordered_deferred();
        if (loop.xshard_retries_.empty() && loop.ordered_deferred_.empty()) loop.drain_tasks(true);
        loop.flush_xshard_commits();
    };
    pass(f.source);  // one part installs; the other owner does not run
    require(op.state.load() != OpState::Done && f.server.atomic_apply_inflight() == 1 &&
                !f.server.shutdown_snapshot_active(),
            "one apply window open, no shutdown save");
    std::atomic<int> drained{-1};
    const uint64_t began = now_ns();
    std::thread waiter([&] {
        drained.store(f.server.snapshot().drain_atomic_groups(f.server, f.server.thread(f.io_id),
                                                              0)
                          ? 1
                          : 0,
                      std::memory_order_release);
    });
    const uint64_t limit = Server::kShutdownSaveWaitNs + 5'000'000'000ull;
    while (drained.load(std::memory_order_acquire) < 0 && now_ns() - began < limit)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (drained.load(std::memory_order_acquire) < 0) {
        std::fprintf(stderr, "snapstall11 drain %s: no return after %.1f s, apply_inflight=%llu\n",
                     mode, double(now_ns() - began) / 1e9,
                     static_cast<unsigned long long>(f.server.atomic_apply_inflight()));
        require(false, "a background save's cut drain waits forever for a group that cannot close");
    }
    waiter.join();
    const uint64_t waited = now_ns() - began;
    require(drained.load() == 0, "the drain reports that the cut could not be taken");
    require(waited + 50'000'000ull >= Server::kShutdownSaveWaitNs,
            "the drain gave up before a whole no-progress window");
    // The other owner runs: the group decides, its window closes, the next drain returns at once.
    for (unsigned i = 0; i < 100 && (op.state.load() != OpState::Done ||
                                     f.server.atomic_apply_inflight() != 0);
         ++i) {
        for (auto tid : f.server.placement().ex_threads()) pass(tid);
        multi_owner_pass_entry(f.io);
    }
    const uint64_t again = now_ns();
    require(op.state.load() == OpState::Done &&
                f.server.snapshot().drain_atomic_groups(f.server, f.server.thread(f.io_id), 0) &&
                now_ns() - again < 1'000'000'000ull,
            "with the group closed the drain returns at once");
    std::string replies;
    client.rob().drain([&](Op& done) {
        if (done.has_scatter_state())
            xshard_retire(f.server, *f.io.self_, f.io.ring_, client, done, f.io.scatter_pool_,
                          f.io_id, nullptr, nullptr, nullptr);
        replies.append(done.reply.data(), done.reply.size());
    });
    require(replies == "+OK\r\n", "the held MSET is acknowledged once its owner runs");
    multi_owner_reap_entry(f.io);
    for (unsigned i = 0; i < 100; ++i) {
        for (auto tid : f.server.placement().ex_threads()) {
            f.loops[tid].service_multi_retries();
            f.loops[tid].atomic_cleanup_cycle(256);
        }
        multi_owner_reap_entry(f.io);
    }
    for (unsigned shard = 0; shard < f.server.nshards(); ++shard)
        f.server.shard(shard).store().atomic_shutdown_release_records();
    f.io.scatter_pool_.reap_deferred();
    script_window_forget(f.server, f.io_id, client);
    f.server.thread(f.io_id).release_wb_slot(client.wb_slot());
    acl_shutdown();
    command_bind_server(nullptr);
    std::printf("ARMED snapstall11 drain-bound %s waited_ms=%llu\n", mode,
                static_cast<unsigned long long>(waited / 1000000ull));
}
