// Included in CoreConcurrencyTest after snapstall11_checks.inc.
// collapse11 (TomoKV 1.1 stabilization): MVCC cleanup after a shard changes owner.
//
// An atomic group's record on a shard names a per-executor counter in the group's arena
// (OwnerRecordRefs::nodes, AtomicEntry::owner_refs): the executor that installed the record counts
// its records there, and only that counter's drop to zero releases the executor's reference on the
// arena (record_refs). Records travel with their shard. When an LB or FLIP transfer moves one of a
// group's shards to another executor while its record is still pending, the new owner's cleanup
// (atomic_collapse) decrements the OLD owner's counter while the old owner may be decrementing it
// for the same group's record on a shard it kept: two executors, one plain uint32_t, no ordering.
// Under ThreadSanitizer that is a data race on the counter and, because the executor that does not
// reach zero publishes nothing, on the arena's lifetime; on hardware a lost decrement keeps the
// arena referenced forever (never reclaimed).
//
// The group is MSET k1 k2 k3 with k1, k2 on two shards of owner A and k3 on owner B: A installs
// both of its records (one counter, two records), then B installs k3 and decides the group in its
// pass. A has not run since, so its two records are still pending when the reply retires. Then
// k2's shard moves to B and the two owners clean up on two threads at once.
//
// collapse11_shard_move asserts: every record collapses, the arena is reclaimed, the values are the
// MSET's. Fatal under TSAN before the fix (the race report), clean after. 1s and 2s fixtures, 1 and
// 16 databases.
// collapse11_hunt (evidence, not a gate row): the same cycle many times on two persistent threads
// released together, counting arenas that are never reclaimed (lost decrements) on hardware.
template <bool Fused>
struct Collapse11Rig {
    Fixture<Fused> f;
    Client client{-1};
    int32_t s1 = -1, s2 = -1, s3 = -1;
    std::string k1, k2, k3;
    explicit Collapse11Rig(unsigned databases) : f(false, 8, 16, databases, 6, false, -1, 1) {
        command_bind_server(&f.server);
        std::string error;
        require(acl_initialize(f.server, f.server.cfg(), error), "collapse11 default ACL");
        f.client(client);
        auto& a_shards = f.server.thread(f.source).shards();
        require(a_shards.size() >= 2, "owner A holds two shards");
        s1 = a_shards[0]->id();
        s2 = a_shards[1]->id();
        s3 = f.server.thread(f.destination).shards().front()->id();
        k1 = f.key(s1);
        k2 = f.key(s2);
        k3 = f.key(s3);
    }
    ~Collapse11Rig() {
        for (unsigned shard = 0; shard < f.server.nshards(); ++shard)
            f.server.shard(shard).store().atomic_shutdown_release_records();
        f.io.scatter_pool_.reap_deferred();
        script_window_forget(f.server, f.io_id, client);
        f.server.thread(f.io_id).release_wb_slot(client.wb_slot());
        acl_shutdown();
        command_bind_server(nullptr);
    }
    void post(const Task& task) {
        const int32_t shard = task.shard >= 0 ? task.shard : client.rob().at(task.op_id).shard;
        require(f.server.thread(f.server.worker_of_shard(shard))
                    .post_task_quiet(f.io_id, task, f.io.self_->sig()),
                "post owner work");
    }
    // One owner pass in the production order (as snapstall11_checks.inc).
    void pass(uint32_t tid) {
        auto& loop = f.loops[tid];
        loop.service_multi_retries();
        loop.service_atomic_deferred();
        loop.service_xshard_retries();
        if (loop.xshard_retries_.empty()) loop.service_ordered_deferred();
        if (loop.xshard_retries_.empty() && loop.ordered_deferred_.empty()) loop.drain_tasks(true);
        loop.flush_xshard_commits();
    }
    void pump_all() {
        for (auto tid : f.server.placement().ex_threads()) pass(tid);
        multi_owner_pass_entry(f.io);
    }
    std::string retire_all() {
        std::string replies;
        client.rob().drain([&](Op& done) {
            if (done.has_scatter_state())
                xshard_retire(f.server, *f.io.self_, f.io.ring_, client, done, f.io.scatter_pool_,
                              f.io_id, nullptr, nullptr, nullptr);
            replies.append(done.reply.data(), done.reply.size());
        });
        return replies;
    }
    bool pending(int32_t shard) { return f.server.shard(shard).store().atomic_has_records(); }
    // MSET k1 v1 k2 v2 k3 v3 as one atomic group: owner A runs its two parts (one counter, two
    // records), then owner B runs k3's part and decides the group. Returns after the reply retired
    // on the IO, with owner A's two records still pending (they keep the arena referenced).
    void mset(const std::string& v1, const std::string& v2, const std::string& v3) {
        require(f.server.worker_of_shard(s1) == f.source &&
                    f.server.worker_of_shard(s2) == f.source &&
                    f.server.worker_of_shard(s3) == f.destination,
                "k1, k2 on owner A and k3 on owner B at install");
        Op& op = prepare(client,
                         {Slice("MSET"), slice(k1), slice(v1), slice(k2), slice(v2), slice(k3),
                          slice(v3)},
                         f.server);
        const uint64_t id = client.rob().dispatch_id();
        ScatterDispatch dispatch;
        require(xshard_prepare(f.server, op, f.io.scatter_pool_, f.io_id, client.id(), dispatch,
                               false, &client) == ScatterPrepare::Ready &&
                    dispatch.nshards == 3 && dispatch.atomic_write,
                "an atomic MSET group over three shards");
        op.attach_scatter_state(dispatch.state);
        client.atomic_group_started();
        client.rob().publish();
        for (uint32_t i = 0; i < dispatch.nshards; ++i)
            post(Task{&client, id, xshard_dispatch_shard(dispatch, i), dispatch.state});
        // S1 may end this visit after the first whole fragment. Keep B
        // stopped and charge at most one pass per posted A fragment.
        pass(f.source);
        if (!pending(s1) || !pending(s2)) {
            require(pending(s1) != pending(s2) && op.state.load() != OpState::Done &&
                        f.server.thread(f.source).notified_task_depth_capped(2) == 1,
                    "one A fragment left across an S1 cut");
            pass(f.source);
        }
        require(op.state.load() != OpState::Done && pending(s1) && pending(s2),
                "owner A installed its two records; the group waits for owner B");
        pass(f.destination);
        require(op.state.load() == OpState::Done, "owner B's part decides the group");
        require(retire_all() == "+OK\r\n", "MSET acknowledged");
        // Owner B decided the group in its own pass and may already have collapsed k3's record.
        require(pending(s1) && pending(s2),
                "owner A's two records are still pending after the reply retired");
    }
    std::string get(const std::string& key) {
        Op& op = prepare(client, {Slice("GET"), slice(key)}, f.server);
        const uint64_t id = client.rob().dispatch_id();
        client.rob().publish();
        post(Task{&client, id, -1, nullptr});
        for (unsigned i = 0; i < 100 && op.state.load() != OpState::Done; ++i) pump_all();
        return retire_all();
    }
    void move(int32_t shard, uint32_t from, uint32_t to) {
        require(f.server.reserve_shard_capacity(to, 1) &&
                    f.server.transfer_shard_quiesced(shard, from, to),
                "ownership transfer under quiescence");
        require(f.server.worker_of_shard(shard) == to, "destination owns the shard");
    }
    uint64_t freed(int32_t shard) { return f.server.shard(shard).stats().atomic_records_freed; }
};

