// STRICT14R2: forced owner schedules for the two strict14 changes of the lean strict MGET (R2IO:
// round 2 on the coordinator IO; LEANWIN: the admission-only per-IO window), unconditional in the
// strict engine since rel21 (the TOMO_STRICT14_R2IO / TOMO_STRICT14_LEANWIN switches were removed;
// every strict fixture runs every row). Real production owners (Strict3: 8 fused loops, 16
// shards, the IO on owner 7); every frame is dispatched by the production parser and every task
// runs through ExLoopT::execute, in an order this schedule chooses; the IO's retry-lane pass is the
// production multi_owner_pass_entry.
//
// strict14-r2io (R2IO): R = MGET ka kb, ka on owner 1, kb on owner 2 (neither is the
// IO). R's kb fragment samples kb (absent); the IO's retry-lane pass runs; q writes kb then ka
// (program order: whoever reads ka new must read kb new); R's ka fragment samples ka = w and is
// the LAST completion. The owner hands round 2 to the IO; the IO's check sees kb's bump and
// queues the claim fallback, which reads both new values. Then a second reader is driven through
// kLeanAttempts failed attempts (each round 2 on the IO) to its claim fallback, which the IO
// dispatches; and a third reader meets an undecided version of a key of another connection's
// MSET (owner validation wave posted by the IO). Every reply is one instant.
// The negative-control TOMO_STRICT14_NC_R2IO_EARLY requests the IO's check at the second-to-last
// completion (before the last completion is acquired): it accepts kb absent, the last completer
// releases the reply with no check, and R reads ka new with kb old. It must fail
// "the lean MGET MUST read one instant: its round 2 MUST run after the last completion is acquired".
//
// strict14-leanwin (LEANWIN): eight lean readers on eight connections take the IO's
// eight window slots; each is driven through kLeanAttempts failed attempts to its claim fallback,
// so every slot of the IO is held by a fallback reader whose synthetic EXEC needs a read cut. With
// the slot inherited by the fallback every reader completes; the negative-control
// TOMO_STRICT14_NC_LEANWIN_NO_INHERIT (the fallback needs a second slot) must fail
// "a window full of fallback readers MUST NOT deadlock on window slots".
// WIN19: the window's readers are WIDE (order::kLeanWindowMinKeys keys, at least 2: one on shard A,
// the rest on shard B, so each still has one fragment per shard); strict14-leanwin-narrow (below)
// covers a NARROW reader (fewer keys) that bypasses the window.
#if TOMO_STRICT_BUILD
static std::string strict14_key(Server& server, int32_t shard, const std::string& prefix) {
    for (uint32_t i = 0; i < 1000000; i++) {
        std::string name = prefix + std::to_string(i);
        if (server.router().shard_of(FlatStore::hash_key(slice(name))) == shard) return name;
    }
    require(false, "strict14 could not synthesize a shard key");
    return {};
}
// The schedule's task pool: every posted task is taken out of the owners' inboxes; nothing runs
// unless the schedule runs it (through the owner's production execute).
struct Strict14Pool {
    Strict3& s;
    std::vector<Task> tasks;
    void take() {
        for (unsigned owner = 0; owner < 8; ++owner)
            s.f.server.thread(owner).drain_tasks_unmasked([&](const Task& t) { tasks.push_back(t); });
    }
    bool has(Client& c, uint64_t id, int32_t shard) const {
        for (const Task& t : tasks)
            if (t.client == &c && t.op_id == id && t.shard == shard) return true;
        return false;
    }
    Task pick(Client& c, uint64_t id, int32_t shard) {
        for (auto it = tasks.begin(); it != tasks.end(); ++it)
            if (it->client == &c && it->op_id == id && it->shard == shard) {
                const Task t = *it;
                tasks.erase(it);
                return t;
            }
        std::fprintf(stderr, "strict14: no task op=%llu shard=%d\n", static_cast<unsigned long long>(id), shard);
        require(false, "strict14 schedule task posted");
        return Task{};
    }
    // Runs every pooled task of connection c (any order the pool holds).
    unsigned run_all(Client& c) {
        unsigned n = 0;
        for (size_t i = 0; i < tasks.size();) {
            if (tasks[i].client != &c) { ++i; continue; }
            const Task t = tasks[i];
            tasks.erase(tasks.begin() + static_cast<long>(i));
            s.run(t);
            ++n;
        }
        return n;
    }
};
// The IO's retry-lane pass (production multi_owner_pass_entry; the fixture shares one host thread,
// so the lane's doorbell is rung here as the IO's startup binding would).
static void strict14_io_pass(Strict3& s) {
    if (s.f.server.multi_retry_lane(s.f.io_id).head.load()) multi_retry_lane_note_pending();
    multi_owner_pass_entry(s.f.io);
}
static void strict14_put(Strict3& s, Client& q, const std::string& key, const std::string& value) {
    const auto write = s.post(q, {Slice("SET"), slice(key), slice(value)});
    s.run(write);
    require(s.done(write) && s.retire(q) == 1, "strict14: q's write executed and retired");
}
static std::string strict14_reply(Strict3& s, Client& c, uint64_t id) {
    Op& op = c.rob().at(id);
    strict3mget_reply(s, c, op);
    return std::string(op.reply.data(), op.reply.size());
}
static std::string strict14_bulk(const std::string& v) {
    return "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
}
#endif

