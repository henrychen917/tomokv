static std::string strict7starve_key(Server& server, int32_t shard, const std::string& prefix) {
    for (uint32_t i = 0; i < 1000000; i++) {
        std::string name = prefix + std::to_string(i);
        if (server.router().shard_of(FlatStore::hash_key(slice(name))) == shard) return name;
    }
    require(false, "strict7starve could not synthesize a shard key");
    return {};
}
// Only non-members (e.g. a key hold) can retry here. An enrolled frame
// must survive this active visit unchanged, even after the hint clears.
static void strict7starve_visit(Strict3& s, Client& c) {
    if (c.atomic_backpressure())
        script_window_resume(s.f.server, s.f.io.scatter_pool_, s.f.io_id, c);
    if (!c.parse_backpressure() && c.has_frame()) s.parse_pending(c);
}
static bool strict7starve_last_done(Client& c) {
    auto& rob = c.rob();
    return rob.dispatch_id() > 0 && rob.at(rob.dispatch_id() - 1).state.load() == OpState::Done;
}
// Separate retirement from the active walk so a competing IO can run in between.
static unsigned strict7starve_retire(Strict3& s, Client& c) {
    const auto saved = rob_drain_cut;
    rob_drain_cut = {&c.rob(), s.limit(c)};
    const auto count = c.rob().drain([&](Op& op) {
        if (op.has_scatter_state())
            xshard_retire(s.f.server, s.f.server.thread(s.f.io_id), s.f.io.ring_, c, op,
                          s.f.io.scatter_pool_, s.f.io_id, nullptr, nullptr, nullptr);
        if (op.has_multi_state()) multi_retire_entry(s.f.io, c, op);
    });
    rob_drain_cut = saved;
#if TOMO_STRICT_BUILD
    if (count) order::wake_retired(s.f.server.strict_iop(), c, s.f.io_id);
#endif
    if (c.rob().quiesced()) c.barrier_release_quiesced();
    return count;
}
static void strict7starve_admission(bool ceiling) {
    Strict3 s;
    auto& server = s.f.server;
    auto& io = s.f.io;
    auto& local = server.thread(s.f.io_id).atomic_admission_state();
    fixed_window(server, 8);
    const auto A = server.thread(1).shards().front()->id();
    const auto B = server.thread(2).shards().front()->id();
    auto a = [&](const char* who) { return strict7starve_key(server, A, who); };
    auto b = [&](const char* who) { return strict7starve_key(server, B, who); };
    auto& x = s.client();
    auto& y1 = s.client();
    auto& y2 = s.client();
    auto& older = s.client();
    s.parse(x, {{"MSET", a("X1"), "1", b("X1"), "1"}});
    s.parse(y1, {{"MSET", a("Y1"), "1", b("Y1"), "1"}, {"MSET", a("Y2"), "2", b("Y2"), "2"}});
    s.parse(y2, {{"MSET", a("Y3"), "3", b("Y3"), "3"}});
    require(server.atomic_inflight() == 4 && x.rob().dispatch_id() == 1 &&
            y1.rob().dispatch_id() == 2 && y2.rob().dispatch_id() == 1, "four real groups admitted");

    require(local.keys == 8, "four two-key groups fill this window");
    if (ceiling) {
        s.parse(older, {{"MSET", a("A1"), "1", b("A1"), "1"},
                        {"MSET", a("A2"), "2", b("A2"), "2"}});
        require(older.has_frame() && !older.rob().dispatch_id() && older.capacity_wait(), "two-frame prefix already ahead of X2");
    }
    const auto xa = a("X2"), xb = b("X2");
    s.parse(x, {{"MSET", xa, "x2", xb, "x2"}});
    const auto unread = x.rpos();
    require(x.capacity_wait() && x.atomic_backpressure() && x.rob().dispatch_id() == 1 &&
                x.has_atomic_group_io() && x.has_parked_head(), "X2 enrolled with X1 in flight");
    for (unsigned i = 0; i < 64 && !strict7starve_last_done(x); ++i) s.pump(1);
    require(strict7starve_retire(s, x) == 1 && !x.has_atomic_group_io(), "only X1 retired");
    uint64_t token;
    const auto peer = (s.f.io_id + 1) % server.nthreads();
    require(server.atomic_try_admit(peer, token, 4096), "independent peer fills its own window");
    strict7starve_visit(s, x);
    require(x.capacity_wait() && (x.rpos() == unread || x.has_frame()) && x.rob().dispatch_id() == 1,
            "active parser cannot bypass the ordered line");
    PassRequests pass;
    pass.allowance = task_pass_allowance(server.nthreads());
    auto* saved = std::exchange(pass_requests_local, &pass);
    auto retry = [&](bool spent = false) {
        PassRequestWindow window;
        if (spent) pass.used = pass.allowance;
        return io.capacity_wait_retry([&](Client* c) { s.parse_pending(*c); });
    };
    if (ceiling) {
        require(!retry(true) && pass.skipped && io.capacity_waiters_.front().owed,
                "pass exhausted with room for the oldest waiter");
        uint64_t fresh;
        require(!server.atomic_try_admit(s.f.io_id, fresh, 1), "no local bypass");
        retry();
        std::printf("ARMED witness older=%llu X2 unread=%d\n",
                    (unsigned long long)older.rob().dispatch_id(), int((x.rpos() == unread || x.has_frame())));
        require(older.rob().dispatch_id() == 2 && local.keys == 10 && (x.rpos() == unread || x.has_frame()) &&
                x.rob().dispatch_id() == 1, "older visit admits the entire batch first");
        for (unsigned j = 0; j < 64 && !strict7starve_last_done(older); ++j) s.pump(1);
        require(strict7starve_retire(s, older) == 2 && local.keys == 6, "older receipts");
    }
    retry();
    if (!ceiling) std::printf("ARMED witness first ordered visit X2 dispatched=%d\n",
                              int(x.rob().dispatch_id() == 2));
    require(x.rob().dispatch_id() == 2 && pass.wait_visits == 1 && local.keys == 8,
            "X2 must take its first eligible ordered visit");
    pass_requests_local = saved;
    require(!x.capacity_wait() && !x.has_frame() && io.capacity_waiters_.empty(),
            "X2 consumed once and unlinked");
    for (unsigned i = 0; i < 64 && !strict7starve_last_done(x); ++i) s.pump(1);
    require(s.retire(x) == 1, "X2 retires");
    auto& reader = s.client();
    for (const auto& key : {xa, xb})
        require(command(s.f, reader, {Slice("GET"), slice(key)}) == "$2\r\nx2\r\n",
                "X2 wrote both keys");
    server.atomic_retire_group(peer, token);
    require(s.retire(y1) == 2 && s.retire(y2) == 1 && !server.atomic_inflight(), "all credits returned");
}
// A blocked owner must pass an unused turn to a disjoint local waiter.
static void strict7starve_handoff() {
    Strict3 s;
    auto& server = s.f.server;
    auto& io = s.f.io;
    auto& a = s.client();
    auto& b = s.client();
    auto key = [&](unsigned owner) {
        return strict7starve_key(server, server.thread(owner).shards().front()->id(), "handoff-");
    };
    auto& local = server.thread(s.f.io_id).atomic_admission_state();
    fixed_window(server, 8);
    uint64_t token;
    require(server.atomic_try_admit(s.f.io_id, token, 8), "handoff fill");
    s.parse(a, {{"MSET", key(3), "a", key(4), "a"}});
    s.parse(b, {{"MSET", key(1), "b", key(2), "b"}});
    require(a.capacity_wait() && b.capacity_wait() && local.queued,
            "the first issuer is enrolled once for both clients");
    auto& blocked = server.thread(3);
    unsigned fills = 0;
    while (blocked.post_task_quiet(s.f.io_id, Task{}, io.self_->sig())) ++fills;
    require(fills && !blocked.task_free_slots(s.f.io_id), "older lane filled after enrollment");
    server.atomic_retire_group(s.f.io_id, token);
    auto retry = [&] { return io.capacity_wait_retry([&](Client* c) { s.parse_pending(*c); }); };
    require(retry() == 1 && a.has_parked_head() && a.capacity_wait() && !a.has_atomic_group_io() &&
                b.rob().dispatch_id() == 1 && !b.capacity_wait() && local.keys == 2 &&
                server.atomic_inflight() == 1, "an unused local turn passes to the disjoint waiter");
    unsigned removed = 0;
    blocked.drain_tasks_unmasked([&](const Task&) { ++removed; });
    require(removed == fills, "no partial publication on the missing lane");
    s.pump();
    require(s.retire(b) == 1, "disjoint member returns one credit");
    require(retry() == 1 && !a.capacity_wait(), "older member resumes when its lane opens");
    s.pump();
    require(s.retire(a) == 1 && !server.atomic_inflight() && !local.keys, "older member retires once");
}
static void strict7starve_admission() {
    strict7starve_admission(false);
    strict7starve_admission(true);
    strict7starve_handoff();
    std::puts("ARMED strict7starve-admission PASS");
}
#if TOMO_STRICT_BUILD
static void strict7starve_parked() {
    Strict3 s;
    auto& server = s.f.server;
    constexpr unsigned VISITS = 8;
    auto& local = server.thread(s.f.io_id).atomic_admission_state();
    fixed_window(server, 8);
    const int32_t A = server.thread(1).shards().front()->id();
    const int32_t B = server.thread(2).shards().front()->id();
    const int32_t C = server.thread(3).shards().front()->id();
    const int32_t D = server.thread(4).shards().front()->id();
    auto key = [&](int32_t shard, const std::string& p) { return strict7starve_key(server, shard, p); };
    auto& y1 = s.client();
    auto& y2 = s.client();
    auto& x = s.client();
    s.parse(y1, {{"MSET", key(C, "s7p-c1-"), "y", key(D, "s7p-d1-"), "y"},
                 {"MSET", key(C, "s7p-c2-"), "y", key(D, "s7p-d2-"), "y"}});
    s.parse(y2, {{"MSET", key(C, "s7p-c3-"), "y", key(D, "s7p-d3-"), "y"},
                 {"MSET", key(C, "s7p-c4-"), "y", key(D, "s7p-d4-"), "y"}});
    require(server.atomic_inflight() == 4, "y1 and y2 hold the four window credits");
    std::vector<Task> pool;
    for (unsigned owner = 0; owner < 8; ++owner)
        server.thread(owner).drain_tasks_unmasked([&](const Task& t) { pool.push_back(t); });
    const std::string ka = key(A, "s7p-ka-"), kb = key(B, "s7p-kb-");
    s.parse(x, {{"MGET", ka, kb}, {"SET", ka, "x"}});
    require(x.rob().dispatch_id() == 1 && x.strict_order_parked() && x.atomic_backpressure(),
            "R = MGET ka kb dispatched; SET ka parked behind R's key hold");
    std::vector<Task> r_tasks;
    for (unsigned owner = 0; owner < 8; ++owner)
        server.thread(owner).drain_tasks_unmasked([&](const Task& t) {
            if (t.client == &x) r_tasks.push_back(t); else pool.push_back(t);
        });
    require(r_tasks.size() == 2, "R posted one fragment per shard");
    for (const auto& t : r_tasks) s.run(t);
    strict14_round2_here(s);  // STRICT14 R2IO: round 2 on the coordinator IO
    require(strict7starve_last_done(x), "R completed (round 2 accepted)");
    require(strict7starve_retire(s, x) == 1, "R retires");
    std::puts("ARMED witness window full (8 of 8 keys, groups never run); R done and retired, SET ka parked");
    unsigned visits = 0;
    for (; visits < VISITS && x.rob().dispatch_id() == 1; ++visits) strict7starve_visit(s, x);
    std::printf("ARMED witness %u visit(s); SET ka dispatched=%d\n", visits, int(x.rob().dispatch_id() == 2));
    std::fflush(stdout);
    require(x.rob().dispatch_id() == 2,
            "a frame parked by its own connection's order MUST be re-parsed at its next visit once the "
            "op it waits for is Done, whatever the atomic window");
    for (const auto& t : pool) s.run(t);
    pool.clear();
    for (unsigned r = 0; r < 64 && !(strict7starve_last_done(x) && strict7starve_last_done(y1) &&
                                     strict7starve_last_done(y2)); ++r)
        s.pump(1);
    require(strict7starve_last_done(x) && s.retire(x) == 1, "SET ka executes and retires");
    require(command(s.f, s.client(), {Slice("GET"), slice(ka)}) == "$1\r\nx\r\n", "SET ka wrote ka");
    std::puts("ARMED strict7starve-parked PASS");
}
static void strict7starve_cap() {
    Strict3 s;
    auto& server = s.f.server;
    const int32_t A = server.thread(1).shards().front()->id();
    const int32_t B = server.thread(2).shards().front()->id();
    auto key = [&](int32_t shard, const std::string& p) { return strict7starve_key(server, shard, p); };
    auto& y = s.client();
    s.parse(y, {{"MSET", key(A, "s7c-a1-"), "1", key(B, "s7c-b1-"), "1"},
                {"MSET", key(A, "s7c-a2-"), "2", key(B, "s7c-b2-"), "2"},
                {"MSET", key(A, "s7c-a3-"), "3", key(B, "s7c-b3-"), "3"}});
    std::printf("ARMED witness three MSETs parsed: dispatched=%llu backpressure=%d\n",
                static_cast<unsigned long long>(y.rob().dispatch_id()), int(y.atomic_backpressure()));
    std::fflush(stdout);
    require(y.rob().dispatch_id() == order::kLeanGroupsPerConnection && y.atomic_backpressure(),
            "a connection MUST keep at most kLeanGroupsPerConnection atomic groups in flight");
    for (unsigned r = 0; r < 64 && !strict7starve_last_done(y); ++r) s.pump(1);
    strict7starve_visit(s, y);
    require(y.rob().dispatch_id() == 2, "the third waits while its two groups are unretired");
    require(s.retire(y) == 2, "the two groups retire");
    strict7starve_visit(s, y);
    require(y.rob().dispatch_id() == 3, "the third is admitted at the visit after they retire");
    for (unsigned r = 0; r < 64 && !strict7starve_last_done(y); ++r) s.pump(1);
    require(strict7starve_last_done(y) && s.retire(y) == 1, "the third completes and retires");
    std::puts("ARMED strict7starve-cap PASS");
}
static void strict7starve_all(const std::string& row) {
    if (row == "strict7starve" || row == "strict7starve-admission") strict7starve_admission();
    if (row == "strict7starve" || row == "strict7starve-parked") strict7starve_parked();
    if (row == "strict7starve" || row == "strict7starve-cap") strict7starve_cap();
    if (row != "strict7starve" && row != "strict7starve-admission" && row != "strict7starve-parked" &&
        row != "strict7starve-cap")
        require(false, "unknown strict7starve row");
}
#else
static void strict7starve_all(const std::string&) {
    require(false, "strict7starve rows need the strict build (TOMO_STRICT_BUILD=1)");
}
#endif
