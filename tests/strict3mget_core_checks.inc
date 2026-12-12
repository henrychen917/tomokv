#if TOMO_STRICT_BUILD
static void strict3mget_pump(Strict3& s, unsigned rounds = 64) {
    for (unsigned i = 0; i < rounds; ++i) {
        s.pump(1);
        for (unsigned owner = 0; owner < 8; ++owner)
            s.f.loops[owner].service_ordered_deferred();
        // The fixture shares one host thread across all owners; production
        // binds this thread-local doorbell during each IO thread's startup.
        if (s.f.server.multi_retry_lane(s.f.io_id).head.load())
            multi_retry_lane_note_pending();
        multi_owner_pass_entry(s.f.io);
    }
}
// The MGET reply: a synthetic read-only EXEC assembles it in multi_retire_entry; the MKOPT lean
// reader is an ordinary scatter, assembled by xshard_retire (which also detaches its state).
static void strict3mget_reply(Strict3& s, Client& r, Op& op) {
    if (op.has_scatter_state())
        xshard_retire(s.f.server, s.f.server.thread(s.f.io_id), s.f.io.ring_, r, op,
                      s.f.io.scatter_pool_, s.f.io_id, nullptr, nullptr, nullptr);
    else
        multi_retire_entry(s.f.io, r, op);
}
static void strict3mget_core(const std::string& row) {
    if (row == "strict3mget" || row == "strict3mget-corr-local") {
        for (bool r7 : {false, true}) {
            strict_order_cycle<true>("strict3mget-corr-local", r7, true, true);
            std::printf("ARMED strict3mget retry-CoRR-local r7=%u PASS\n", r7);
        }
    }
    if (row == "strict3mget" || row == "strict3mget-held-m") {
        Strict3 s; s.pin(0); s.pin(1);
        auto& r = s.client(); auto& w = s.client();
        s.f.server.strict_m_hold(true);
        auto write = s.write(w, 0); s.run(write);
        require(s.op(write).ord_x > s.f.server.atomic_snapshot(), "unrelated M gap ARMED");
        s.parse(r, {{"MGET", s.keys[0], s.keys[1]}}); strict3mget_pump(s);
        require(r.rob().at(0).state.load() == OpState::Done && s.limit(r) == 1,
                "read-only completion MUST NOT wait for unrelated M gap");
        strict3mget_reply(s, r, r.rob().at(0));
        require(std::string(r.rob().at(0).reply.data(), r.rob().at(0).reply.size()) ==
                "*2\r\n$1\r\n0\r\n$1\r\n0\r\n", "read sees current prefix through M gap");
        require(s.retire(r) == 1, "read retires before M release");
        s.f.server.strict_m_hold(false); strict3mget_pump(s);
        std::puts("ARMED strict3mget read progress through M gap PASS");
    }
    if (row == "strict3mget" || row == "strict3mget-repark") {
        Strict3 s; auto& r = s.client(); auto& w = s.client();
        for (unsigned k : {0u, 1u}) s.run(s.post(w, {Slice("DEL"), slice(s.keys[k])}));
        debug_xread_stage.store(0); debug_xread_hold.store(1);
        s.parse(r, {{"XREAD", "BLOCK", "0", "STREAMS", s.keys[0], s.keys[1], "0", "0"}});
        strict3mget_pump(s);
        require(debug_xread_stage.load() == 1, "XREAD registration hold ARMED");
        for (unsigned k : {0u, 1u})
            s.run(s.post(w, {Slice("XADD"), slice(s.keys[k]), Slice("1-0"), Slice("v"), Slice("old")}));
        debug_xread_hold.store(2); strict3mget_pump(s);
        (void)blocking_resume_move(s.f.server, s.f.server.thread(s.f.io_id), s.f.io.ring_, r, s.f.io.scatter_pool_);
        require(debug_xread_stage.load() == 3, "IO refused held last XREAD task ARMED");
        for (unsigned k : {0u, 1u}) {
            auto deletion = s.post(w, {Slice("DEL"), slice(s.keys[k])}); s.run(deletion);
            require(s.done(deletion), "ready stream deleted before wake handoff ARMED");
        }
        debug_xread_hold.store(0); strict3mget_pump(s);
        require(blocking_resume_move(s.f.server, s.f.server.thread(s.f.io_id), s.f.io.ring_, r, s.f.io.scatter_pool_),
                "deleted wake dispatches a new read instant");
        strict3mget_pump(s);
        if (r.rob().at(0).state.load() == OpState::Done && r.rob().at(0).has_multi_state()) {
            multi_retire_entry(s.f.io, r, r.rob().at(0));
            std::fprintf(stderr, "unexpected deleted wake reply: %.*s\n", int(r.rob().at(0).reply.size()),
                         r.rob().at(0).reply.data());
        }
        require(r.rob().at(0).blocking_state() && r.rob().at(0).state.load() != OpState::Done,
                "empty recollect reparks without returning the stale wake");
        require(blocking_resume_move(s.f.server, s.f.server.thread(s.f.io_id), s.f.io.ring_, r, s.f.io.scatter_pool_),
                "repark rebuilds its owner registrations");
        strict3mget_pump(s);
        for (unsigned k : {0u, 1u}) {
            auto write = s.post(w, {Slice("XADD"), slice(s.keys[k]), Slice("2-0"), Slice("v"), Slice("new")});
            blocking_bind_executor(&s.f.server, &s.f.server.thread(s.owner(write)), &s.f.io.ring_);
            s.run(write);
            blocking_bind_executor(nullptr, nullptr, nullptr);
            require(s.done(write), "second stream wake published ARMED");
        }
        for (unsigned pass = 0; pass < 64 && r.rob().at(0).state.load() != OpState::Done; ++pass) {
            for (unsigned owner = 0; owner < 8; ++owner)
                blocking_owner_cycle(s.f.server, s.f.server.thread(owner), s.f.io.ring_, 1000, false);
            (void)blocking_resume_move(s.f.server, s.f.server.thread(s.f.io_id), s.f.io.ring_, r, s.f.io.scatter_pool_);
            strict3mget_pump(s, 1);
        }
        require(r.rob().at(0).state.load() == OpState::Done && r.rob().at(0).has_multi_state(),
                "reparked XREAD completes its second wake");
        multi_retire_entry(s.f.io, r, r.rob().at(0));
        const std::string bytes(r.rob().at(0).reply.data(), r.rob().at(0).reply.size());
        require(bytes.find("2-0") != std::string::npos && bytes.find("old") == std::string::npos,
                "resumed XREAD returns the new instant");
        require(s.retire(r) == 1 && !r.blocked(), "repark lifetime and barrier released");
        std::puts("ARMED strict3mget deleted-wake repark PASS");
    }
    if (row == "strict3mget" || row == "strict3mget-gap") {
        Strict3 s; auto& r = s.client();
        s.parse(r, {{"MGET", s.keys[0], s.keys[1]}, {"SET", s.keys[0], "1"}});
        require(r.rob().dispatch_id() == 1 && r.rpos() < r.rlen(),
                "MGET-one-instant-gap younger write held ARMED");
        strict3mget_pump(s); strict3mget_reply(s, r, r.rob().at(0));
        require(std::string(r.rob().at(0).reply.data(), r.rob().at(0).reply.size()) ==
                "*2\r\n$1\r\n0\r\n$1\r\n0\r\n", "gap read finishes before younger write");
        require(s.retire(r) == 1, "gap read retired");
        s.parse_pending(r); strict3mget_pump(s);
        require(r.rob().at(1).state.load() == OpState::Done, "gap younger write proceeds");
        std::puts("ARMED strict3mget one-instant-gap PASS");
    }
    if (row == "strict3mget" || row == "strict3mget-current") {
        Strict3 s; auto& w = s.client(); auto& r = s.client(); s.pin(0);
        auto old = s.read(r, 0); // published before the write; executed after it
        auto write = s.write(w, 0); s.run(write); s.pump(); s.run(old);
        require(s.reply(old) == "$1\r\n1\r\n", "owner GET uses execution M, not publication cut");
        std::puts("ARMED strict3mget current-M PASS");
    }
    if (row == "strict3mget" || row == "strict3mget-allow") {
        for (bool lb : {false, true}) {
            Strict3 s; s.pin(0); s.pin(1);
            auto& p = s.client(); auto& q = s.client();
            if (!lb) {
                auto a = s.write(p, 0), b = s.write(p, 1);
                auto rb = s.read(q, 1), ra = s.read(q, 0);
                s.run(ra); s.run(a); s.run(b); s.pump(); s.run(rb);
                require(s.reply(ra) == "$1\r\n0\r\n" && s.reply(rb) == "$1\r\n1\r\n",
                        "MP-pipelined VERSIONED is ALLOW");
            } else {
                auto ra = s.read(p, 0), b = s.write(p, 1);
                auto rb = s.read(q, 1), a = s.write(q, 0);
                s.run(a); s.run(b); s.pump(); s.run(ra); s.run(rb);
                require(s.reply(ra) == "$1\r\n1\r\n" && s.reply(rb) == "$1\r\n1\r\n",
                        "LB-pipelined VERSIONED is ALLOW");
            }
            std::printf("ARMED strict3mget %s-pipelined-MVCC ALLOW PASS\n", lb ? "LB" : "MP");
        }
    }
    if (row == "strict3mget" || row == "strict3mget-corr") {
        Strict3 s; s.pin(0); auto& r = s.client(); auto& w = s.client();
        const auto lean_retries = order::test_strict_lean_retries.load();  // MKOPT lean wave
        s.parse(r, {{"MGET", s.keys[0], s.keys[1]}, {"GET", s.keys[0]}});
        require(r.rob().dispatch_id() == 1 && r.rpos() < r.rlen(), "retry keeps younger same-key position ARMED");
        // MKOPT: the lean reader validates when its last fragment completes: a's owner reads
        // first, the write lands, then the other owner completes the wave and round 2 fails.
        s.f.loops[0].drain_tasks(true);
        auto write = s.write(w, 0); s.run(write);
        s.f.loops[1].drain_tasks(true);
        strict3mget_pump(s);
        require(r.rob().at(0).state.load() == OpState::Done &&
                order::test_strict_lean_retries.load() > lean_retries,
                "owner MGET retry actually fired ARMED");
        strict3mget_reply(s, r, r.rob().at(0));
        require(std::string(r.rob().at(0).reply.data(), r.rob().at(0).reply.size()) ==
                "*2\r\n$1\r\n1\r\n$1\r\n0\r\n", "MGET reads current versions");
        require(s.retire(r) == 1, "MGET reply retired");
        s.parse_pending(r); strict3mget_pump(s);
        auto& younger = r.rob().at(1); op_materialise_code(younger);
        const std::string bytes = (younger.direct_len ? std::string(younger.direct, younger.direct_len) : "") +
                                  std::string(younger.reply.data(), younger.reply.size());
        require(younger.state.load() == OpState::Done && bytes == "$1\r\n1\r\n",
                "younger GET never goes backwards after retried MGET");
        std::puts("ARMED strict3mget retry-CoRR PASS");
    }
}
#endif
