#if TOMO_STRICT_BUILD
// STRICT4FIX: a frame parked by the STRICT4MK key-scoped hold (or a strict reader's older-op
// precondition) waits under atomic backpressure, and script_window_resume re-admits it. Before
// the fix that re-admission also required free cut room on the IO (fewer than 8 unresolved
// snapshot cuts). Under MGET:MSET load every keyed MGET holds a cut from dispatch to retirement,
// and each IO pass visits its active connections in a fixed order: the connections visited
// first re-parse, dispatch their next keyed reader and take every slot freed since the previous
// pass, so a connection later in that order never re-parsed its released frame. This schedule
// drives that interleaving with real parse/dispatch/retire steps on one IO:
//   pass k serve phase: the keyed readers of A and X retire (their cuts are released; X's
//     younger frame is no longer held);
//   pass k+1 admission visits in active order [A, X]: A re-parses and dispatches its next keyed
//     reader, refilling the pool; X finds no cut room.
// The fixed code re-parses X's frame at once (MSET needs no cut; an MGET joins the cut FIFO and
// is admitted before A's next reader). The negative-control TOMO_STRICT4FIX_NC_CUT_GATE (the
// merged code's re-admission) leaves X parked for every pass and fails.
static void strict4fix_feed(Strict3& s, Client& c, const std::vector<std::vector<std::string>>& commands) {
    std::string wire;
    for (const auto& args : commands) {
        wire += "*" + std::to_string(args.size()) + "\r\n";
        for (const auto& arg : args) wire += "$" + std::to_string(arg.size()) + "\r\n" + arg + "\r\n";
    }
    require(c.rpos() == c.rlen() && c.rob().quiesced(), "strict4fix input starts on an idle connection");
    c.reset_rbuf_at_quiescence();
    size_t room = 0;
    require(c.read_space_impl<false>(wire.size(), room, true, 1u << 20, 0) && room >= wire.size(),
            "strict4fix input room");
    std::memcpy(c.rbuf() + c.rlen(), wire.data(), wire.size());
    c.commit_read(wire.size());
    s.parse_pending(c);
}
// The serve phase of a pass: retire the Done prefix (keyed readers release their cut here).
// Unlike Strict3::retire it does not re-admit: in production the admission visit of the next
// pass does that, after the connections ahead of this one in the active order.
static unsigned strict4fix_serve(Strict3& s, Client& c) {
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
// The admission visit flush_ready gives one active connection: re-admission, then re-parse.
static void strict4fix_visit(Strict3& s, Client& c) {
    if (c.atomic_backpressure()) script_window_resume(s.f.server, s.f.io.scatter_pool_, s.f.io_id, c);
    if (c.rpos() < c.rlen() && !c.scatter_barrier() && !c.parse_backpressure()) s.parse_pending(c);
}
static void strict4fix_cut_starvation(bool younger_mget) {
    const char* name = younger_mget ? "strict4fix-mget" : "strict4fix-mset";
    // MKOPT: a lean MGET holds no cut slot, so the cut-holding keyed readers of this schedule are
    // LCS (still a synthetic read-only EXEC with a registered cut), and a younger MGET, needing no
    // cut, progresses in the first pass like MSET.
    const char* reader = "LCS";
    Strict3 s;
    auto& a = s.client();  // ahead of X in the IO's active order
    auto& x = s.client();
    auto& pool = s.f.io.scatter_pool_;
    // Keyed readers of six other connections stay in flight (and keep their cuts) throughout.
    std::array<SnapshotCut, 7> others{};
    for (unsigned i = 0; i < 6; ++i) {
        others[i].snapshot = s.f.server.atomic_snapshot();
        require(pool.register_snapshot(s.f.server, &others[i], s.f.io_id), "other connections' cuts");
    }
    constexpr unsigned kPasses = 8;
    // A pipelines keyed readers; each younger one waits for the previous under A's own hold.
    std::vector<std::vector<std::string>> pipeline;
    for (unsigned i = 0; i < kPasses + 2; ++i) pipeline.push_back({reader, s.keys[1], s.keys[2]});
    strict4fix_feed(s, a, pipeline);
    require(a.rob().dispatch_id() == 1 && a.atomic_backpressure(), "A: one keyed reader in flight, the next held");
    // X: a keyed reader and a younger frame on its keys, held by the key-scoped hold.
    if (younger_mget) strict4fix_feed(s, x, {{reader, s.keys[0], s.keys[1]}, {"MGET", s.keys[0], s.keys[2]}});
    else strict4fix_feed(s, x, {{reader, s.keys[0], s.keys[1]}, {"MSET", s.keys[0], "9", s.keys[1], "9"}});
    require(x.rob().dispatch_id() == 1 && x.rpos() < x.rlen() && x.atomic_backpressure(),
            "X: younger frame held by the key-scoped hold");
    require(!pool.can_register_snapshot(), "the IO's cut pool is full");
    std::printf("ARMED %s younger frame held by the key-scoped hold; cut pool full\n", name);
    std::fflush(stdout);
    strict3mget_pump(s);
    require(a.rob().at(0).state.load() == OpState::Done && x.rob().at(0).state.load() == OpState::Done,
            "both keyed readers complete");
    // Serve phase: both readers retire and release their cuts; X's hold is now resolved.
    require(strict4fix_serve(s, a) == 1 && strict4fix_serve(s, x) == 1, "both keyed readers retire");
    // A connection B, also visited before X, dispatches a keyed reader in the next pass.
    others[6].snapshot = s.f.server.atomic_snapshot();
    require(pool.register_snapshot(s.f.server, &others[6], s.f.io_id), "B's cut");
    unsigned progressed = 0;
    for (unsigned pass = 1; pass <= kPasses && !progressed; ++pass) {
        strict4fix_visit(s, a);
        const bool full = !pool.can_register_snapshot();
        if (pass == 1) {
            require(full && a.rob().dispatch_id() == 2, "A's next keyed reader refilled the pool");
            std::printf("ARMED %s pass 1: cut pool full at X's admission visit\n", name);
            std::fflush(stdout);
        }
        strict4fix_visit(s, x);
        if (x.rob().dispatch_id() > 1) progressed = pass;
        strict3mget_pump(s);
        strict4fix_serve(s, a);
        strict4fix_serve(s, x);
    }
    if (!progressed)
        std::fprintf(stderr, "%s: X still parked after %u passes (backpressure=%d, cut room=%d)\n", name,
                     kPasses, int(x.atomic_backpressure()), int(pool.can_register_snapshot()));
    require(progressed != 0,
            "a frame released by its keyed reader is re-parsed although connections ahead of it "
            "refill the cut pool every pass");
    // MSET needs no cut and neither does a younger lean MGET: either dispatches in the first pass.
    require(progressed == 1u, "X progresses in arrival order");
    std::printf("ARMED %s X re-parsed in pass %u; A dispatched %llu readers\n", name, progressed,
                (unsigned long long)a.rob().dispatch_id());
    std::fflush(stdout);
    for (unsigned round = 0; round < 64 && !x.rob().quiesced(); ++round) {
        strict3mget_pump(s);
        strict4fix_serve(s, x);
    }
    require(x.rob().quiesced() && x.rob().flush_id() == 2 && x.rpos() == x.rlen(),
            "X's younger frame completes and retires");
    for (auto& cut : others) pool.unregister_snapshot(s.f.server, &cut, s.f.io_id);
    // Drain A's remaining pipeline so the fixture destructor finds idle connections.
    for (unsigned round = 0; round < 256 && (a.rpos() < a.rlen() || !a.rob().quiesced()); ++round) {
        strict4fix_visit(s, a);
        strict3mget_pump(s);
        strict4fix_serve(s, a);
    }
    require(a.rpos() == a.rlen() && a.rob().quiesced(), "A's pipeline drains");
    std::printf("ARMED %s PASS\n", name);
}
static void strict4fix_core(const std::string& row) {
    if (row == "strict4fix" || row == "strict4fix-mset") strict4fix_cut_starvation(false);
    if (row == "strict4fix" || row == "strict4fix-mget") strict4fix_cut_starvation(true);
}
#endif