template <bool Fused>
static void collapse11_shard_move(unsigned databases) {
    const char* mode = Fused ? "1s" : "2s";
    Collapse11Rig<Fused> rig(databases);
    auto& f = rig.f;
    rig.mset("v1", "v2", "v3");
    require(f.io.scatter_pool_.deferred_waiting() == 1,
            "the retired group's arena waits for its records");
    // The LB/FLIP hand-off: k2's shard and its pending record move to owner B under quiescence.
    rig.move(rig.s2, f.source, f.destination);
    const uint64_t freed1 = rig.freed(rig.s1), freed2 = rig.freed(rig.s2);
    // Both owners clean up at once, each on its own thread, as after an LB move in production.
    std::atomic<unsigned> started{0};
    auto clean = [&](uint32_t tid) {
        started.fetch_add(1, std::memory_order_relaxed);
        while (started.load(std::memory_order_relaxed) < 2) std::this_thread::yield();
        f.loops[tid].atomic_cleanup_cycle(256);
    };
    std::thread owner_a(clean, f.source), owner_b(clean, f.destination);
    owner_a.join();
    owner_b.join();
    require(rig.freed(rig.s1) == freed1 + 1 && rig.freed(rig.s2) == freed2 + 1,
            "owner A collapsed k1's record and owner B the moved k2 record, each on its thread");
    require(!rig.pending(rig.s1) && !rig.pending(rig.s2) && !rig.pending(rig.s3),
            "no record remains");
    f.io.scatter_pool_.reap_deferred();
    if (f.io.scatter_pool_.deferred_waiting() != 0) {
        std::fprintf(stderr, "collapse11 %s db%u: arena still referenced after every record "
                             "collapsed (lost decrement of the shared owner counter)\n",
                     mode, databases);
        require(false, "the group's arena is reclaimed once its last record collapses");
    }
    require(rig.get(rig.k1) == "$2\r\nv1\r\n" && rig.get(rig.k2) == "$2\r\nv2\r\n" &&
                rig.get(rig.k3) == "$2\r\nv3\r\n",
            "the keys hold the MSET's values");
    rig.move(rig.s2, f.destination, f.source);
    std::printf("ARMED collapse11 shard-move %s db%u\n", mode, databases);
}

