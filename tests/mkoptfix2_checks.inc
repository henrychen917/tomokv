// MKOPTFIX2: forced owner schedule of the prototype A claim-fallback convoy (32-key pipelined
// MGET:MSET). Real production owners (Strict3: 8 fused loops, 16 shards, the IO
// on owner 7); every frame is dispatched by the production parser and every task runs through
// ExLoopT::execute and the owners' production retry lanes, in an order this schedule chooses.
//
// The mechanism. A claim fallback E (the synthetic read-only EXEC of a lean reader whose two
// optimistic attempts failed) has one participant per shard. Participants arrive, then each places
// its read claims when it is next polled; an atomic MSET writing a claimed key waits for the claim
// (watch_group_write_ready, all units). A participant that waits before placing (its siblings'
// arrival, or its arrival scan) returned Retry: the owner's SLOW lane, polled one entry per pass
// behind every other parked transaction fragment of that owner. So a sibling's placed claim held
// the MSET for as many owner passes as the slow lane was long (0.5-2 s per fallback at the
// 32-key pipelined cells, where dozens of fallbacks with ~28 participants each filled the lanes).
//
// The schedule (owners 1, 2, 3, 4, 5; K = 24):
//   X0 = MULTI SET kz_0..kz_23 (shard A, owner 1) SET k3 (owner 3) EXEC: its A participant places
//        write claims on every kz_i and waits for its owner-3 participant (never run until the end).
//   F_i = MULTI SET kz_i (A) SET k4_i (owner 4) EXEC, i < K: both participants arrive; the A
//        participant cannot place (X0's older write claim) and stands in line on A.
//   G = MSET unrelated keys on A and C3. Install G_A alone. The first blind record
//        puts the F_i back in owner 1's slow lane. Leave G undecided until R and W finish.
//   R = MGET ka kb (ka on A, kb on shard B of owner 2) fails two optimistic attempts (another
//        connection writes ka between each wave's fragments) -> claim fallback E (E_A, E_B).
//   E_A runs: arrives and waits for E_B's arrival. E_B runs: arrives (all arrived), places its read
//        claim on kb and waits for E_A to place.
//   W = MSET kb kw (kw on owner 5): W_5 installs (undecided), W_B waits for E's claim on kb.
//   Then owners 1, 2, 5 and the IO run 12 production passes.
// Fixed: E_A waits in the fast lane, places on the first pass, E reads one instant and releases
// its claims, W installs: R and W are Done within the 12 passes. The negative-control
// TOMO_MKOPTFIX2_NC_SLOW_ARRIVAL (E_A in the slow lane, as before) leaves E_A behind the K parked
// F_i fragments, so after 12 passes R and W are not Done: it must fail
// "a claim fallback participant waiting before placement MUST be polled every owner pass".
#if TOMO_STRICT_BUILD
static std::string mkoptfix2_key(Server& server, int32_t shard, const std::string& prefix) {
    for (uint32_t i = 0; i < 1000000; i++) {
        std::string name = prefix + std::to_string(i);
        if (server.router().shard_of(FlatStore::hash_key(slice(name))) == shard) return name;
    }
    require(false, "mkoptfix2 could not synthesize a shard key");
    return {};
}
static void mkoptfix2_slow_lane() {
    Strict3 s;
    auto& server = s.f.server;
    constexpr unsigned O1 = 1, O2 = 2, O3 = 3, O4 = 4, O5 = 5;  // never the IO's owner (7)
    constexpr unsigned K = 24, PASSES = 12;
    const int32_t A = server.thread(O1).shards().front()->id();
    const int32_t B = server.thread(O2).shards().front()->id();
    const int32_t C3 = server.thread(O3).shards().front()->id();
    const int32_t C4 = server.thread(O4).shards().front()->id();
    const int32_t C5 = server.thread(O5).shards().front()->id();
    const std::string ka = mkoptfix2_key(server, A, "mk2-ka-"), kb = mkoptfix2_key(server, B, "mk2-kb-");
    const std::string k3 = mkoptfix2_key(server, C3, "mk2-k3-"), kw = mkoptfix2_key(server, C5, "mk2-kw-");
    std::vector<std::string> kz, k4;
    for (unsigned i = 0; i < K; ++i) {
        kz.push_back(mkoptfix2_key(server, A, "mk2-kz" + std::to_string(i) + "-"));
        k4.push_back(mkoptfix2_key(server, C4, "mk2-k4" + std::to_string(i) + "-"));
    }
    auto& p = s.client();  // the lean reader R
    auto& q = s.client();  // invalidates R's optimistic attempts
    auto& x = s.client();  // X0
    std::vector<Client*> fill;
    for (unsigned i = 0; i < K; ++i) fill.push_back(&s.client());
    auto& w = s.client();  // W
    std::vector<Task> pool;
    auto take = [&] {
        for (unsigned owner = 0; owner < 8; ++owner)
            server.thread(owner).drain_tasks_unmasked([&](const Task& t) { pool.push_back(t); });
    };
    auto pick = [&](Client& c, int32_t shard, bool tagged) {
        for (auto it = pool.begin(); it != pool.end(); ++it)
            if (it->client == &c && it->shard == shard && multi_task_tagged(*it) == tagged) {
                const Task t = *it;
                pool.erase(it);
                return t;
            }
        std::fprintf(stderr, "mkoptfix2: no task client=%llu shard=%d tagged=%d\n",
                     static_cast<unsigned long long>(c.id()), shard, int(tagged));
        require(false, "mkoptfix2 schedule task posted");
        return Task{};
    };
    auto last_done = [](Client& c) {
        auto& rob = c.rob();
        return rob.dispatch_id() > 0 && rob.at(rob.dispatch_id() - 1).state.load() == OpState::Done;
    };
    auto& owner1 = s.f.loops[O1];
    auto slow_lane = [&] { return owner1.multi_retries_.count - owner1.multi_retries_.fast_count; };
    // X0: write claims on every kz_i placed on A, its owner-3 participant left unrun.
    {
        std::string wire;
        auto add = [&](std::initializer_list<std::string> args) {
            wire += "*" + std::to_string(args.size()) + "\r\n";
            for (const auto& arg : args) wire += "$" + std::to_string(arg.size()) + "\r\n" + arg + "\r\n";
        };
        add({"MULTI"});
        for (unsigned i = 0; i < K; ++i) add({"SET", kz[i], "x0"});
        add({"SET", k3, "x0"});
        add({"EXEC"});
        size_t room = 0;
        require(x.read_space_impl<false>(wire.size(), room, true, 1u << 20, 0) && room >= wire.size(),
                "mkoptfix2 X0 input room");
        std::memcpy(x.rbuf() + x.rlen(), wire.data(), wire.size());
        x.commit_read(wire.size());
        s.parse_pending(x);
    }
    take();
    const Task x_a = pick(x, A, true), x_3 = pick(x, C3, true);
    s.run(x_3);
    s.run(x_a);
    require(!last_done(x) && server.shard(A).has_watches(),
            "X0 placed its write claims on A and waits for its owner-3 participant");
    // F_i: arrived. The A participant waits for X0's older claim off the poll lists.
    for (unsigned i = 0; i < K; ++i) {
        s.parse(*fill[i], {{"MULTI"}, {"SET", kz[i], "f"}, {"SET", k4[i], "f"}, {"EXEC"}});
        take();
        const Task f_4 = pick(*fill[i], C4, true), f_a = pick(*fill[i], A, true);
        s.run(f_4);
        s.run(f_a);
        require(multi_owner_retry_node(f_a).line == &server.txn_retry_line(A),
                "F_i parked on the quiet shard before its first blind record");
    }
    auto& g = s.client();
    const auto ga = mkoptfix2_key(server, A, "mk2-blind-a-");
    const auto gc = mkoptfix2_key(server, C3, "mk2-blind-c-");
    s.parse(g, {{"MSET", ga, "g", gc, "g"}});
    take();
    const Task g_a = pick(g, A, false), g_c = pick(g, C3, false);
    s.run(g_a);
    require(!last_done(g) && server.shard(A).store().atomic_may_have_blind_records(),
            "unrelated MSET installed its first blind record on A");
    owner1.service_multi_retries();
    require(slow_lane() >= K, "K transaction fragments parked in owner 1's slow lane");
    std::printf("ARMED witness owner 1 slow lane holds %u parked fragment(s)\n", slow_lane());
    // R: its failed optimistic attempts hand it to its claim fallback.
    s.parse(p, {{"MGET", ka, kb}});
    require(p.rob().dispatch_id() == 1, "R dispatched");
    take();
    std::array<std::string, 2> values{"q1", "q2"};  // post() borrows argument bytes until execution
    auto lane_pending = [&] { return server.multi_retry_lane(s.f.io_id).head.load() != nullptr; };
    unsigned waves = 0;
    for (; waves < order::kLeanAttempts + 2 && !lane_pending(); ++waves) {  // MKOPT3: kLeanAttempts
        const Task ra = pick(p, A, false);
        s.run(ra);
        const auto write = s.post(q, {Slice("SET"), slice(ka), slice(values[waves % 2])});
        s.run(write);
        require(s.done(write) && s.retire(q) == 1, "q's write to ka executed and retired");
        const Task rb = pick(p, B, false);
        s.run(rb);
        strict14_round2_here(s);  // STRICT14 R2IO: round 2 on the coordinator IO
        take();
    }
    require(lane_pending() && waves == order::kLeanAttempts && !last_done(p),
            "kLeanAttempts failed optimistic attempts hand R to its claim fallback");
    if (server.multi_retry_lane(s.f.io_id).head.load()) multi_retry_lane_note_pending();
    multi_owner_pass_entry(s.f.io);  // the IO dispatches the claim fallback E
    take();
    const Task e_a = pick(p, A, true), e_b = pick(p, B, true);
    require(pool.empty(), "no other task was posted");
    std::puts("ARMED mkoptfix2 R handed to its claim fallback E (participants on owners 1 and 2)");
    // E_A arrives first and waits for E_B's arrival.
    const unsigned ahead = slow_lane();
    s.run(e_a);
    const bool e_a_fast = multi_owner_retry_node(e_a).fast;
    std::printf("ARMED witness E_A waits for arrival in owner 1's %s lane (%u parked fragment(s) in the slow lane)\n",
                e_a_fast ? "fast" : "slow", ahead);
    // E_B arrives (all arrived), places its read claim on kb, waits for E_A to place.
    s.run(e_b);
    require(!last_done(p) && server.shard(B).has_watches(), "E placed its read claim on kb (owner 2)");
    // W: W_5 installs undecided; W_B waits for E's claim on kb.
    s.parse(w, {{"MSET", kb, "w1", kw, "w1"}});
    take();
    const Task w_b = pick(w, B, false), w_5 = pick(w, C5, false);
    require(pool.empty(), "W posted two fragments");
    s.run(w_5);
    s.run(w_b);
    require(!last_done(w), "W waits for E's read claim on kb");
    std::puts("ARMED witness W installed on owner 5 and waits on owner 2 for E's claim on kb");
    std::fflush(stdout);  // a failing witness _Exits: keep its ARMED lines
    // Owners 1, 2 and 5 and the IO run PASSES production passes (owners 3 and 4 do not run: X0
    // keeps its claims and the F_i stay parked behind it).
    unsigned passes = 0;
    for (; passes < PASSES && !(last_done(p) && last_done(w)); ++passes) {
        for (unsigned id : {O1, O2, O5, static_cast<unsigned>(s.f.io_id)}) {
            server.ord_poll(id);
            auto& l = s.f.loops[id];
            l.service_multi_retries();
            l.service_atomic_deferred();
            l.service_xshard_retries();
            l.drain_tasks(true);
            l.flush_xshard_commits();
        }
        if (server.multi_retry_lane(s.f.io_id).head.load()) multi_retry_lane_note_pending();
        multi_owner_pass_entry(s.f.io);
    }
    if (!(last_done(p) && last_done(w)))
        std::fprintf(stderr,
                     "mkoptfix2: after %u owner passes R done=%d W done=%d; E_A in the %s lane behind "
                     "%u parked fragment(s)\n",
                     passes, int(last_done(p)), int(last_done(w)), e_a_fast ? "fast" : "slow", ahead);
    require(last_done(p) && last_done(w),
            "a claim fallback participant waiting before placement MUST be polled every owner pass");
    std::printf("ARMED mkoptfix2 E and W done after %u owner pass(es) (limit %u)\n", passes, PASSES);
    // One instant: E read under its read claims after q's last write, before W installed kb.
    Op& reader = p.rob().at(0);
    strict3mget_reply(s, p, reader);
    const std::string reply(reader.reply.data(), reader.reply.size());
    require(reply == "*2\r\n$2\r\n" + values[(waves - 1) % 2] + "\r\n$-1\r\n",
            "R reads q's last value of ka and kb absent (one instant)");
    require(s.retire(p) == 1, "R retires");
    // Let G, X0 and every F_i finish (all owners), then check their writes.
    s.run(g_c);
    for (unsigned round = 0; round < 512; ++round) {
        bool all = last_done(x) && last_done(w) && last_done(g);
        for (auto* c : fill) all &= last_done(*c);
        if (all) break;
        strict3mget_pump(s, 1);
    }
    bool all = last_done(x) && last_done(w) && last_done(g);
    for (auto* c : fill) all &= last_done(*c);
    require(all, "X0, every F_i and W complete once X0's owner-3 participant runs");
    auto& check = s.client();
    require(command(s.f, check, {Slice("GET"), slice(kb)}) == "$2\r\nw1\r\n" &&
                command(s.f, check, {Slice("GET"), slice(kw)}) == "$2\r\nw1\r\n",
            "W installed kb and kw");
    for (unsigned i = 0; i < K; ++i)
        require(command(s.f, check, {Slice("GET"), slice(kz[i])}) == "$1\r\nf\r\n",
                "F_i installed kz_i after X0 (claims serialize the two writers)");
    std::puts("ARMED mkoptfix2 PASS");
}
// MKOPTFIX2 part 2 (row 'mkoptfix2-older'): the claim fallback waits until every older op of its
// connection is Done. Connection p: W0 = MSET w0c w0d (owners 3, 4; never run until the end, so
// unperformed), W1 = MSET w1a w1c (owners 1, 3; deferred at the write gate behind W0), R = MGET ka kb
// (owners 1, 2; failed optimistic attempts -> claim fallback E), R2 = MGET ka2 kb2 (a younger
// lean reader on other keys; it passes R's hold). Unfixed (TOMO_MKOPTFIX2_NC_NO_WAIT), E dispatches
// at once; its fragment on shard A is deferred behind W1 (a tagged fragment touches its whole shard
// and W1 has a key on A), and R2's fragment on A queues behind that deferred fragment, so R2 cannot
// complete before W0 is performed although it shares nothing with W0, W1 or R: it must fail "a
// younger frame of the connection MUST NOT queue behind the claim fallback while the fallback waits
// for an older op". Fixed: E stays in the IO retry lane until W0 and W1 are Done; R2 completes
// while W0 is still unperformed, then W0 runs and W1, E and R complete (R reads one instant).
static void mkoptfix2_older() {
    Strict3 s;
    auto& server = s.f.server;
    constexpr unsigned O1 = 1, O2 = 2, O3 = 3, O4 = 4;
    const int32_t A = server.thread(O1).shards().front()->id();
    const int32_t B = server.thread(O2).shards().front()->id();
    const int32_t C = server.thread(O3).shards().front()->id();
    const int32_t D = server.thread(O4).shards().front()->id();
    const std::string w0c = mkoptfix2_key(server, C, "mk2o-w0c-"), w0d = mkoptfix2_key(server, D, "mk2o-w0d-");
    const std::string w1a = mkoptfix2_key(server, A, "mk2o-w1a-"), w1c = mkoptfix2_key(server, C, "mk2o-w1c-");
    const std::string ka = mkoptfix2_key(server, A, "mk2o-ka-"), kb = mkoptfix2_key(server, B, "mk2o-kb-");
    const std::string ka2 = mkoptfix2_key(server, A, "mk2o-ka2-"), kb2 = mkoptfix2_key(server, B, "mk2o-kb2-");
    auto& p = s.client();
    auto& q = s.client();
    std::vector<Task> pool;
    auto take = [&] {
        for (unsigned owner = 0; owner < 8; ++owner)
            server.thread(owner).drain_tasks_unmasked([&](const Task& t) { pool.push_back(t); });
    };
    auto pick = [&](uint64_t op, int32_t shard, bool tagged) {
        for (auto it = pool.begin(); it != pool.end(); ++it)
            if (it->client == &p && it->op_id == op && it->shard == shard && multi_task_tagged(*it) == tagged) {
                const Task t = *it;
                pool.erase(it);
                return t;
            }
        std::fprintf(stderr, "mkoptfix2-older: no task op=%llu shard=%d tagged=%d\n",
                     static_cast<unsigned long long>(op), shard, int(tagged));
        require(false, "mkoptfix2-older schedule task posted");
        return Task{};
    };
    auto has = [&](uint64_t op, bool tagged) {
        for (const auto& t : pool) if (t.client == &p && t.op_id == op && multi_task_tagged(t) == tagged) return true;
        return false;
    };
    auto done = [&](uint64_t op) { return p.rob().at(op).state.load() == OpState::Done; };
    constexpr uint64_t W0 = 0, W1 = 1, R = 2, R2 = 3;
    s.parse(p, {{"MSET", w0c, "w0", w0d, "w0"}, {"MSET", w1a, "w1", w1c, "w1"}, {"MGET", ka, kb}});
    require(p.rob().dispatch_id() == 3, "W0, W1 and R dispatched (R shares no key with W0 or W1)");
    take();
    const Task w0_c = pick(W0, C, false), w0_d = pick(W0, D, false);
    const Task w1_a = pick(W1, A, false), w1_c = pick(W1, C, false);
    s.run(w1_a);
    require(!done(W1) && s.f.loops[O1].strict_has_gated(), "W1 deferred at the write gate behind W0 on owner 1");
    std::puts("ARMED witness W0 unperformed; W1 deferred at the write gate behind it on owner 1");
    // R: every optimistic attempt fails.
    std::array<std::string, 2> values{"q1", "q2"};
    auto lane_pending = [&] { return server.multi_retry_lane(s.f.io_id).head.load() != nullptr; };
    unsigned waves = 0;
    for (; waves < order::kLeanAttempts + 2 && !lane_pending(); ++waves) {  // MKOPT3: kLeanAttempts
        const Task ra = pick(R, A, false);
        s.run(ra);
        const auto write = s.post(q, {Slice("SET"), slice(ka), slice(values[waves % 2])});
        s.run(write);
        require(s.done(write) && s.retire(q) == 1, "q's write to ka executed and retired");
        const Task rb = pick(R, B, false);
        s.run(rb);
        strict14_round2_here(s);  // STRICT14 R2IO: round 2 on the coordinator IO
        take();
    }
    require(lane_pending() && waves == order::kLeanAttempts && !done(R),
            "kLeanAttempts failed optimistic attempts hand R to its claim fallback");
    multi_retry_lane_note_pending();
    multi_owner_pass_entry(s.f.io);
    take();
    const bool dispatched = has(R, true);
    bool e_a_deferred = false;
    if (dispatched) {
        const Task e_a = pick(R, A, true);
        s.run(e_a);
        e_a_deferred = !done(R);
    }
    std::printf("ARMED witness claim fallback dispatched with W0 and W1 in flight: %d (fragment on A deferred: %d)\n",
                int(dispatched), int(e_a_deferred));
    // R2: a younger lean reader on other keys.
    s.parse(p, {{"MGET", ka2, kb2}});
    require(p.rob().dispatch_id() == 4, "R2 dispatched (it passes R's key-overlap hold)");
    take();
    const Task r2_b = pick(R2, B, false), r2_a = pick(R2, A, false);
    s.run(r2_b);
    s.run(r2_a);
    strict14_round2_lane(s);  // STRICT14 R2IO: R2's round 2 on the coordinator IO
    for (unsigned pass = 0; pass < 8 && !done(R2); ++pass)
        for (unsigned id : {O1, O2, static_cast<unsigned>(s.f.io_id)}) {
            server.ord_poll(id);
            auto& l = s.f.loops[id];
            l.service_multi_retries();
            l.service_atomic_deferred();
            l.drain_tasks(true);
            l.flush_xshard_commits();
        }
    std::printf("ARMED witness R2 (other keys) done while W0 is unperformed: %d\n", int(done(R2)));
    std::fflush(stdout);
    if (!done(R2))
        std::fprintf(stderr, "mkoptfix2-older: R2 not done after 8 passes of owners 1, 2 and the IO; W0 done=%d "
                     "W1 done=%d; fallback dispatched=%d\n", int(done(W0)), int(done(W1)), int(dispatched));
    require(done(R2) && !done(W0) && !done(W1),
            "a younger frame of the connection MUST NOT queue behind the claim fallback while the fallback "
            "waits for an older op");
    require(!dispatched, "the claim fallback MUST NOT dispatch while an older op of its connection is unfinished");
    std::puts("ARMED mkoptfix2-older R2 completed with W0 unperformed; the claim fallback waits in the IO lane");
    // Release W0: W0, W1, then E and R complete.
    s.run(w0_c);
    s.run(w0_d);
    s.run(w1_c);
    for (unsigned round = 0; round < 256 && !(done(W0) && done(W1) && done(R)); ++round) {
        strict3mget_pump(s, 1);
        take();
        for (const auto& t : pool) s.run(t);
        pool.clear();
    }
    require(done(W0) && done(W1) && done(R), "W0, W1 and R complete once W0 runs");
    Op& reader = p.rob().at(R);
    strict3mget_reply(s, p, reader);
    require(std::string(reader.reply.data(), reader.reply.size()) ==
                "*2\r\n$2\r\n" + values[(waves - 1) % 2] + "\r\n$-1\r\n",
            "R reads q's last value of ka and kb absent (one instant)");
    Op& second = p.rob().at(R2);
    strict3mget_reply(s, p, second);
    require(std::string(second.reply.data(), second.reply.size()) == "*2\r\n$-1\r\n$-1\r\n",
            "R2 reads both keys absent");
    require(s.retire(p) == 4, "W0, W1, R and R2 retire in program order");
    std::puts("ARMED mkoptfix2-older PASS");
}
static void mkoptfix2_all(const std::string& row) {
    if (row == "mkoptfix2" || row == "mkoptfix2-slow-lane") mkoptfix2_slow_lane();
    if (row == "mkoptfix2" || row == "mkoptfix2-older") mkoptfix2_older();
    if (row != "mkoptfix2" && row != "mkoptfix2-slow-lane" && row != "mkoptfix2-older")
        require(false, "unknown mkoptfix2 row");
}
#else
static void mkoptfix2_all(const std::string&) {
    require(false, "mkoptfix2 rows need the strict build (TOMO_STRICT_BUILD=1)");
}
#endif