#if TOMO_STRICT_BUILD
// WIN19: a wide reader has kStrict14Wide keys (the window's threshold, at least 2): key 0 on shard a,
// keys 1.. on shard b. Its reply when key 0 holds v and the others are absent: strict14_wide_reply.
static constexpr uint32_t kStrict14Wide = order::kLeanWindowMinKeys < 2 ? 2 : order::kLeanWindowMinKeys;
static std::vector<std::string> strict14_wide_keys(Server& server, int32_t a, int32_t b, const std::string& prefix) {
    std::vector<std::string> keys{strict14_key(server, a, prefix + "a-")};
    for (uint32_t j = 1; j < kStrict14Wide; ++j)
        keys.push_back(strict14_key(server, b, prefix + "b" + std::to_string(j) + "-"));
    return keys;
}
static std::string strict14_wide_reply(const std::string& v) {
    std::string reply = "*" + std::to_string(kStrict14Wide) + "\r\n" + strict14_bulk(v);
    for (uint32_t j = 1; j < kStrict14Wide; ++j) reply += "$-1\r\n";
    return reply;
}
// MGET of a runtime key list through the production parser (Strict3::parse takes literal lists).
static void strict14_parse_mget(Strict3& s, Client& c, const std::vector<std::string>& keys) {
    std::string wire = "*" + std::to_string(keys.size() + 1) + "\r\n$4\r\nMGET\r\n";
    for (const auto& key : keys) wire += "$" + std::to_string(key.size()) + "\r\n" + key + "\r\n";
    require(c.rpos() == c.rlen(), "strict14 input follows parsed prefix");
    if (c.rob().quiesced()) c.reset_rbuf_at_quiescence();
    size_t room = 0;
    require(c.read_space_impl<false>(wire.size(), room, true, 1u << 20, 0) && room >= wire.size(), "strict14 input room");
    std::memcpy(c.rbuf() + c.rlen(), wire.data(), wire.size());
    c.commit_read(wire.size());
    s.parse_pending(c);
}
#endif

#if TOMO_STRICT_BUILD
// Matched negative control for the strict 9:1 depth-one cell. No overlapping
// frames, pending handoff or full executor batch in this schedule.
static void strict14_depth_one() {
    Strict3 s(true, false);
    auto& server = s.f.server;
    auto& c = s.client();
    std::string k[8], expected = "*8\r\n";
    for (unsigned i = 0; i < 8; ++i) {
        const auto sid = server.thread(i).shards().front()->id();
        k[i] = strict14_key(server, sid, "p1-" + std::to_string(i) + "-");
        expected += strict14_bulk("v");
    }
    for (unsigned i = 0; i < 10; ++i) {
        const auto id = c.rob().dispatch_id();
        if (!i) s.parse(c, {{"MSET", k[0], "v", k[1], "v", k[2], "v", k[3], "v",
                             k[4], "v", k[5], "v", k[6], "v", k[7], "v"}});
        else s.parse(c, {{"MGET", k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7]}});
        require(!c.capacity_wait() && c.rpos() == c.rlen() && c.rob().dispatch_id() == id + 1,
                "strict depth-one consumes the whole frame immediately");
        Strict14Pool pool{s, {}};
        pool.take();
        require(pool.run_all(c) == 8, "one fragment per owner");
        // The schedule just consumed each sole fragment. Progress the
        // strict decision and validation without idle wall-clock probes.
        for (unsigned pass = 0; pass < 4; ++pass) {
            for (unsigned t = 0; t < 8; ++t) {
                s.f.loops[t].flush_xshard_commits();
                server.ord_poll(t);
            }
            strict14_io_pass(s);
        }
        require(c.rob().at(id).state.load() == OpState::Done, "depth-one frame complete");
        const auto& op = c.rob().at(id);
        auto reply = strict14_reply(s, c, id);
        if (op.direct_len) reply.insert(0, op.direct, op.direct_len);
        if (op.reply_code_) {
            char bytes[32];
            reply.append(bytes, format_reply_code(bytes, op.reply_code_, op.reply_ival_));
        }
        require(reply == (i ? expected : "+OK\r\n"), "exact depth-one reply");
        require(s.retire(c) == 1 && c.rob().quiesced(), "retire before next frame");
    }
    for (unsigned i = 0; i < 8; ++i)
        require(!server.fused_drain_budget(i).hits, "depth-one schedule has no continuation");
    require(server.lb_stage() == LbStage::Idle && !server.lb_bucket_moves() &&
            !server.lb_policy_->stall.shard_timeouts && !server.atomic_window_stalls(), "no LB or admission intervention in depth-one control");
}