// Evidence only: repeat the cycle on two persistent threads released together and count arenas
// that are never reclaimed. A lost decrement is a hardware interleaving; this is not a gate row.
template <bool Fused>
static void collapse11_hunt(unsigned databases, unsigned iterations) {
    const char* mode = Fused ? "1s" : "2s";
    Collapse11Rig<Fused> rig(databases);
    auto& f = rig.f;
    std::atomic<unsigned> round{0}, done{0};
    std::atomic<bool> stop{false};
    auto worker = [&](uint32_t tid) {
        for (unsigned seen = 0;;) {
            unsigned r;
            while ((r = round.load(std::memory_order_acquire)) == seen)
                if (stop.load(std::memory_order_acquire)) return;
            seen = r;
            f.loops[tid].atomic_cleanup_cycle(256);
            done.fetch_add(1, std::memory_order_acq_rel);
        }
    };
    std::thread owner_a(worker, f.source), owner_b(worker, f.destination);
    size_t leaked = 0;
    const uint64_t began = now_ns();
    for (unsigned i = 0; i < iterations; ++i) {
        const std::string tag = std::to_string(i);
        rig.mset("a" + tag, "b" + tag, "c" + tag);
        rig.move(rig.s2, f.source, f.destination);
        done.store(0, std::memory_order_relaxed);
        round.fetch_add(1, std::memory_order_acq_rel);
        while (done.load(std::memory_order_acquire) < 2) {
        }
        require(!rig.pending(rig.s1) && !rig.pending(rig.s2) && !rig.pending(rig.s3),
                "hunt: every record collapsed");
        f.io.scatter_pool_.reap_deferred(UINT32_MAX);
        leaked = f.io.scatter_pool_.deferred_waiting();
        rig.move(rig.s2, f.destination, f.source);
    }
    stop.store(true, std::memory_order_release);
    owner_a.join();
    owner_b.join();
    std::printf("HUNT collapse11 %s db%u iterations=%u leaked_arenas=%zu seconds=%.2f\n", mode,
                databases, iterations, leaked, double(now_ns() - began) / 1e9);
    std::fflush(stdout);  // LeakSanitizer's exit report must not swallow the count
}
