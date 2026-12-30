// C3 chooses one proposal at a time. The controller tests cover scoring.
// Exercise its custody contract with the real workers and key balancing armed.
static void batch(bool cancel) {
    Crew& c = *new Crew({.read_local = true});
    auto& s = c.server;
    const uint32_t first = c.shard_of(A), second = c.shard_of(C);
    const Shard* const* lists[N];
    for (uint32_t tid = 0; tid < N; ++tid) {
        const auto& owned = s.thread(tid).shards();
        require(owned.size() == 2 && owned.capacity() >= s.nshards(), "preallocated owner list");
        lists[tid] = owned.data();
    }
    c.install(first, B);
    const auto round = s.handoff_word();
    std::string error;
    check(!s.handoff_install(second, P, error) && !c.moved(), "no overlapping round");
    if (cancel) {
        require(s.handoff_lift(round, shard_seal::Lift::Withdrawn, now_ns()), "lift");
        check(!c.moved() && s.worker_of_shard(first) == A && !s.lb_bucket_moves(),
              "no credit for cancellation");
    } else {
        require(c.settle() && c.moved() == 1 && s.worker_of_shard(first) == B &&
                s.lb_bucket_moves() == 1, "one adoption");
        c.install(second, P);
        const auto next = s.handoff_word();
        check(next.epoch() > round.epoch() && next.shard() == second &&
              next.stage() == Stage::Round && !s.handoff_lift(round, shard_seal::Lift::Deadline,
                                                               now_ns()), "fresh second epoch");
        check(c.settle() && c.moved() == 2 && s.lb_bucket_moves() == 2 &&
              s.worker_of_shard(first) == B && s.worker_of_shard(second) == P, "two distinct moves");
    }
    c.all(2);
    c.check_custody("serial plan");
    check(!s.handoff_word().live() && s.lb_deadline_ns() == 0, "no stale plan or timer");
    for (uint32_t tid = 0; tid < N; ++tid) {
        check(s.thread(tid).shards().data() == lists[tid], "owner list reallocated");
        const auto& desk = s.handoff_board().desks[tid];
        check(!desk.frozen && !desk.seen.live() && desk.pending.empty() &&
                  desk.latched < 0 && desk.held < 0, "residual latch or owner state");
    }
}
static void serial() { batch(false); }
static void lift() { batch(true); }

static void held_before_plan() {
    Crew& c = *new Crew({.reorder = true});
    const int32_t sid = c.shard_of(A);
    const auto p = c.connect(P);
    Crew::send(p, wire({"GET", c.key(sid, "before")}));
    c.pass(P);
    auto& held = *c.server.held_owner(A);
    c.on(A, [&] {
        c.server.thread(A).drain_tasks_unmasked([&](Task t) {
            if (t.shard < 0) t.shard = t.client->rob().at(t.op_id).shard;
            held.push(t, now_ns());
        });
        held.publish();
    });
    require(held.size == 1 && held.snapshot[r7::HeldNow] == 1, "published held read on S");
    c.install(sid, B);
    c.round({P, C, B, A}, 2);
    check(held.preferred_shard == sid && c.stage() == Stage::Seal &&
              !c.moved() && c.owners[A].handoff_residue(sid), "held S keeps custody on giver");
    c.on(A, [&] {
        Task t = held.take(0).task;
        t.shard = -1;
        require(c.server.thread(A).post_task(A, t, c.ios[A].ring_, c.server.thread(A).sig()),
                "release held read");
        held.publish();
    });
    check(c.settle(), "adoption after held work");
    c.all(4);
    check(Crew::receive(p) == "$-1\r\n" && c.server.lb_bucket_moves() == 1 &&
              held.preferred_shard == -1 && !c.owners[A].handoff_residue(sid), "read retired once");
    c.check_custody("after preexisting held work");
}

static void stale() {
    Crew& c = *new Crew;
    auto& s = c.server;
    const auto sid = c.shard_of(A);
    c.install(sid, B);
    const auto old = s.handoff_word();
    require(s.handoff_lift(old, shard_seal::Lift::Withdrawn, now_ns()), "withdraw");
    c.install(sid, B);
    check(!s.handoff_lift(old, shard_seal::Lift::Deadline, now_ns()) &&
          c.settle() && c.moved() == 1 && s.worker_of_shard(sid) == B, "stale epoch");
}

static void stationary() {
    Crew& c = *new Crew;
    c.all(12);
    check(!c.server.lb_bucket_moves() && !c.stats().installed, "idle workers started a move");
    c.install(c.shard_of(A), B);
    require(c.settle() && c.moved() == 1 && c.server.lb_bucket_moves() == 1,
            "positive movement control");
}
