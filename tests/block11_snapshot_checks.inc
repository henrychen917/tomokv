// Included in CoreConcurrencyTest after block11_checks.inc.
// block11, chaos11 class B2: replies that contradict the connection's own writes under faults.
// The fault is a background snapshot (BGSAVE / BGREWRITEAOF): during capture, a plain write to
// a key ahead of the traversal waits for its pre-image in the shard's snapshot backlog
// (schedule_snapshot_task). That backlog orders plain tasks per shard only. The same
// connection's LATER cross-shard command (scatter part) or EXEC part on that shard must not
// run around it. Four program-order patterns, each one connection, no timing:
//   0 set_mget       SET k V ; MGET k x                     the MGET must read V
//   1 set_mset       SET k V1 ; MSET k V2 x W ; GET k       the GET must read V2 (no lost update)
//   2 set_exec       SET k V ; MULTI ; GET k ; EXEC         the EXEC must read V
//   3 mset_set_exec  MSET k2 . x . ; SET k V ; MULTI GET k EXEC, one owner batch: the MSET part
//                    waits for k2's pre-image in xshard_retries_, the SET is held behind it in
//                    ordered_deferred_, and the EXEC must still read V
static constexpr const char* block11_snapshot_names[4] = {"set_mget", "set_mset", "set_exec",
                                                          "mset_set_exec"};