// The last gather can finish just after the IO's retry-lane pass. Its
// validation can still publish a claim wave to an otherwise empty owner.
static void strict14_lb(bool local) {
    Strict3 s(true, local);
    auto& f = s.f;
    auto& server = f.server;
    auto& reader = s.client();
    auto& writer = s.client();
    f.io.self_->add_client(&reader);
    f.io.self_->add_client(&writer);
    constexpr unsigned x = 1, y = 2;
    const int32_t a = server.thread(x).shards().front()->id();
    const int32_t b = server.thread(y).shards().front()->id();
    std::string keys[8];
    for (unsigned i = 0; i < 8; ++i)
        keys[i] = strict14_key(server, i % 2 ? b : a, "lb-" + std::to_string(i) + "-");
    s.parse(reader, {{"MGET", keys[0], keys[1], keys[2], keys[3], keys[4], keys[5], keys[6], keys[7]}});
    auto& op = reader.rob().at(0);
    Strict14Pool pool{s, {}};
    std::string value;
    for (unsigned wave = 0; wave < order::kLeanAttempts; ++wave) {
        pool.take();
        s.run(pool.pick(reader, 0, a));
        value = std::to_string(wave);
        s.parse(writer, {{"MSET", keys[0], value, keys[1], value, keys[2], value, keys[3], value,
                          keys[4], value, keys[5], value, keys[6], value, keys[7], value}});
        pool.take();
        require(pool.run_all(writer) == 2, "MSET touches both hot shards");
        for (unsigned n = 0; n < 8; ++n) s.pump(1);
        require(s.retire(writer) == 1, "one writer retires between reader samples");
        strict14_io_pass(s);
        s.run(pool.pick(reader, 0, b));
        require(server.multi_retry_lane(f.io_id).head.load() && pool.tasks.empty() &&
                op.state.load() != OpState::Done, "unvalidated reader is the only remaining producer");
        if (wave + 1 < order::kLeanAttempts) strict14_io_pass(s);
    }
    require(!server.atomic_inflight() && !server.atomic_apply_inflight() &&
            !f.io.scatter_pool_.lean_slots_held() && f.loops[x].owner_quiesced(),
            "narrow reader invisible to credit, apply and slot counts");
    server.lb_epoch_.store(1);
    server.lb_coordinator_ = f.io_id;
    server.lb_shard_moves_ = {{uint32_t(a), x, y, 1, 0}};
    server.lb_deadline_ns_.store(now_ns() + LbAutotune::kMoveTimeoutNs);
    server.lb_start_shard_drain();
    for (uint32_t id : server.placement().ifid_threads())
        if (id != f.io_id) server.lb_ack(id);
    f.io.lb_control_pass();
    f.loops[x].lb_control_pass();
    const bool frozen = server.lb_stage() == LbStage::ExDrain && server.lb_acked(x);
    strict14_io_pass(s);
    strict14_io_pass(s);
    require(op.has_multi_state() && server.atomic_apply_inflight() &&
            !server.thread(x).ex_inbound_quiesced(), "real claim fallback posted to source");
    unsigned turns = 0;
    for (; turns < 64 && server.lb_stage() != LbStage::Idle; ++turns) {
        f.io.lb_pass_begin();
        for (unsigned id = 0; id < 8; ++id) f.loops[id].fused_baseline_pass();
        strict14_io_pass(s);
        f.io.lb_control_pass();
    }
    if (server.lb_stage() != LbStage::Idle) {
        require(frozen && !server.thread(x).ex_inbound_quiesced() && server.atomic_apply_inflight() &&
                !server.lb_all_ex_acked(), "source frozen with a queued claim and peers waiting for apply");
        server.lb_deadline_ns_.store(now_ns() - 1);  // advance to the timeout without sleeping
        f.io.lb_control_pass();
    }
    std::printf("strict14-lb local=%d frozen=%d turns=%u moves=%llu timeouts=%llu\n", local, frozen, turns,
                (unsigned long long)server.lb_bucket_moves(),
                (unsigned long long)server.lb_policy_->stall.shard_timeouts.load());
    std::fflush(stdout);
    require(!frozen && server.lb_bucket_moves() == 1 && !server.lb_policy_->stall.shard_timeouts &&
            server.worker_of_shard(a) == y && !server.atomic_apply_inflight() &&
            op.state.load() == OpState::Done, "complete both drains without the timeout");
    std::string reply = "*8\r\n";
    for (unsigned i = 0; i < 8; ++i) reply += strict14_bulk(value);
    require(strict14_reply(s, reader, 0) == reply && s.retire(reader) == 1, "one untorn reply after transfer");
    f.io.self_->remove_client(&reader);
    f.io.self_->remove_client(&writer);
}

