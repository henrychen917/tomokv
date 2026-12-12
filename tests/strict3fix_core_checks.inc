#if TOMO_STRICT_BUILD
static uint64_t strict3fix_info(const Server& server, const char* field) {
    const auto info = server.strict_iop().info();
    const auto label = std::string("strict_") + field + ':';
    const auto offset = info.find(label); require(offset != std::string::npos, "strict counter exists");
    return std::stoull(info.substr(offset + label.size()));
}
static void strict3fix_core() {
    {
        Strict3 s; std::vector<Task> heads, tails;
        const auto checks = strict3fix_info(s.f.server, "gate_checks");
        for (unsigned n = 0; n < 64; ++n) {
            auto& c = s.client(); heads.push_back(s.write(c, 0)); tails.push_back(s.write(c, 1));
            s.run(tails.back());
        }
        auto& loop = s.f.loops[s.owner(tails.front())];
        require(loop.strict_state_->count == 64, "64 independent gated tasks ARMED");
        const auto probes = loop.strict_state_->probes;
        for (auto t : heads) s.run(t);
        require(loop.strict_service_held() == 64, "one service releases all 64 targeted tasks");
        require(loop.strict_state_->probes - probes == 64, "64 releases MUST use exactly 64 indexed probes");
        require(strict3fix_info(s.f.server, "gate_checks") - checks == 128,
                "each head/tail gate decision MUST count once through snapshot and execute wrappers");
        uint64_t waits = 0;
        for (unsigned b = 0; b < 32; ++b)
            waits += strict3fix_info(s.f.server, ("gate_wait_us_bucket_" + std::to_string(b)).c_str());
        require(waits == 64, "one wait sample per parked-to-released task");
        for (auto t : tails) require(s.done(t), "every indexed successor completed");
        std::puts("ARMED strict3fix 64 gated tasks: 64 probes, 128 decisions, 64 wait samples PASS");
    }
    {
        // STRICT5POLL has no successor link: a gate names its predecessor by full op id and the
        // poll re-reads that slot. Reusing a retired write's slot for 63 reads leaves no strict
        // ordering state behind, and the next write names no predecessor and passes G at once.
        Strict3 s; auto& c = s.client();
        auto first = s.write(c, 0); s.run(first); require(s.retire(c) == 1, "first write retires");
        for (unsigned n = 1; n < 64; ++n) { auto t = s.read(c, 0); s.run(t); require(s.retire(c) == 1, "wrap read retires"); }
        auto read = s.read(c, 0);
        require(read.op_id == 64 && s.op(read).ord_prev == order::none && s.op(read).ord_x.load() == 0 &&
                !s.op(read).ord_flags && !c.strict_sleepers(0).load() &&
                !c.strict_sleepers(1).load(), "read slot reuse MUST leave no strict ordering state");
        s.run(read); require(s.retire(c) == 1, "reused read completes");
        auto w = s.write(c, 1);
        require(s.op(w).ord_prev == order::none, "a write after the retired one names no predecessor");
        s.run(w); require(s.done(w) && s.retire(c) == 1, "it passes G at once");
        std::puts("ARMED strict3fix read reuse leaves no ordering state PASS");
    }
    {
        // STRICT5POLL: G compares full op ids with the pipeline's progress word and flush_, so a
        // slot index beyond the first ROB generation names nothing. The predecessor (a wrapped id)
        // is applied but the IO retires it before its progress publication; the successor's
        // owner sleeps registered, and the IO's post-drain backstop must ring it.
        Strict3 s; auto& p = s.client();
        for (unsigned n = 0; n < 70; ++n) {
            auto t = s.read(p, 0); s.run(t); require(s.retire(p) == 1, "generation-advancing read retires");
        }
        auto a = s.write(p, 0), b = s.write(p, 1);
        require(a.op_id >= 64 && b.op_id == a.op_id + 1 && (b.op_id & 63) != b.op_id,
                "IO backstop op id beyond one ROB generation ARMED");
        bool armed = false;
        strict3_free_hook = [&] {
            order::test_strict_before_progress = nullptr;
            require(s.done(a) && (p.strict_progress().load() >> 1) < a.op_id + 1, "wrapped write Done, progress unpublished");
            s.run(b); require(!s.done(b), "wrapped gate defers before the progress publication");
            require(!s.f.server.ord_prepare_park(s.owner(b)), "wrapped deferral: owner may sleep");
            require(s.retire(p) == 1, "IO retires the wrapped predecessor first");
            std::puts("ARMED witness wrapped gate registered between Done and progress publication");
            std::fflush(stdout);  // a failing witness _Exits: keep its ARMED line
            // strict5adopt: checked while the completer is still held before its progress
            // exchange (which would also ring the flagged sleeper): only the IO drain can ring.
            require(s.f.loops[s.owner(b)].strict_wake_.load(), "IO backstop MUST ring the sleeper of a wrapped op id");
            armed = true;
        };
        order::test_strict_before_progress = strict3_free_call;
        s.run(a);
        order::test_strict_before_progress = nullptr; strict3_free_hook = {};
        require(armed, "wrapped progress window reached");
        s.pump(); require(s.done(b), "IO backstop MUST wake the full op id of a wrapped slot");
        std::puts("ARMED strict3fix IO backstop wakes a wrapped op id PASS");
    }
    {
        // Finding 9: an LB-frozen owner that already acknowledged consumes its
        // doorbell (it may park) and services the retained wake after unfreeze.
        Strict3 s; auto& p = s.client(); auto a = s.write(p, 0), b = s.write(p, 1); s.run(b);
        const auto id = s.owner(b); auto& owner = s.f.loops[id];
        require(id != s.owner(a) && !s.done(b), "gated write on a second owner ARMED");
        const bool engine = g_ring_epoll_mode; g_ring_epoll_mode = true;
        require(owner.ring_.init(8), "LB owner mailbox initialized");
        g_ring_epoll_mode = engine;
        owner.lb_controller_armed_ = true; s.f.server.lb_coordinator_ = s.owner(a);
        s.f.server.lb_stage_ = LbStage::ExDrain; s.f.server.lb_ack(id);
        require(s.f.server.lb_acked(id), "LB-frozen owner already acknowledged ARMED");
        // STRICT5POLL rings only sleepers: the owner registered before it went to sleep.
        require(!s.f.server.ord_prepare_park(id), "frozen owner with a deferred write sleeps registered");
        s.run(a); require(s.done(a) && owner.strict_wake_.load(), "predecessor completion rings the frozen owner");
        owner.template fused_pass_impl<kGenthreadExBatchOps, false>();
        require(!owner.strict_wake_.load() && owner.strict_frozen_wake_ && !s.done(b),
                "LB-frozen after ack MUST consume the doorbell and retain its wake");
        owner.template fused_pass_impl<kGenthreadExBatchOps, false>();
        require(!owner.strict_wake_.load() && !s.done(b), "acknowledged frozen owner stays quiet");
        owner.lb_controller_armed_ = false; s.f.server.lb_stage_ = LbStage::Idle;
        s.f.server.lb_coordinator_ = UINT32_MAX;
        owner.service_atomic_deferred();
        require(s.done(b) && !owner.strict_frozen_wake_, "unfreeze services the retained wake");
        require(s.retire(p) == 2, "LB-frozen sequence retires");
        std::puts("ARMED strict3fix LB-frozen after ack consumes doorbell PASS");
    }
    strict3_snapshot_lb();
}
// Finding 6 witnesses. In the product image each passes; each negative-control
// image must abort at the named assertion (the witness never reaches PASS).
static void strict3fix_nc(const std::string& row) {
    Strict3 s; auto& c = s.client();
    if (row == "strict3fix-nc-reserve") {
        // In-place writes draw no ticket; a versioned key's SET draws its X.
        s.pin(0); auto w = s.write(c, 0, "2");
        std::puts("ARMED witness NB SET on a versioned key reaches its commit-ticket draw");
        s.run(w); require(s.done(w) && s.op(w).ord_x != 0, "versioned SET draws its precise X");
    } else if (row == "strict3fix-nc-plain") {
        s.pin(0); auto w = s.write(c, 0, "2");
        std::puts("ARMED witness NB SET installs a plain candidate on a versioned key");
        s.run(w); require(s.done(w) && s.op(w).ord_x != 0, "versioned SET installs and draws");
    } else if (row == "strict3fix-nc-group" || row == "strict3fix-nc-group-draw") {
        s.parse(c, {{"MSET", s.keys[0], "3", s.keys[1], "3"}});
        auto& mset = c.rob().at(c.rob().dispatch_id() - 1);
        require(mset.spec && !std::strcmp(mset.spec->name, "MSET") && (mset.ord_flags & order::NB),
                "cross-owner MSET is a non-barrier group");
        std::puts("ARMED witness NB MSET group installs candidates and draws one group ticket");
        s.pump(); require(mset.state.load() == OpState::Done, "group MSET completes");
    } else if (row == "strict3fix-nc-retire") {
        auto w = s.post(c, {Slice("DEL"), Slice("strict3fix-never-written")});
        std::puts("ARMED witness NB DEL of a missing key installs and draws nothing");
        s.run(w); require(s.done(w) && s.op(w).ord_x == 0, "missing-key DEL has no ticket");
        require(s.retire(c) == 1, "classified no-op write retires");
    } else if (row == "strict3fix-nc-retire-x") {
        s.pin(0); s.f.server.strict_m_hold(true);
        auto w = s.write(c, 0); s.run(w);
        require(s.done(w) && s.op(w).ord_x > s.f.server.atomic_snapshot(), "Done write above held M");
        std::puts("ARMED witness Done write above held M offered for retirement");
        require(s.retire(c) == 0, "rule R keeps a reply above M from retiring");
        s.f.server.strict_m_hold(false); s.pump(); require(s.retire(c) == 1, "reply retires at M");
    } else require(false, "unknown strict3fix-nc row");
    std::printf("ARMED %s PASS\n", row.c_str());
}
#endif
