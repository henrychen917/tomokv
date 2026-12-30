// MKOPTFIX: forced owner schedule of the prototype A deadlock (lean strict MGET, pipelined
// MGET:MSET). Real production owners (Strict3: 8 fused loops, 16 shards, the IO on owner 7);
// every frame is dispatched by the production parser and every task runs through
// ExLoopT::execute, the write gate and the deferred poll, in an order this schedule chooses.
//
// The cycle: a lean reader R = MGET ka kd (ka on shard A, kd on shard D, one
// owner O) fails its two optimistic attempts (another connection writes ka between the waves'
// fragments) and is handed to its claim fallback E, a synthetic read-only EXEC that carries R's
// op id but is dispatched AFTER the younger frames V = MSET vd vg and W = MSET wa wd wf of R's
// connection (they share no key with R, so they pass R's key-overlap hold).
//   1. V installs on D (undecided: its G fragment has not run).
//   2. E_D (E's fragment on D) meets V's undecided record. Unfixed: the dispatch-time
//      own-undecided park (ex_execute.inc) parks it in atomic_deferred_ as if V were older.
//   3. W's fragments wait at the write gate until V is performed; V decides.
//   4. The gate releases W: W_A installs on A (undecided); W_D finds E_D, an older parked
//      fragment of its connection on D (a tagged fragment touches its whole shard), and parks.
//   5. E_A meets W's undecided record on A. Unfixed: parked as well.
//   Unfixed, the deferred poll serves one oldest op per connection: E (R's op id). E_D runs once
//   V decided, E_A re-parks behind W, and W_D (a follower) is never polled. W never decides, E
//   never completes, R never retires: the IOP stall of the quickab runs.
// The fixed build skips that park for the claim fallback only (TOMO_STRICT_LEAN_OWN_PARK): every
// unit completes, R reads one instant (q's last ka, kd absent) and W's and V's values are installed.
// The negative-control TOMO_MKOPTFIX_NC_OWN_PARK (the unfixed park) must fail
// "the claim fallback and a younger MSET of its connection MUST NOT wait for each other".
#if TOMO_STRICT_BUILD
static std::string mkoptfix_key(Server& server, int32_t shard, const std::string& prefix) {
    for (uint32_t i = 0; i < 1000000; i++) {
        std::string name = prefix + std::to_string(i);
        if (server.router().shard_of(FlatStore::hash_key(slice(name))) == shard) return name;
    }
    require(false, "mkoptfix could not synthesize a shard key");
    return {};
}
static void mkoptfix_fallback_order() {
    Strict3 s;
    auto& p = s.client();  // the pipelined connection: R, V, W
    auto& q = s.client();  // another connection: invalidates R's optimistic attempts
    constexpr unsigned O = 1, O2 = 2, O3 = 3;  // never the IO's owner (7)
    const auto& owned = s.f.server.thread(O).shards();
    require(owned.size() >= 2, "owner 1 owns two shards");
    const int32_t A = owned[0]->id(), D = owned[1]->id();
    const int32_t F = s.f.server.thread(O2).shards().front()->id();
    const int32_t G = s.f.server.thread(O3).shards().front()->id();
    auto& server = s.f.server;
    const std::string ka = mkoptfix_key(server, A, "mkf-ka-"), kd = mkoptfix_key(server, D, "mkf-kd-");
    const std::string vd = mkoptfix_key(server, D, "mkf-vd-"), vg = mkoptfix_key(server, G, "mkf-vg-");
    const std::string wa = mkoptfix_key(server, A, "mkf-wa-"), wd = mkoptfix_key(server, D, "mkf-wd-");
    const std::string wf = mkoptfix_key(server, F, "mkf-wf-");
    s.parse(p, {{"MGET", ka, kd}, {"MSET", vd, "v1", vg, "v1"}, {"MSET", wa, "w2", wd, "w2", wf, "w2"}});
    require(p.rob().dispatch_id() == 3, "R, V and W dispatched (V and W pass R's key-overlap hold)");
    constexpr uint64_t R = 0, V = 1, W = 2;
    auto op_done = [&](uint64_t id) { return p.rob().at(id).state.load() == OpState::Done; };
    // Every posted task is taken out of the owners' inboxes; nothing runs unless the schedule
    // runs it (through the owner's production execute).
    std::vector<Task> pool;
    auto take = [&] {
        for (unsigned owner = 0; owner < 8; ++owner)
            s.f.server.thread(owner).drain_tasks_unmasked([&](const Task& t) { pool.push_back(t); });
    };
    auto pick = [&](uint64_t id, int32_t shard, bool tagged) {
        for (auto it = pool.begin(); it != pool.end(); ++it)
            if (it->client == &p && it->op_id == id && it->shard == shard && multi_task_tagged(*it) == tagged) {
                const Task t = *it;
                pool.erase(it);
                return t;
            }
        std::fprintf(stderr, "mkoptfix: no task op=%llu shard=%d tagged=%d\n",
                     static_cast<unsigned long long>(id), shard, int(tagged));
        require(false, "mkoptfix schedule task posted");
        return Task{};
    };
    take();
    // R's optimistic attempts: the first fragment (A) samples ka, q overwrites ka, the last
    // fragment (D) completes the wave and runs round 2 on owner 1, which detects the change.
    std::array<std::string, 2> values{"q1", "q2"};  // post() borrows argument bytes until execution
    auto lane_pending = [&] { return server.multi_retry_lane(s.f.io_id).head.load() != nullptr; };
    unsigned waves = 0;
    for (; waves < order::kLeanAttempts + 2 && !lane_pending(); ++waves) {  // MKOPT3: kLeanAttempts
        const Task ra = pick(R, A, false);
        s.run(ra);
        const auto write = s.post(q, {Slice("SET"), slice(ka), slice(values[waves % 2])});
        s.run(write);
        require(s.done(write) && s.retire(q) == 1, "q's write to ka executed and retired");
        const Task rd = pick(R, D, false);
        s.run(rd);
        strict14_round2_here(s);  // STRICT14 R2IO: round 2 on the coordinator IO
        take();
    }
    require(lane_pending() && waves == order::kLeanAttempts && !op_done(R),
            "kLeanAttempts failed optimistic attempts hand R to its claim fallback");
    std::printf("ARMED mkoptfix R failed %u optimistic attempts; claim fallback queued on the IO lane\n", waves);
    if (server.multi_retry_lane(s.f.io_id).head.load()) multi_retry_lane_note_pending();
    multi_owner_pass_entry(s.f.io);  // the IO dispatches the claim fallback E
    take();
    const Task e_a = pick(R, A, true), e_d = pick(R, D, true);
    const Task v_d = pick(V, D, false), v_g = pick(V, G, false);
    const Task w_a = pick(W, A, false), w_d = pick(W, D, false), w_f = pick(W, F, false);
    require(pool.empty(), "no other task was posted");
    auto& owner = s.f.loops[O];
    // 1. V installs on D and stays undecided.
    s.run(v_d);
    require(!op_done(V) && server.shard(D).store().atomic_has_records(), "V undecided on D");
    // 2. E's fragment on D meets V's undecided record (V is YOUNGER than E's op).
    s.run(e_d);
    const bool e_d_parked = owner.atomic_deferred_.size() == 1;
    std::printf("ARMED witness E_D met younger V undecided on its shard; parked=%d\n", int(e_d_parked));
    // 3. W waits at the write gate for V (its predecessor); V decides on owner 3.
    s.run(w_a);
    s.run(w_d);
    require(!op_done(W) && owner.strict_has_gated(), "W's fragments deferred at the write gate behind V");
    s.run(v_g);
    s.f.loops[O3].flush_xshard_commits();
    require(op_done(V), "V decided and Done");
    // 4. The gate releases W on owner 1: W_A installs on A; W_D meets E_D if E_D is parked.
    owner.strict_service_held();
    require(!owner.strict_has_gated(), "the write gate released both W fragments");
    // 5. E's fragment on A meets W's undecided record on A (W is YOUNGER than E's op).
    s.run(e_a);
    unsigned parked_e = 0, parked_w = 0;
    for (auto it = owner.atomic_deferred_.begin(); it != owner.atomic_deferred_.end(); ++it) {
        if (it->client != &p) continue;
        if (it->op_id == R) ++parked_e;
        if (it->op_id == W) ++parked_w;
    }
    std::printf("ARMED witness owner 1 atomic_deferred_: %u fragment(s) of E, %u of W\n", parked_e, parked_w);
    std::fflush(stdout);  // a failing witness _Exits: keep its ARMED lines
    s.run(w_f);
    for (unsigned round = 0; round < 256 && !(op_done(R) && op_done(W)); ++round) strict3mget_pump(s, 1);
    if (!(op_done(R) && op_done(W)))
        std::fprintf(stderr,
                     "mkoptfix: after 256 pump rounds R done=%d W done=%d; owner 1 atomic_deferred_=%zu "
                     "(E fragments %u, W fragments %u at step 5)\n",
                     int(op_done(R)), int(op_done(W)), owner.atomic_deferred_.size(), parked_e, parked_w);
    require(op_done(R) && op_done(W),
            "the claim fallback and a younger MSET of its connection MUST NOT wait for each other");
    require(!e_d_parked && parked_e == 0 && parked_w == 0,
            "the claim fallback MUST NOT park behind a younger unit's undecided record");
    std::puts("ARMED mkoptfix the claim fallback ran past its connection's younger undecided MSETs");
    // One instant: E read both keys under its read claims after q's last write.
    Op& reader = p.rob().at(R);
    strict3mget_reply(s, p, reader);
    const std::string reply(reader.reply.data(), reader.reply.size());
    require(reply == "*2\r\n$2\r\n" + values[(waves - 1) % 2] + "\r\n$-1\r\n",
            "R reads q's last value of ka and kd absent (one instant)");
    require(s.retire(p) == 3, "R, V and W retire in program order");
    auto& check = s.client();
    for (const auto& [key, value] : std::initializer_list<std::pair<std::string, const char*>>{
             {vd, "v1"}, {vg, "v1"}, {wa, "w2"}, {wd, "w2"}, {wf, "w2"}})
        require(command(s.f, check, {Slice("GET"), slice(key)}) ==
                    "$2\r\n" + std::string(value) + "\r\n",
                "V and W installed every key");
    std::puts("ARMED mkoptfix PASS");
}
static void mkoptfix_all(const std::string& row) {
    if (row == "mkoptfix" || row == "mkoptfix-fallback-order") mkoptfix_fallback_order();
    else require(false, "unknown mkoptfix row");
}
#else
static void mkoptfix_all(const std::string&) {
    require(false, "mkoptfix rows need the strict build (TOMO_STRICT_BUILD=1)");
}
#endif
