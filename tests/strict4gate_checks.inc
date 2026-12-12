#if TOMO_STRICT_BUILD
// strict4gate: the gate fast path, allocation-free deferral, the busy-owner wake filter and F8.
static uint64_t strict4gate_info(const Server& server, const char* field) {
    const auto info = server.strict_iop().info();
    const auto label = std::string("strict_") + field + ':';
    const auto offset = info.find(label); require(offset != std::string::npos, "strict counter exists");
    return std::stoull(info.substr(offset + label.size()));
}
static bool strict4gate_witnessed(const Op& op) {
    return op.ord_gate_owners[0].load() || op.ord_gate_owners[1].load();
}
// One steady-state round on a fresh connection per chain: a gated NB write (G), a same-key
// follower read (R6) and, with M held, an M-gated write. Returns the scoped allocations.
static uint64_t strict4gate_round(Strict3& s, unsigned chains) {
    std::vector<Task> heads, tails, followers, m_heads, m_tails;
    std::vector<Client*> clients;
    for (unsigned n = 0; n < chains; ++n) clients.push_back(&s.client());  // outside the scope
    heads.reserve(chains); tails.reserve(chains); followers.reserve(chains);
    m_heads.reserve(chains); m_tails.reserve(chains);
    const uint64_t before = g_strict4gate_scoped_allocs.load();
    for (unsigned n = 0; n < chains; ++n) {
        auto& c = *clients[n];
        heads.push_back(s.write(c, 0)); tails.push_back(s.write(c, 1)); followers.push_back(s.read(c, 1));
        s.run(tails.back()); s.run(followers.back());
        require(!s.done(tails.back()) && !s.done(followers.back()), "gated write and R6 follower park");
    }
    for (auto t : heads) s.run(t);
    s.pump();
    for (unsigned n = 0; n < chains; ++n)
        require(s.done(tails[n]) && s.done(followers[n]) && s.reply(followers[n]) == "$1\r\n1\r\n",
                "every gated write and follower released in order");
    for (auto* c : clients) require(s.retire(*c) == 3, "round retires");
    // M gates: the predecessor is applied above a held M.
    s.f.server.strict_m_hold(true);
    for (unsigned n = 0; n < chains; ++n) {
        auto& c = *clients[n];
        m_heads.push_back(s.write(c, 0, "2")); m_tails.push_back(s.write(c, 1, "2"));
        s.run(m_heads.back()); s.run(m_tails.back());
        require(s.done(m_heads.back()) && !s.done(m_tails.back()), "M-gated write parks");
    }
    s.f.server.strict_m_hold(false); s.pump();
    for (auto t : m_tails) require(s.done(t), "M advance releases every M-gated write");
    for (auto* c : clients) require(s.retire(*c) == 2, "M round retires");
    return g_strict4gate_scoped_allocs.load() - before;
}
static void strict4gate_core() {
    {
        // A read on an owner with nothing parked passes on the owner-local test. Its strict
        // tail is poisoned as a gated NB write: a gate that consulted it would park the read.
        Strict3 s; auto& c = s.client();
        auto r = s.read(c, 0); auto& loop = s.f.loops[s.owner(r)];
        require(!loop.strict_has_gated() && !s.f.server.strict_iop().holds_armed(), "quiet owner ARMED");
        auto& op = s.op(r); const auto flags = op.ord_flags; const auto prev = op.ord_prev;
        op.ord_flags = order::NB; op.ord_prev = c.rob().dispatch_id() + 1;  // never retires
        const auto fast = FusedExLoop::test_strict_fast_passes_.load();
        const auto tail = FusedExLoop::test_strict_tail_loads_.load();
        const auto checks = strict4gate_info(s.f.server, "gate_checks");
        std::puts("ARMED witness quiet-owner read with a poisoned strict tail");
        s.run(r);
        require(s.done(r) && s.reply(r) == "$1\r\n0\r\n", "fast-path read executes");
        require(FusedExLoop::test_strict_fast_passes_.load() - fast == 1, "read takes the fast path");
        require(FusedExLoop::test_strict_tail_loads_.load() == tail, "fast path MUST NOT load the strict tail");
        require(strict4gate_info(s.f.server, "gate_checks") == checks, "a read is no gate decision");
        op.ord_flags = flags; op.ord_prev = prev;
        require(!strict4gate_witnessed(op), "F8: a read records no GatePassed");
        require(s.retire(c) == 1, "fast-path read retires");
        // An NB write with no predecessor: one strict-tail access, its witness, no park.
        auto w = s.write(c, 0, "3");
        require(s.op(w).ord_prev == order::none && (s.op(w).ord_flags & order::NB), "NB write, none predecessor");
        const auto tail2 = FusedExLoop::test_strict_tail_loads_.load();
        s.run(w);
        require(s.done(w) && FusedExLoop::test_strict_tail_loads_.load() - tail2 == 1 && strict4gate_witnessed(s.op(w)),
                "performed-predecessor NB write passes with one strict-tail access and records GatePassed");
        require(s.retire(c) == 1, "NB write retires");
        std::puts("ARMED strict4gate quiet read skips the strict tail; NB write minimal PASS");
    }
    {
        // R6 on the slow path: same-key followers of a parked write still wait behind it,
        // while other keys and other connections pass.
        Strict3 s; auto& c = s.client(); auto& other = s.client();
        auto a = s.write(c, 0, "5"), b = s.write(c, 1, "6");
        s.run(b);
        auto& loop = s.f.loops[s.owner(b)];
        require(s.owner(a) != s.owner(b) && !s.done(b) && loop.strict_has_gated(), "gated write parked ARMED");
        auto follower = s.read(c, 1);
        const auto tail = FusedExLoop::test_strict_tail_loads_.load();
        std::puts("ARMED witness same-key follower behind a parked write");
        s.run(follower);
        require(!s.done(follower), "R6: a same-key follower MUST wait behind the parked write");
        require(FusedExLoop::test_strict_tail_loads_.load() == tail, "slow-path read leaves the strict tail alone");
        auto elsewhere = s.read(c, 2); s.run(elsewhere);
        require(s.done(elsewhere), "same connection, other key (quiet owner) passes");
        auto foreign = s.read(other, 1); s.run(foreign);
        require(s.done(foreign) && s.reply(foreign) == "$1\r\n0\r\n", "another connection passes the slow path");
        for (unsigned i = 0; i < 8; ++i) require(loop.service_atomic_deferred() == 0, "held tasks are no polled work");
        s.run(a); s.pump();
        require(s.done(b) && s.done(follower) && s.reply(follower) == "$1\r\n6\r\n",
                "follower released after its blocker, observing it");
        require(s.retire(c) == 4 && s.retire(other) == 1 && !loop.strict_has_gated(), "R6 schedule retires");
        std::puts("ARMED strict4gate R6 follower waits; other keys and connections pass PASS");
    }
    {
        // Park and release allocate nothing once the pools reached their high-water mark.
        Strict3 s; s.pin(0);  // versioned predecessors draw X, so held M gates them
        const uint64_t first = strict4gate_round(s, 48);
        require(first > 0, "the first park preallocates the owner index (scope armed)");
        uint64_t steady = 0;
        for (unsigned round = 0; round < 3; ++round) steady += strict4gate_round(s, 48);
        std::printf("ARMED witness first round %llu scoped allocations, steady rounds %llu\n",
                    (unsigned long long)first, (unsigned long long)steady);
        require(steady == 0, "park and release MUST NOT allocate in steady state");
        std::puts("ARMED strict4gate steady-state park/release allocation-free PASS");
    }
    {
        // STRICT5POLL: a busy owner is never rung. Neither the IO retirement backstop nor the
        // completer sends anything to an owner that has not registered as a sleeper; its poll
        // runs the chain. (The registered-sleeper wakes are the strict5poll rows.)
        Strict3 s; auto& p = s.client();
        auto x = s.read(p, 2); s.run(x);
        auto a = s.write(p, 0), b = s.write(p, 1); s.run(b);
        auto follower = s.read(p, 1); s.run(follower);
        auto& loop = s.f.loops[s.owner(b)];
        require(!s.done(b) && !s.done(follower) && loop.strict_has_gated(), "deferred write and follower ARMED");
        const auto io = strict4gate_info(s.f.server, "wakes_io");
        const auto completer = strict4gate_info(s.f.server, "wakes_completer");
        require(s.retire(p) == 1, "an unrelated older reply retires");
        s.run(a);
        require(strict4gate_info(s.f.server, "wakes_io") == io &&
                strict4gate_info(s.f.server, "wakes_completer") == completer && !loop.strict_wake_.load() &&
                !p.strict_sleepers(0).load() && !p.strict_sleepers(1).load(),
                "the IO backstop and the completer MUST NOT ring a busy (unregistered) owner");
        s.pump();
        require(s.done(b) && s.done(follower), "the poll runs the chain");
        require(s.retire(p) == 3, "chain retires");
        std::puts("ARMED strict4gate busy owner takes no wake; the poll runs the chain PASS");
    }
    {
        // A multi-owner group: each owner defers its own fragment in its connection chain, and
        // each owner's poll runs it once the predecessor is performed (R1).
        Strict3 s; auto& p = s.client(); auto a = s.write(p, 2);
        s.parse(p, {{"MSET", s.keys[0], "7", s.keys[1], "7"}});
        s.pump();
        auto& l0 = s.f.loops[0]; auto& l1 = s.f.loops[1];
        require(l0.strict_chain_find(p) != FusedExLoop::kStrictNone &&
                l1.strict_chain_find(p) != FusedExLoop::kStrictNone && p.rob().at(1).state != OpState::Done,
                "two owner fragments, each deferred in its owner's chain ARMED");
        s.run(a); s.pump();
        require(p.rob().at(1).state == OpState::Done && !l0.strict_has_gated() && !l1.strict_has_gated(),
                "both fragments run by their owners' polls; both chains closed");
        require(s.retire(p) == 2, "group retires");
        std::puts("ARMED strict4gate multi-owner group: each owner's poll runs its fragment PASS");
    }
    {
        // Chain table (connection -> its chain on this owner): insert past growth, then
        // backward-shift erase in a fixed pseudo-random order; every remaining chain stays
        // reachable after every erase. Every seventh connection shares id 1: chains are
        // identified by the connection, not its id.
        Strict3 s; auto& loop = s.f.loops[0];
        if (!loop.strict_state_) loop.strict_state_ = std::make_unique<FusedExLoop::StrictState>();
        std::vector<std::unique_ptr<Client>> clients;
        struct Entry { Client* client; uint32_t chain; bool live; };
        std::vector<Entry> entries;
        for (unsigned n = 0; n < 600; ++n) {
            clients.push_back(std::make_unique<Client>(-1));
            clients.back()->set_id(n % 7 == 0 ? 1 : 50000 + n);
            entries.push_back({clients.back().get(), loop.strict_chain_open(*clients.back()), true});
        }
        auto& st = *loop.strict_state_;
        require(st.table_used == entries.size() && st.table.size() >= 2 * entries.size(),
                "chain table grew past its first capacity ARMED");
        auto verify = [&] {
            for (const auto& e : entries)
                require(loop.strict_chain_find(*e.client) == (e.live ? e.chain : FusedExLoop::kStrictNone),
                        "every live chain reachable; closed ones gone");
        };
        verify();
        uint64_t seed = 0x9e3779b97f4a7c15ull;
        for (size_t left = entries.size(); left; --left) {
            seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
            size_t pick = seed % left;
            for (auto& e : entries) if (e.live && !pick--) {
                loop.strict_chain_close(e.chain); e.live = false; break;
            }
            if (left % 16 == 0) verify();
        }
        verify();
        require(st.table_used == 0 && st.first == FusedExLoop::kStrictNone && st.last == FusedExLoop::kStrictNone,
                "table and live chain list empty after every close");
        std::printf("ARMED strict4gate chain table %zu inserts, growth and backward-shift erase PASS\n",
                    entries.size());
    }
}
// F8 witness. The product passes; the unclassified negative-control (DEL published without
// NB classification) must abort at the retirement assertion.
static void strict4gate_nc(const std::string& row) {
    Strict3 s; auto& c = s.client();
    if (row == "strict4gate-nc-unclassified") {
        auto w = s.post(c, {Slice("DEL"), Slice("strict4gate-never-written")});
        s.run(w); require(s.done(w), "DEL of a missing key completes");
        std::puts("ARMED witness DEL offered for retirement");
        require(s.retire(c) == 1, "classified DEL retires");
        require(s.op(w).ord_flags & order::NB, "DEL was published as an NB write");
    } else require(false, "unknown strict4gate-nc row");
    std::printf("ARMED %s PASS\n", row.c_str());
}
#endif