static void block11_snapshot_order(unsigned databases, unsigned atomic, unsigned pattern) {
    Fixture f(false, 8, 16, databases, 6, false, -1, atomic);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "block11 snapshot default ACL");
    Client client(-1);
    f.client(client);
    const int32_t sid = f.sid();
    const int32_t other_sid = f.server.thread(f.destination).shards().front()->id();
    const std::string key = f.key(sid);
    const std::string other = f.key(other_sid);
    std::string key2;  // a second key on the capturing shard
    for (uint32_t i = 0; key2.empty() && i < 100000; i++) {
        std::string name = "block11-second-" + std::to_string(i);
        if (f.server.router().shard_of(FlatStore::hash_key(slice(name))) == sid) key2 = name;
    }
    // Many frames long, so that a pre-image takes many owner passes and the write waits for it. (A
    // short one is ready at once: then there is no backlog.) One snapshot_progress(1 << 20) ends it.
    const std::string old_value(900'000, 'b');
    require(!key2.empty() &&
                command(f, client, {Slice("SET"), slice(key), slice(old_value)}) == "+OK\r\n" &&
                command(f, client, {Slice("SET"), slice(key2), slice(old_value)}) == "+OK\r\n" &&
                command(f, client, {Slice("SET"), slice(other), Slice("other-old")}) == "+OK\r\n",
            "seed the connection's keys");
    FlatStore& store = f.server.shard(sid).store();
    require(store.snapshot_prepare(1, 1000) == FlatStore::SnapshotWriteResult::Ready &&
                store.snapshot_mark(sid, 1000),
            "background snapshot capture active on the key's shard");
    auto& owner = f.loops[f.source];
    owner.snapshot_backlogs_.resize(f.server.nshards());
    // The capturing owner's retry/suffix/parked services take the snapshot gate only in a capture
    // state (no manager is attached: no control pass runs in this fixture).
    using OwnerState = std::remove_reference_t<decltype(owner)>::SnapshotOwnerState;
    owner.snapshot_owner_state_ = OwnerState::Capturing;
    auto post = [&](const Task& task) {
        const int32_t shard = task.shard >= 0 ? task.shard : client.rob().at(task.op_id).shard;
        require(f.server.thread(f.server.worker_of_shard(shard))
                    .post_task_quiet(f.io_id, task, f.io.self_->sig()),
                "post owner work");
    };
    // One executor pass in the production order (ex_loop.h split pass): retries, then held
    // suffixes once no scatter retry is pending, then the inbox only when both are empty (the
    // capturing owner drains through the snapshot scheduler and its backlogs).
    auto pump = [&] {
        for (auto tid : f.server.placement().ex_threads()) {
            auto& loop = f.loops[tid];
            loop.service_multi_retries();
            loop.service_atomic_deferred();
            loop.service_xshard_retries();
            if (loop.xshard_retries_.empty()) loop.service_ordered_deferred();
            if (loop.xshard_retries_.empty() && loop.ordered_deferred_.empty()) {
                if (tid == f.source)
                    loop.drain_tasks_snapshot(true);
                else
                    loop.drain_tasks(true);
            }
            loop.flush_xshard_commits();
        }
        multi_owner_pass_entry(f.io);
    };
    auto plain = [&](std::initializer_list<Slice> args) -> Op& {
        Op& op = prepare(client, args, f.server);
        const uint64_t id = client.rob().dispatch_id();
        client.rob().publish();
        post(Task{&client, id, -1, nullptr});
        return op;
    };
    auto scatter = [&](std::initializer_list<Slice> args) -> Op& {
        Op& op = prepare(client, args, f.server);
        const uint64_t id = client.rob().dispatch_id();
        ScatterDispatch dispatch;
        require(xshard_prepare(f.server, op, f.io.scatter_pool_, f.io_id, client.id(), dispatch,
                               false, &client) == ScatterPrepare::Ready &&
                    dispatch.nshards == 2,
                "a real two-owner command");
        op.attach_scatter_state(dispatch.state);
        if (dispatch.atomic_write) client.atomic_group_started();
        client.rob().publish();
        for (uint32_t i = 0; i < dispatch.nshards; ++i)
            post(Task{&client, id, xshard_dispatch_shard(dispatch, i), dispatch.state});
        return op;
    };
    auto txn = [&](std::initializer_list<Slice> args) -> Op& {
        auto* op = client.rob().acquire<false>();
        require(op != nullptr, "transaction ROB slot");
        for (auto arg : args) require(op->push_arg(arg), "transaction argument");
        op->spec = command_lookup(op->arg(0));
        require(multi_dispatch_entry(f.io, client, *op, 0), "transaction dispatch");
        return *op;
    };

    Op* first = nullptr;
    Op* later = nullptr;
    Op* read = nullptr;
    if (pattern < 3) {
        // 1. The plain write meets the capture and waits for its pre-image in the backlog.
        first = &plain({Slice("SET"), slice(key), Slice("after-cut")});
        pump();
        require(owner.snapshot_backlogs_[sid].size() == 1 && store.snapshot_preimages() == 1 &&
                    first->state.load() != OpState::Done,
                "the SET waits in the snapshot backlog for its pre-image");
        // 2. The same connection's later command touches the same shard.
        if (pattern == 0) {
            later = &scatter({Slice("MGET"), slice(key), slice(other)});
        } else if (pattern == 1) {
            later =
                &scatter({Slice("MSET"), slice(key), Slice("mset-new"), slice(other), Slice("w")});
        } else {
            txn({Slice("MULTI")});
            txn({Slice("GET"), slice(key)});
            later = &txn({Slice("EXEC")});
        }
    } else {
        // 1-2. One owner batch: MSET part (pre-image Pending -> xshard_retries_), SET (held in
        // ordered_deferred_ behind it), then the EXEC that reads the SET's key.
        scatter({Slice("MSET"), slice(key2), Slice("k2-new"), slice(other), Slice("w")});
        first = &plain({Slice("SET"), slice(key), Slice("after-cut")});
        txn({Slice("MULTI")});
        txn({Slice("GET"), slice(key)});
        later = &txn({Slice("EXEC")});
        pump();
        require(!owner.xshard_retries_.empty() && first->state.load() != OpState::Done,
                "the MSET part waits for its pre-image and the SET is held behind it");
        // The production pass order, stepped: k2's pre-image completes, the MSET part retires,
        // the SET moves on to the snapshot backlog and starts k's pre-image; k's pre-image
        // completes before the next pass, whose parked-task service runs ahead of the backlog.
        store.snapshot_progress(1 << 20, 0);
        owner.service_xshard_retries();
        owner.flush_xshard_commits();
        owner.service_ordered_deferred();
        require(owner.snapshot_backlogs_[sid].size() >= 1 && first->state.load() != OpState::Done,
                "the SET now waits for k's pre-image in the snapshot backlog");
        store.snapshot_progress(1 << 20, 0);
        owner.service_multi_retries();
        owner.service_atomic_deferred();
    }
    for (unsigned pass = 0; pass < 8; ++pass) pump();
    // 3. Pre-images complete; every held task drains.
    for (unsigned pass = 0; pass < 1000 && (first->state.load() != OpState::Done ||
                                           later->state.load() != OpState::Done);
         ++pass) {
        store.snapshot_progress(1 << 20, 0);
        pump();
    }
    require(first->state.load() == OpState::Done && later->state.load() == OpState::Done,
            "held SET and the later command complete");
    if (pattern == 1) {
        read = &plain({Slice("GET"), slice(key)});
        for (unsigned pass = 0; pass < 100 && read->state.load() != OpState::Done; ++pass) pump();
        require(read->state.load() == OpState::Done, "trailing GET completes");
    }
    std::string replies;
    client.rob().drain([&](Op& done) {
        if (done.has_scatter_state())
            xshard_retire(f.server, *f.io.self_, f.io.ring_, client, done, f.io.scatter_pool_,
                          f.io_id, nullptr, nullptr, nullptr);
        else if (done.has_multi_state())
            multi_retire_entry(f.io, client, done);
        replies.append(done.reply.data(), done.reply.size());
    });
    static const char* const want[] = {
        "+OK\r\n*2\r\n$9\r\nafter-cut\r\n$9\r\nother-old\r\n",
        "+OK\r\n+OK\r\n$8\r\nmset-new\r\n",
        "+OK\r\n+OK\r\n+QUEUED\r\n*1\r\n$9\r\nafter-cut\r\n",
        "+OK\r\n+OK\r\n+OK\r\n+QUEUED\r\n*1\r\n$9\r\nafter-cut\r\n",
    };
    if (replies != want[pattern]) {
        std::fprintf(stderr, "block11 %s db%u atomic%u replies=%s\n",
                     block11_snapshot_names[pattern], databases, atomic, replies.c_str());
        require(false, pattern == 1 ? "an earlier held SET overwrote the later MSET (lost update)"
                                    : "a later command read around the connection's held SET");
    }
    owner.snapshot_owner_state_ = OwnerState::None;
    multi_owner_reap_entry(f.io);
    drain_owner_sessions(f);
    store.snapshot_cancel();
    // An atomic-1 MSET's records keep its scatter arena until cleanup; release them as the
    // stallfix fixture does before reaping the pool.
    for (unsigned shard = 0; shard < f.server.nshards(); ++shard)
        f.server.shard(shard).store().atomic_shutdown_release_records();
    f.io.scatter_pool_.reap_deferred();
    script_window_forget(f.server, f.io_id, client);
    f.server.thread(f.io_id).release_wb_slot(client.wb_slot());
    acl_shutdown();
    command_bind_server(nullptr);
    std::printf("ARMED block11 snapshot-order %s db%u atomic%u\n", block11_snapshot_names[pattern],
                databases, atomic);
}