static void strict14_r2io() {
    Strict3 s;
    auto& server = s.f.server;
    auto& p = s.client();  // the reader's connection
    auto& q = s.client();  // the writer
    constexpr unsigned X = 1, Y = 2, Z = 3;  // owners; never the IO (7)
    require(s.f.io_id == 7, "the fixture's IO is owner 7");
    const int32_t A = server.thread(X).shards().front()->id();
    const int32_t B = server.thread(Y).shards().front()->id();
    const int32_t C = server.thread(Z).shards().front()->id();
    const std::string ka = strict14_key(server, A, "s14-a-"), kb = strict14_key(server, B, "s14-b-");
    Strict14Pool pool{s, {}};
    auto lane_node = [&] { return server.multi_retry_lane(s.f.io_id).head.load(); };
    // ---- (a) the check after the last completion; the claim fallback queued by the IO ----
    s.parse(p, {{"MGET", ka, kb}});
    require(p.rob().dispatch_id() == 1, "R dispatched (lean)");
    constexpr uint64_t R = 0;
    auto r_done = [&] { return p.rob().at(R).state.load() == OpState::Done; };
    pool.take();
    const uint64_t io_checks0 = order::test_strict14_round2_io.load();
    s.run(pool.pick(p, R, B));  // R samples kb (absent): NOT the last completion
    require(!r_done(), "R is not complete after its first fragment");
    strict14_io_pass(s);  // fixed: nothing is queued (round 2 waits for the last completion)
    std::printf("ARMED strict14-r2io first completion: IO checks so far %llu\n",
                static_cast<unsigned long long>(order::test_strict14_round2_io.load() - io_checks0));
    strict14_put(s, q, kb, "w1");  // q: kb then ka (program order)
    strict14_put(s, q, ka, "w1");
    s.run(pool.pick(p, R, A));  // R samples ka = w1: the LAST completion
    const bool handed = lane_node() != nullptr;
    std::printf("ARMED strict14-r2io last completion on owner %u: round 2 handed to the IO=%d done=%d\n",
                X, int(handed), int(r_done()));
    for (unsigned round = 0; round < 256 && !r_done(); ++round) strict3mget_pump(s, 1);
    require(r_done(), "R completes");
    const std::string reply = strict14_reply(s, p, R);
    std::printf("ARMED strict14-r2io reply %s\n", reply == "*2\r\n$2\r\nw1\r\n$2\r\nw1\r\n" ? "ka=w1 kb=w1"
                : reply == "*2\r\n$2\r\nw1\r\n$-1\r\n" ? "ka=w1 kb=nil" : "other");
    std::fflush(stdout);
    require(reply == "*2\r\n$2\r\nw1\r\n$2\r\nw1\r\n",
            "the lean MGET MUST read one instant: its round 2 MUST run after the last completion is acquired");
    const uint64_t io_checks = order::test_strict14_round2_io.load() - io_checks0;
    require(handed && io_checks == 1,
            "round 2 ran on the coordinator IO: one failed check, then the claim fallback");
    require(s.retire(p) == 1, "R retires");
    std::puts("ARMED strict14-r2io check-after-last-completion fallback-after-one-check");
    // ---- (b) kLeanAttempts failed checks on the IO, then the claim fallback dispatched by the IO ----
    s.parse(p, {{"MGET", ka, kb}});
    const uint64_t R2 = 1;
    auto r2_done = [&] { return p.rob().at(R2).state.load() == OpState::Done; };
    const uint64_t io_checks1 = order::test_strict14_round2_io.load();
    std::array<std::string, 2> values{"x1", "x2"};
    unsigned waves = 0;
    for (; waves < order::kLeanAttempts + 2 && !r2_done(); ++waves) {
        pool.take();
        if (!pool.has(p, R2, A)) break;  // no further optimistic wave: the fallback was queued
        s.run(pool.pick(p, R2, A));
        strict14_put(s, q, ka, values[waves % 2]);  // ka changes after its sample
        s.run(pool.pick(p, R2, B));  // the last completion: round 2 handed to the IO
        require(lane_node() != nullptr && !r2_done(), "every wave's round 2 is handed to the IO");
        strict14_io_pass(s);  // the IO's check fails: a retry wave, or (last attempt) the fallback
    }
    const uint64_t failed_checks = order::test_strict14_round2_io.load() - io_checks1;
    std::printf("ARMED strict14-r2io fallback: %u waves, %llu IO checks\n", waves,
                static_cast<unsigned long long>(failed_checks));
    require(waves == order::kLeanAttempts && failed_checks == order::kLeanAttempts && !r2_done(),
            "kLeanAttempts failed checks on the IO MUST hand the reader to its claim fallback");
    for (unsigned round = 0; round < 256 && !r2_done(); ++round) strict3mget_pump(s, 1);
    require(r2_done(), "the claim fallback queued by the IO's round 2 completes");
    const std::string fallback_value = values[(order::kLeanAttempts - 1) % 2];
    const std::string reply2 = strict14_reply(s, p, R2);
    require(reply2 == "*2\r\n" + strict14_bulk(fallback_value) + strict14_bulk("w1"),
            "the claim fallback reads one instant (ka's last value, kb = w1)");
    require(s.retire(p) == 1, "R2 retires");
    std::puts("ARMED strict14-r2io fallback-from-IO");
    // ---- (c) an owner validation wave posted by the IO ----
    // W = MSET ka y kc y (another connection): its fragment on A installs an undecided version of ka;
    // R3 samples ka (undecided version: its group needs the owner validation) and kb.
    auto& w = s.client();
    const std::string kc = strict14_key(server, C, "s14-c-");
    s.parse(w, {{"MSET", ka, "y", kc, "y"}});
    require(w.rob().dispatch_id() == 1, "W dispatched");
    pool.take();
    s.run(pool.pick(w, 0, A));  // W's candidate for ka: installed, undecided
    require(w.rob().at(0).state.load() != OpState::Done, "W undecided ARMED");
    s.parse(p, {{"MGET", ka, kb}});
    const uint64_t R3 = 2;
    auto r3_done = [&] { return p.rob().at(R3).state.load() == OpState::Done; };
    pool.take();
    const uint64_t io_checks2 = order::test_strict14_round2_io.load();
    s.run(pool.pick(p, R3, A));
    s.run(pool.pick(p, R3, B));  // last completion: handed to the IO
    strict14_io_pass(s);  // the IO's round 2: kb checked remotely, ka's group gets the owner wave
    pool.take();
    const bool validation_posted = pool.has(p, R3, A) && !pool.has(p, R3, B);
    std::printf("ARMED strict14-r2io owner validation wave posted by the IO: %d\n", int(validation_posted));
    require(validation_posted, "the IO posts the owner validation wave for the versioned group only");
    s.run(pool.pick(p, R3, A));  // the validation fragment (the last completion of wave 1)
    const bool validation_handed = lane_node() != nullptr;
    std::printf("ARMED strict14-r2io validation wave's last completion handed to the IO=%d\n",
                int(validation_handed));
    require(validation_handed, "the validation wave's round 2 is handed to the IO too");
    for (unsigned round = 0; round < 64 && !r3_done(); ++round) {
        strict14_io_pass(s);
        pool.take();
        pool.run_all(p);
        // A failed validation retries; a claim fallback would wait for W's decision: let W decide.
        if (round == 8) {
            pool.run_all(w);
            strict3mget_pump(s, 1);
        }
    }
    require(r3_done(), "R3 completes after its owner validation wave");
    require(order::test_strict14_round2_io.load() - io_checks2 >= 2,
            "both of R3's round 2 runs (gather wave, validation wave) ran on the IO");
    const std::string reply3 = strict14_reply(s, p, R3);
    std::printf("ARMED strict14-r2io owner-validation reply ka=%s\n",
                reply3 == "*2\r\n" + strict14_bulk(fallback_value) + strict14_bulk("w1") ? "old" : "other");
    require(reply3 == "*2\r\n" + strict14_bulk(fallback_value) + strict14_bulk("w1") ||
                reply3 == "*2\r\n" + strict14_bulk("y") + strict14_bulk("w1"),
            "R3 reads one instant (W writes ka and kc, never kb)");
    require(s.retire(p) == 1, "R3 retires");
    pool.run_all(w);  // W's fragment on C (if still pooled): W decides
    for (unsigned round = 0; round < 64 && w.rob().at(0).state.load() != OpState::Done; ++round)
        strict3mget_pump(s, 1);
    require(w.rob().at(0).state.load() == OpState::Done && s.retire(w) == 1, "W completes");
    std::puts("ARMED strict14-r2io owner-validation-from-IO");
    std::puts("ARMED strict14-r2io PASS");
}
#endif

