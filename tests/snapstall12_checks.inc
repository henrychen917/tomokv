// Included in CoreConcurrencyTest after snapstall11_checks.inc.
// snapstall12 (TomoKV 1.1 stabilization; int4v open item O8, chaos11 at a BGREWRITEAOF start): a
// background save stalled with EVERY owner queue empty. An EXEC is admitted on its IO -- its
// snapshot apply window used to open right there -- and publication then refuses it: this IO's
// read-cut window is full (eight cross-owner reads in flight; here eight registered cuts) or an
// owner inbox is. The admitted EXEC waits unpublished in session->pending with its frame's
// backpressure set. A save arms the snapshot barrier and its cut drain waits for every open apply
// window, while script_window_resume keeps that frame back as long as the barrier is armed: the one
// window that only the EXEC's publication can close never closes. With snapstall11's 10 s drain
// bound the save fails; without it (the 1.1 release, v1.0) it never returns.
//
// No timing: the production IO multi hook (multi_dispatch_entry), the IO's
// backpressure release (script_window_resume), the cut drain and production-order owner passes.
// Asserts: the refused EXEC holds neither an admission credit nor an apply window; with the barrier armed
// the bounded cut drain returns; the EXEC stays unpublished until the barrier clears, then
// publishes, opens and closes its window and replies with both values. Exercise both refusals:
// no cut slot at publication, or no room at admission because another client's MGET holds it.
// EXEC force-admits at either atomic setting.
template <bool Fused>
static void snapstall12_pending_exec(unsigned databases, unsigned atomic, bool cuts) {
    const char* mode = Fused ? "1s" : "2s";
    Fixture<Fused> f(false, 8, 16, databases, 6, false, -1, atomic);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "snapstall12 default ACL");
    Client client(-1);
    f.client(client);
    const int32_t s1 = f.server.thread(f.source).shards().front()->id();
    const int32_t s2 = f.server.thread(f.destination).shards().front()->id();
    const std::string k1 = f.key(s1), k2 = f.key(s2);
    require(command(f, client, {Slice("SET"), slice(k1), Slice("v1")}) == "+OK\r\n" &&
                command(f, client, {Slice("SET"), slice(k2), Slice("v2")}) == "+OK\r\n",
            "seed two keys on two owners");
    // One owner pass in the production order (ex_loop.h), then the IO's retry lane.
    auto pump = [&] {
        for (auto tid : f.server.placement().ex_threads()) {
            auto& loop = f.loops[tid];
            loop.service_multi_retries();
            loop.service_atomic_deferred();
            loop.service_xshard_retries();
            if (loop.xshard_retries_.empty()) loop.service_ordered_deferred();
            if (loop.xshard_retries_.empty() && loop.ordered_deferred_.empty())
                loop.drain_tasks(true);
            loop.flush_xshard_commits();
        }
        multi_owner_pass_entry(f.io);
    };
    // The parser's MULTI/EXEC hook on the connection's current ROB slot. A refused frame leaves the
    // slot unpublished; the parser re-reads the same frame into the same slot later.
    auto txn = [&](std::initializer_list<Slice> args, uint32_t bytes = 0) -> Op& {
        auto* op = client.rob().acquire<false>();
        require(op != nullptr, "transaction ROB slot");
        for (auto arg : args) require(op->push_arg(arg), "transaction argument");
        op->spec = command_lookup(op->arg(0));
        require(multi_dispatch_entry(f.io, client, *op, bytes), "transaction dispatch");
        return *op;
    };
    txn({Slice("MULTI")});
    txn({Slice("GET"), slice(k1)});
    txn({Slice("GET"), slice(k2)});
    auto& pool = f.io.scatter_pool_;
    const auto prior = pool.snapshot_window;
    SnapshotCut reads[ScatterArenaPool::kStrictSnapshotWindow];
    Client reader(-1);
    ScatterDispatch scatter;
    const auto& local = f.io.self_->atomic_admission_state();
    constexpr char wire[] = "*1\r\n$4\r\nEXEC\r\n";
    constexpr uint32_t bytes = sizeof(wire) - 1;
    if (cuts) {
        pool.snapshot_window = std::size(reads);
        for (auto& cut : reads) {
            cut.snapshot = f.server.atomic_snapshot();
            require(pool.register_snapshot(f.server, &cut, f.io_id), "register an in-flight read's cut");
        }
        require(!pool.can_register_snapshot(), "this IO's read-cut window is full");
    } else {
        fixed_window(f.server, 2);
        reader.set_id(2);
        reader.set_ifid_thread(f.io_id);
        auto& get = prepare(reader, {Slice("MGET"), slice(k1), slice(k2)}, f.server);
        ScatterRoom room;
        require(xshard_prepare_head(f.server, reader, get, pool, f.io_id, scatter, 0, room) ==
                    ScatterPrepare::Ready && !room.full && local.keys == 2 && local.reads == 1 &&
                    !f.server.atomic_window_room(f.io_id) && pool.can_register_snapshot(),
                "the MGET fills the worker window and leaves cut slots free");
        size_t space;
        auto* dst = client.read_space(bytes, space, true);
        require(dst && space >= bytes, "pin the EXEC frame for the capacity line");
        std::memcpy(dst, wire, bytes);
        client.commit_read(bytes);
    }
    const uint64_t refusals = f.server.atomic_cut_window_refusals();
    const uint64_t stalls = f.server.atomic_window_stalls();
    const uint64_t exec_id = client.rob().dispatch_id();
    txn({Slice("EXEC")}, cuts ? 0 : bytes);
    require(f.server.atomic_inflight() == 0 && client.atomic_backpressure() &&
                client.rob().dispatch_id() == exec_id &&
                f.server.atomic_cut_window_refusals() == refusals + cuts &&
                f.server.atomic_window_stalls() == stalls + !cuts &&
                client.capacity_wait() == !cuts && local.keys == (cuts ? 0u : 2u),
            "the read-only cross-owner EXEC is refused once and unpublished with no credit");
    const uint64_t pending_windows = f.server.atomic_apply_inflight();
    // A save arms the snapshot barrier; its cut drain (bounded here, unbounded before snapstall11)
    // must not wait for an EXEC that has installed nothing.
    f.server.set_snapshot_atomic_barrier(true);
    const bool drained = f.server.snapshot().drain_atomic_groups(
        f.server, f.server.thread(f.io_id), now_ns() + 200'000'000ull);
    if (pending_windows != 0 || !drained) {
        std::fprintf(stderr,
                     "snapstall12 %s db%u atomic%u: unpublished EXEC lease=%llu apply_inflight=%llu "
                     "backpressure=%d drain=%s\n",
                     mode, databases, atomic,
                     static_cast<unsigned long long>(f.server.atomic_inflight()),
                     static_cast<unsigned long long>(pending_windows), client.atomic_backpressure(),
                     drained ? "returned" : "timed out");
        require(false,
                "an admitted EXEC refused at publication holds a snapshot apply window that only "
                "its publication closes, and script_window_resume holds that publication back "
                "while the barrier is armed: the save's cut drain cannot return");
    }
    // The reads finish. While the barrier is armed the EXEC still stays back: no window, no slot.
    if (cuts) {
        for (auto& cut : reads) pool.unregister_snapshot(f.server, &cut, f.io_id);
    } else {
        xshard_abandon_unpublished(scatter.state, pool, f.io_id);
        require(!local.keys && !local.reads && !f.io.capacity_credit_ready(),
                "returning a read during a save leaves the waiting EXEC barred");
    }
    require(pool.can_register_snapshot(), "the read-cut window has room again");
    script_window_resume(f.server, f.io.scatter_pool_, f.io_id, client);
    require(client.atomic_backpressure() && client.rob().dispatch_id() == exec_id &&
                f.server.atomic_apply_inflight() == 0,
            "while the snapshot barrier is armed the EXEC is not published");
    // The cut is taken and the barrier clears: the frame is released, re-read and published.
    f.server.set_snapshot_atomic_barrier(false);
    script_window_resume(f.server, f.io.scatter_pool_, f.io_id, client);
    require(!client.atomic_backpressure(), "the barrier's release frees the EXEC frame");
    if (cuts) txn({Slice("EXEC")});
    else {
        require(f.io.capacity_credit_ready() && f.io.capacity_wait_retry([&](Client* head) {
                    require(head == &client, "the refused EXEC is at the head");
                    txn({Slice("EXEC")}, bytes);
                }) == 1 && !client.capacity_wait() && !client.has_input() && !local.queued,
                "the line consumes the pinned EXEC after the save");
    }
    Op& exec = client.rob().at(exec_id);
    require(client.rob().dispatch_id() == exec_id + 1 && f.server.atomic_apply_inflight() == 1,
            "the EXEC publishes and opens its apply window at publication");
    unsigned passes = 0;
    for (; passes < 1000 &&
           (exec.state.load() != OpState::Done || f.server.atomic_apply_inflight() != 0);
         ++passes)
        pump();
    require(exec.state.load() == OpState::Done && f.server.atomic_apply_inflight() == 0,
            "the EXEC completes and its apply window closes");
    std::string replies;
    client.rob().drain([&](Op& done) {
        if (done.has_multi_state()) multi_retire_entry(f.io, client, done);
        replies.append(done.reply.data(), done.reply.size());
    });
    if (replies != "+OK\r\n+QUEUED\r\n+QUEUED\r\n*2\r\n$2\r\nv1\r\n$2\r\nv2\r\n") {
        std::fprintf(stderr, "snapstall12 %s db%u atomic%u replies=%s\n", mode, databases, atomic,
                     replies.c_str());
        require(false, "MULTI, two QUEUED and the EXEC's two values, in order");
    }
    for (unsigned pass = 0; pass < 100; ++pass) {
        for (auto tid : f.server.placement().ex_threads()) {
            f.loops[tid].service_multi_retries();
            f.loops[tid].atomic_cleanup_cycle(256);
        }
        multi_owner_reap_entry(f.io);
    }
    require(f.server.atomic_inflight() == 0 && !local.keys, "the EXEC's admission lease is retired");
    pool.snapshot_window = prior;
    for (unsigned shard = 0; shard < f.server.nshards(); ++shard)
        f.server.shard(shard).store().atomic_shutdown_release_records();
    f.io.scatter_pool_.reap_deferred();
    script_window_forget(f.server, f.io_id, client);
    f.server.thread(f.io_id).release_wb_slot(client.wb_slot());
    acl_shutdown();
    command_bind_server(nullptr);
    std::printf("ARMED snapstall12 pending-exec %s db%u atomic%u window=%s passes=%u\n", mode,
                databases, atomic, cuts ? "cut" : "room", passes);
}
