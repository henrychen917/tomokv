// STRICT7STARVE: forced schedules of the prototype A atomic-window starvation (pipelined MGET:MSET,
// depth 32, 1:1; docs/mkopt/starve). Real production owners (Strict3: 8 fused loops, 16 shards);
// every frame goes through the production parser and atomic admission (xshard_prepare), every
// group through the owners, the write gate and production retirement (xshard_retire returns the
// window credit), and a refused frame is re-tried exactly as an IO visit does: script_window_resume
// and, unless its connection is still backpressured, the parser again.
//
// The mechanism. A frame refused by a full atomic window waits under atomic backpressure; only the
// IO's visit of active connections re-tries it, after that pass's receive completions parsed the
// fresh frames of flowing connections. Those frames take every credit that the previous pass's
// retirements freed, so a refused connection waits until a credit happens to survive a pass.
//
// strict7starve-admission (window shrunk to 4 credits): connections y1, y2 hold all four credits
// (two MSETs each); x's MSET is refused (x holds no group). Then ROUNDS times: every owner runs (all
// four groups complete), y1 and y2 retire (four credits free), y1 and y2 receive two fresh MSETs
// each (they take the four credits), and x is visited. Fixed: x has no admitted group, so its next
// visit admits it above the full window (round 1). Negative-control TOMO_STRICT7STARVE_NC_UNFAIR
// (the unfixed admission): x is refused in every round and must fail
// "a refused atomic group of a connection with no admitted group MUST be admitted at its next visit".
//
// strict7starve-parked: x sends MGET ka kb (lean reader R) and SET ka (held by R's key hold: order-
// parked); y1, y2 fill the window with groups that never run. R runs and retires. Fixed: x's next
// visit re-parses SET ka (it needs no credit). Negative-control: SET ka stays parked behind the full
// window and must fail "a frame parked by its own connection's order MUST be re-parsed at its next
// visit once the op it waits for is Done, whatever the atomic window".
//
// strict7starve-cap: y sends three MSETs; the third waits unconsumed while two are in flight, and is
// admitted at the visit after they retire. Negative-control: the third is admitted at once and must
// fail "a connection MUST keep at most kLeanGroupsPerConnection atomic groups in flight".
#if TOMO_STRICT_BUILD
static std::string strict7starve_key(Server& server, int32_t shard, const std::string& prefix) {
    for (uint32_t i = 0; i < 1000000; i++) {
        std::string name = prefix + std::to_string(i);
        if (server.router().shard_of(FlatStore::hash_key(slice(name))) == shard) return name;
    }
    require(false, "strict7starve could not synthesize a shard key");
    return {};
}
// One IO visit of a backpressured connection (io_loop.h visit_active: script_window_resume, then the
// re-parse of the buffered remainder unless the connection is still backpressured).
static void strict7starve_visit(Strict3& s, Client& c) {
    if (c.atomic_backpressure())
        script_window_resume(s.f.server, s.f.io.scatter_pool_, s.f.io_id, c);
    if (!c.parse_backpressure() && c.rpos() < c.rlen()) s.parse_pending(c);
}
static bool strict7starve_last_done(Client& c) {
    auto& rob = c.rob();
    return rob.dispatch_id() > 0 && rob.at(rob.dispatch_id() - 1).state.load() == OpState::Done;
}
// Strict3::retire without its trailing script_window_resume: production retires in the serve
// phase and re-tries a refused frame only at the connection's next visit (strict7starve_visit).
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
    if (count) order::wake_retired(s.f.server.strict_iop(), c, s.f.io_id);
    if (c.rob().quiesced()) c.barrier_release_quiesced();
    return count;
}
static void strict7starve_admission() {
    Strict3 s;
    auto& server = s.f.server;
    constexpr unsigned ROUNDS = 8;
    server.atomic_credits_.init(4);  // exclusive: nothing is admitted yet
    const int32_t A = server.thread(1).shards().front()->id();
    const int32_t B = server.thread(2).shards().front()->id();
    auto key = [&](int32_t shard, const std::string& p) { return strict7starve_key(server, shard, p); };
    auto& x = s.client();
    auto& y1 = s.client();
    auto& y2 = s.client();
    unsigned seq = 0;
    auto mset = [&](const char* who) {
        const std::string n = std::to_string(seq++);
        return std::make_pair(key(A, std::string("s7a-") + who + n + "-"), key(B, std::string("s7b-") + who + n + "-"));
    };
    auto fresh = [&](Client& c, const char* who, unsigned count) {
        const auto [a1, b1] = mset(who);
        const auto [a2, b2] = mset(who);
        if (count == 1) s.parse(c, {{"MSET", a1, who, b1, who}});
        else s.parse(c, {{"MSET", a1, who, b1, who}, {"MSET", a2, who, b2, who}});
    };
    // X1 (x's first group), then y1 (two) and y2 (one) fill the window.
    fresh(x, "x", 1);
    fresh(y1, "y1", 2);
    fresh(y2, "y2", 1);
    require(server.atomic_inflight() == 4 && x.rob().dispatch_id() == 1 && y1.rob().dispatch_id() == 2 &&
                y2.rob().dispatch_id() == 1,
            "X1, y1's two MSETs and y2's MSET hold the four window credits");
    const auto [xa, xb] = mset("x2");
    s.parse(x, {{"MSET", xa, "x2", xb, "x2"}});
    require(x.atomic_backpressure() && x.rob().dispatch_id() == 1 && x.has_atomic_group_io(),
            "x's second MSET X2 is refused by the full window while X1 is in flight");
    std::puts("ARMED witness window full (4 of 4 credits); X2 refused while x holds X1");
    unsigned round = 0;
    for (; round < ROUNDS && x.rob().dispatch_id() == 1; ++round) {
        for (unsigned r = 0; r < 64 && !(strict7starve_last_done(y1) && strict7starve_last_done(y2) &&
                                         x.rob().at(x.rob().flush_id()).state.load() == OpState::Done);
             ++r)
            s.pump(1);
        // Serve phase: every Done group retires (x now holds no admitted group).
        strict7starve_retire(s, y1);
        strict7starve_retire(s, y2);
        strict7starve_retire(s, x);
        require(y1.rob().quiesced() && y2.rob().quiesced() && x.rob().flush_id() == 1,
                "y1, y2 and X1 retired");
        require(!x.has_atomic_group_io() && server.atomic_inflight() == 0,
                "every group retired: x holds no admitted group and the window is empty");
        // Next pass: receive completions of flowing connections are parsed before the visit of
        // refused ones; y1 and y2's fresh MSETs take the four freed credits.
        fresh(y1, "y1", 2);
        fresh(y2, "y2", 2);
        require(server.atomic_inflight() == 4, "fresh frames of y1 and y2 refill the window");
        strict7starve_visit(s, x);
    }
    std::printf("ARMED witness %u round(s) of retirement + fresh frames; X2 dispatched=%d inflight=%u\n",
                round, int(x.rob().dispatch_id() == 2), unsigned(server.atomic_inflight()));
    std::fflush(stdout);
    require(x.rob().dispatch_id() == 2,
            "a refused atomic group of a connection with no admitted group MUST be admitted at its "
            "next visit");
    require(round == 1 && server.atomic_inflight() == 5, "X2 is admitted above the full window at x's first visit");
    for (unsigned r = 0; r < 64 && !(strict7starve_last_done(x) && strict7starve_last_done(y1) &&
                                     strict7starve_last_done(y2)); ++r)
        s.pump(1);
    require(strict7starve_last_done(x), "X2 completes");
    require(s.retire(x) == 1, "X2 retires");
    auto& reader = s.client();
    const std::string got_a = command(s.f, reader, {Slice("GET"), slice(xa)});
    const std::string got_b = command(s.f, reader, {Slice("GET"), slice(xb)});
    if (got_a != "$2\r\nx2\r\n" || got_b != "$2\r\nx2\r\n")
        std::fprintf(stderr, "strict7starve: GET xa=%s GET xb=%s\n", got_a.c_str(), got_b.c_str());
    require(got_a == "$2\r\nx2\r\n" && got_b == "$2\r\nx2\r\n", "X2 wrote both keys");
    std::puts("ARMED strict7starve-admission PASS");
}
static void strict7starve_parked() {
    Strict3 s;
    auto& server = s.f.server;
    constexpr unsigned VISITS = 8;
    server.atomic_credits_.init(4);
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
    std::puts("ARMED witness window full (4 of 4 credits, groups never run); R done and retired, SET ka parked");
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