#if TOMO_STRICT_BUILD
static void strict14_leanwin() {
    Strict3 s;
    auto& server = s.f.server;
    auto& window = s.f.io.scatter_pool_;
    constexpr unsigned X = 1, Y = 2, N = 8;  // owners (never the IO), readers = the window's size
    const int32_t A = server.thread(X).shards().front()->id();
    const int32_t B = server.thread(Y).shards().front()->id();
    auto& q = s.client();
    std::vector<Client*> readers;
    std::vector<std::vector<std::string>> keys;  // WIN19: wide readers (kStrict14Wide keys)
    std::vector<std::string> ka;
    for (unsigned i = 0; i < N; ++i) {
        readers.push_back(&s.client());
        keys.push_back(strict14_wide_keys(server, A, B, "s14w-" + std::to_string(i) + "-"));
        ka.push_back(keys.back()[0]);
    }
    require(window.lean_slots_held() == 0 && window.unresolved_cuts() == 0, "the IO's window is empty");
    for (unsigned i = 0; i < N; ++i) {
        strict14_parse_mget(s, *readers[i], keys[i]);
        require(readers[i]->rob().dispatch_id() == 1, "reader dispatched (lean)");
    }
    std::printf("ARMED strict14-leanwin %u lean readers of %u keys hold %u slots, cuts %u, room %d\n", N,
                kStrict14Wide, window.lean_slots_held(), window.unresolved_cuts(), int(window.can_register_snapshot()));
    require(window.lean_slots_held() == N && window.unresolved_cuts() == 0 && !window.can_register_snapshot(),
            "eight lean readers hold the IO's eight window slots and register no cut");
    auto done = [&](unsigned i) { return readers[i]->rob().at(0).state.load() == OpState::Done; };
    Strict14Pool pool{s, {}};
    std::vector<std::string> last(N);
    // Every reader fails kLeanAttempts optimistic attempts: its ka fragment samples ka, q overwrites
    // ka, its kb fragment completes the wave and round 2 (on the owner, or on the IO with R2IO)
    // detects the change.
    for (unsigned attempt = 0; attempt < order::kLeanAttempts; ++attempt) {
        pool.take();
        for (unsigned i = 0; i < N; ++i) {
            s.run(pool.pick(*readers[i], 0, A));
            last[i] = "v" + std::to_string(i) + "-" + std::to_string(attempt);
            strict14_put(s, q, ka[i], last[i]);
            s.run(pool.pick(*readers[i], 0, B));
        }
        // R2IO: the eight round 2 runs (retry waves, or on the last attempt the fallback hand-off,
        // whose node this pass queues for the next one).
        strict14_io_pass(s);
    }
    pool.take();
    require(pool.tasks.empty(), "no optimistic wave remains: every reader was handed to its fallback");
    unsigned pending = 0;
    for (unsigned i = 0; i < N; ++i) pending += !done(i);
    std::printf("ARMED strict14-leanwin %u readers in claim fallback hold %u slots, room %d\n", pending,
                window.lean_slots_held(), int(window.can_register_snapshot()));
    std::fflush(stdout);
    require(pending == N && window.lean_slots_held() == N,
            "every slot of the IO is held by a reader waiting for its claim fallback ARMED");
    unsigned rounds = 0;
    auto all_done = [&] {
        for (unsigned i = 0; i < N; ++i)
            if (!done(i)) return false;
        return true;
    };
    for (; rounds < 512 && !all_done(); ++rounds) strict3mget_pump(s, 1);
    unsigned completed = 0;
    for (unsigned i = 0; i < N; ++i) completed += done(i);
    std::printf("ARMED strict14-leanwin after %u pump rounds %u of %u fallback readers completed; slots %u cuts %u\n",
                rounds, completed, N, window.lean_slots_held(), window.unresolved_cuts());
    std::fflush(stdout);
    require(all_done(), "a window full of fallback readers MUST NOT deadlock on window slots");
    for (unsigned i = 0; i < N; ++i) {
        const std::string reply = strict14_reply(s, *readers[i], 0);
        require(reply == strict14_wide_reply(last[i]),
                "each fallback reader reads one instant (ka's last value, its shard-B keys absent)");
        require(s.retire(*readers[i]) == 1, "the fallback reader retires");
    }
    require(window.lean_slots_held() == 0 && window.unresolved_cuts() == 0,
            "every slot and every inherited cut is returned");
    std::puts("ARMED strict14-leanwin PASS");
}

// strict14-leanwin-fifo: refused lean frames are admitted oldest first. An admitted MSET W (another connection,
// its fragments held) keeps atomic work active, so the window test applies (as for the default engine's cut
// readers). Eight lean readers fill the IO's window; R9 then R10 (two more connections) are refused, their frames
// unconsumed, and join the per-IO cut FIFO in that order. One reader completes (one slot frees): R10 re-parsed
// first MUST stay refused (R9 is the FIFO head); R9 is admitted; the next freed slot admits R10.
static void strict14_leanwin_fifo() {
    Strict3 s;
    auto& server = s.f.server;
    auto& window = s.f.io.scatter_pool_;
    constexpr unsigned N = 8;
    const int32_t A = server.thread(1).shards().front()->id();
    const int32_t B = server.thread(2).shards().front()->id();
    const int32_t C = server.thread(3).shards().front()->id();
    const int32_t D = server.thread(4).shards().front()->id();
    auto key = [&](int32_t shard, const std::string& p) { return strict14_key(server, shard, p); };
    Strict14Pool pool{s, {}};
    auto& w = s.client();
    s.parse(w, {{"MSET", key(C, "s14f-wc-"), "y", key(D, "s14f-wd-"), "y"}});
    pool.take();  // W's two fragments stay in the pool: W is admitted and undecided
    require(w.rob().dispatch_id() == 1 && server.atomic_work_active(), "an admitted MSET keeps atomic work active");
    std::vector<Client*> readers;
    for (unsigned i = 0; i < N + 2; ++i) readers.push_back(&s.client());
    auto mget = [&](unsigned i) {  // WIN19: wide readers (kStrict14Wide keys)
        strict14_parse_mget(s, *readers[i], strict14_wide_keys(server, A, B, "s14f-" + std::to_string(i) + "-"));
    };
    for (unsigned i = 0; i < N; ++i) {
        mget(i);
        require(readers[i]->rob().dispatch_id() == 1, "reader admitted");
    }
    require(window.lean_slots_held() == N && !window.can_register_snapshot(), "eight lean readers fill the window");
    Client& r9 = *readers[N];
    Client& r10 = *readers[N + 1];
    mget(N);
    mget(N + 1);
    const bool queued = server.multi_retry_lane(s.f.io_id).cut_waiting;
    std::printf("ARMED strict14-leanwin-fifo R9 refused=%d R10 refused=%d cut FIFO waiting=%d\n",
                int(r9.rob().dispatch_id() == 0 && r9.atomic_backpressure()),
                int(r10.rob().dispatch_id() == 0 && r10.atomic_backpressure()), int(queued));
    require(r9.rob().dispatch_id() == 0 && r10.rob().dispatch_id() == 0 && r9.atomic_backpressure() &&
                r10.atomic_backpressure() && queued,
            "a full window refuses R9 and R10; their frames wait unconsumed in the cut FIFO");
    pool.take();
    auto complete = [&](unsigned i) {
        auto done = [&] { return readers[i]->rob().at(0).state.load() == OpState::Done; };
        for (unsigned round = 0; round < 16 && !done(); ++round) {
            pool.run_all(*readers[i]);
            strict14_round2_here(s);
            pool.take();
        }
        require(done(), "the reader completes");
        strict14_reply(s, *readers[i], 0);
        require(s.retire(*readers[i]) == 1, "the reader retires");
    };
    complete(0);
    require(window.lean_slots_held() == N - 1 && window.can_register_snapshot(), "one slot is free");
    // R10 is re-parsed first (its backpressure cleared by hand, as if visited first): the FIFO refuses it.
    r10.set_atomic_backpressure(false);
    s.parse_pending(r10);
    const bool r10_held = r10.rob().dispatch_id() == 0 && r10.atomic_backpressure();
    // R9 resumes as the IO's visit would (script_window_resume, then the re-parse).
    script_window_resume(server, window, s.f.io_id, r9);
    const bool r9_resumed = !r9.atomic_backpressure();
    if (r9_resumed) s.parse_pending(r9);
    std::printf("ARMED strict14-leanwin-fifo one slot free: R10 (younger) held=%d, R9 (older) resumed=%d admitted=%d\n",
                int(r10_held), int(r9_resumed), int(r9.rob().dispatch_id() == 1));
    require(r10_held, "a younger refused frame MUST NOT take a freed slot ahead of an older one");
    require(r9_resumed && r9.rob().dispatch_id() == 1, "the oldest refused frame is admitted when a slot frees");
    pool.take();
    complete(1);
    script_window_resume(server, window, s.f.io_id, r10);
    if (!r10.atomic_backpressure()) s.parse_pending(r10);
    require(r10.rob().dispatch_id() == 1, "the next freed slot admits R10");
    std::puts("ARMED strict14-leanwin-fifo R10 admitted at the next freed slot");
    pool.take();
    for (unsigned i = 2; i < N + 2; ++i) complete(i);
    pool.run_all(w);
    for (unsigned round = 0; round < 64 && w.rob().at(0).state.load() != OpState::Done; ++round) strict3mget_pump(s, 1);
    require(w.rob().at(0).state.load() == OpState::Done && s.retire(w) == 1, "W completes");
    require(window.lean_slots_held() == 0, "every slot is returned");
    std::puts("ARMED strict14-leanwin-fifo PASS");
}

// strict14-leanwin-narrow (WIN19; needs kLeanWindowMinKeys >= 3, so that a two-shard reader can be narrow): a lean
// reader with fewer keys than order::kLeanWindowMinKeys bypasses the admission window. An admitted MSET W keeps atomic
// work active (the window test applies); eight wide readers fill the IO's window and a ninth (R9) is refused into the
// cut FIFO. The narrow reader N = MGET na nb (another connection) MUST be admitted at once, holding no slot and no cut,
// although the window is full and the FIFO waits. N is driven through kLeanAttempts failed attempts to its claim
// fallback: N holds no slot, so its fallback inherits none and MUST pass the window test: with the window full, IO
// passes leave it waiting (nothing registered, the window never above eight). One wide reader completes (one slot
// frees): the next IO pass dispatches N's fallback, which registers its cut in the freed place and reads one instant.
// Every other reader (R9 included) then completes; every slot and cut is returned.
// Negative-controls: TOMO_STRICT14_NC_LEANWIN_NO_BYPASS (every lean reader takes a slot) must fail
// "a lean reader narrower than kLeanWindowMinKeys MUST bypass the admission window";
// TOMO_STRICT14_NC_LEANWIN_BYPASS_INHERIT (the bypassing reader's fallback skips the window test) must fail
// "a bypassing reader's claim fallback MUST pass the window test (it holds no slot to inherit)".
static void strict14_leanwin_narrow() {
    if constexpr (order::kLeanWindowMinKeys < 3) {
        std::fprintf(stderr, "strict14-leanwin-narrow needs kLeanWindowMinKeys >= 3 (this image: %u)\n",
                     static_cast<unsigned>(order::kLeanWindowMinKeys));
        require(false, "strict14 row not built in this image");
    } else {
    Strict3 s;
    auto& server = s.f.server;
    auto& window = s.f.io.scatter_pool_;
    constexpr unsigned N = 8;
    const int32_t A = server.thread(1).shards().front()->id();
    const int32_t B = server.thread(2).shards().front()->id();
    const int32_t C = server.thread(3).shards().front()->id();
    const int32_t D = server.thread(4).shards().front()->id();
    Strict14Pool pool{s, {}};
    auto window_ok = [&] { return window.lean_slots_held() + window.unresolved_cuts() <= N; };
    auto& w = s.client();
    s.parse(w, {{"MSET", strict14_key(server, C, "s14n-wc-"), "y", strict14_key(server, D, "s14n-wd-"), "y"}});
    pool.take();  // W's two fragments stay in the pool: W is admitted and undecided
    require(w.rob().dispatch_id() == 1 && server.atomic_work_active(), "an admitted MSET keeps atomic work active");
    auto& q = s.client();
    std::vector<Client*> readers;
    for (unsigned i = 0; i < N + 1; ++i) readers.push_back(&s.client());
    for (unsigned i = 0; i < N + 1; ++i)
        strict14_parse_mget(s, *readers[i], strict14_wide_keys(server, A, B, "s14n-" + std::to_string(i) + "-"));
    for (unsigned i = 0; i < N; ++i) require(readers[i]->rob().dispatch_id() == 1, "wide reader admitted");
    Client& r9 = *readers[N];
    require(window.lean_slots_held() == N && window.unresolved_cuts() == 0 && !window.can_register_snapshot() &&
                r9.rob().dispatch_id() == 0 && r9.atomic_backpressure() &&
                server.multi_retry_lane(s.f.io_id).cut_waiting,
            "eight wide readers fill the window; R9 (wide) waits in the cut FIFO ARMED");
    pool.take();  // the wide readers' fragments stay in the pool
    // ---- (a) the narrow reader bypasses the full window and the waiting FIFO ----
    auto& n = s.client();
    const std::string na = strict14_key(server, A, "s14n-na-"), nb = strict14_key(server, B, "s14n-nb-");
    s.parse(n, {{"MGET", na, nb}});
    const bool admitted = n.rob().dispatch_id() == 1 && !n.atomic_backpressure();
    std::printf("ARMED strict14-leanwin-narrow window full (wide readers of %u keys hold %u slots, FIFO waiting %d): "
                "narrow reader of 2 keys admitted=%d, slots %u cuts %u\n",
                kStrict14Wide, N, int(server.multi_retry_lane(s.f.io_id).cut_waiting), int(admitted),
                window.lean_slots_held(), window.unresolved_cuts());
    std::fflush(stdout);
    require(admitted && window.lean_slots_held() == N && window.unresolved_cuts() == 0,
            "a lean reader narrower than kLeanWindowMinKeys MUST bypass the admission window");
    // ---- (b) its claim fallback inherits no slot and waits for the window ----
    auto n_done = [&] { return n.rob().at(0).state.load() == OpState::Done; };
    std::string last;
    unsigned waves = 0;
    for (; waves < order::kLeanAttempts + 2 && !n_done(); ++waves) {
        pool.take();
        if (!pool.has(n, 0, A)) break;  // no further optimistic wave: the fallback was queued
        s.run(pool.pick(n, 0, A));
        last = "n" + std::to_string(waves);
        strict14_put(s, q, na, last);  // na changes after its sample
        s.run(pool.pick(n, 0, B));     // the last completion: round 2 (inline, or handed to the IO)
        strict14_round2_here(s);
    }
    pool.take();
    require(waves == order::kLeanAttempts && !n_done() && !pool.has(n, 0, A) && !pool.has(n, 0, B),
            "kLeanAttempts failed checks hand the narrow reader to its claim fallback");
    for (unsigned pass = 0; pass < 4; ++pass) strict14_io_pass(s);  // the fallback's dispatch attempts
    pool.take();
    bool n_tasks = false;
    for (const Task& t : pool.tasks) n_tasks |= t.client == &n;
    std::printf("ARMED strict14-leanwin-narrow fallback with the window full: dispatched=%d done=%d slots %u cuts %u\n",
                int(n_tasks), int(n_done()), window.lean_slots_held(), window.unresolved_cuts());
    std::fflush(stdout);
    require(!n_tasks && !n_done() && window.unresolved_cuts() == 0 && window.lean_slots_held() == N,
            "a bypassing reader's claim fallback MUST pass the window test (it holds no slot to inherit)");
    // ---- (c) a slot frees: the fallback is dispatched into it and reads one instant ----
    // The IO's lane now holds N's fallback node too, so a wide reader's round-2 hand-off (R2IO) runs in the IO's
    // whole retry-lane pass (strict14_round2_lane); that pass may dispatch N's fallback into the freed place at once.
    auto complete = [&](Client& c) {
        auto done = [&] { return c.rob().at(0).state.load() == OpState::Done; };
        for (unsigned round = 0; round < 16 && !done(); ++round) {
            pool.run_all(c);
            strict14_round2_lane(s);
            require(window_ok(), "the window never holds more than eight slots and cuts");
            pool.take();
        }
        require(done(), "the wide reader completes");
        strict14_reply(s, c, 0);
        require(s.retire(c) == 1, "the wide reader retires");
    };
    complete(*readers[0]);
    require(window.lean_slots_held() == N - 1 && window_ok(), "one wide reader's slot is returned");
    for (unsigned round = 0; round < 64 && !n_done(); ++round) {
        strict14_io_pass(s);
        require(window_ok(), "the window never holds more than eight slots and cuts");
        pool.take();
        pool.run_all(n);         // N's claim tasks (the wide readers' fragments stay in the pool)
        strict3mget_pump(s, 1);
        require(window_ok(), "the window never holds more than eight slots and cuts");
    }
    std::printf("ARMED strict14-leanwin-narrow one slot freed: fallback done=%d slots %u cuts %u\n", int(n_done()),
                window.lean_slots_held(), window.unresolved_cuts());
    require(n_done(), "the narrow reader's fallback completes once a slot frees");
    const std::string reply = strict14_reply(s, n, 0);
    require(reply == "*2\r\n" + strict14_bulk(last) + "$-1\r\n",
            "the narrow reader's fallback reads one instant (na's last value, nb absent)");
    require(s.retire(n) == 1, "the narrow reader retires");
    // ---- (d) every other reader completes (R9 at the next freed slot); everything is returned ----
    for (unsigned i = 1; i < N; ++i) complete(*readers[i]);
    for (unsigned round = 0; round < 64 && r9.rob().at(0).state.load() != OpState::Done; ++round) {
        if (r9.atomic_backpressure()) script_window_resume(server, window, s.f.io_id, r9);
        if (!r9.atomic_backpressure() && r9.rob().dispatch_id() == 0) s.parse_pending(r9);
        pool.take();
        pool.run_all(r9);
        strict14_round2_here(s);
        strict3mget_pump(s, 1);
    }
    require(r9.rob().at(0).state.load() == OpState::Done, "R9 completes");
    strict14_reply(s, r9, 0);
    require(s.retire(r9) == 1, "R9 retires");
    pool.take();
    pool.run_all(w);
    for (unsigned round = 0; round < 64 && w.rob().at(0).state.load() != OpState::Done; ++round) strict3mget_pump(s, 1);
    require(w.rob().at(0).state.load() == OpState::Done && s.retire(w) == 1, "W completes");
    strict3mget_pump(s, 4);
    std::printf("ARMED strict14-leanwin-narrow end: slots %u cuts %u\n", window.lean_slots_held(), window.unresolved_cuts());
    require(window.lean_slots_held() == 0 && window.unresolved_cuts() == 0, "every slot and cut is returned");
    std::puts("ARMED strict14-leanwin-narrow PASS");
    }
}
#endif

static void strict14_all(const std::string& row) {
#if TOMO_STRICT_BUILD
    if (row == "strict14-depth-one") return strict14_depth_one();
    if (row == "strict14-lb") return strict14_lb(false);
    if (row == "strict14-lb-local") return strict14_lb(true);
    if (row == "strict14-r2io") return strict14_r2io();
    if (row == "strict14-leanwin") return strict14_leanwin();
    if (row == "strict14-leanwin-fifo") return strict14_leanwin_fifo();
    if (row == "strict14-leanwin-narrow") return strict14_leanwin_narrow();
#endif
    std::fprintf(stderr, "strict14 row %s is not built in this image (strict fixtures only)\n", row.c_str());
    require(false, "strict14 row not built in this image");
}
