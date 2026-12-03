// Policy-2 deterministic group oracle in the existing completion-policy row.
namespace wblat_checks {
using namespace tomo;
static void check(bool ok, const char* why) {
    if (!ok) { std::fprintf(stderr, "FAIL wb-completion wblat: %s\n", why); std::exit(1); }
}
static void append(Client& c, unsigned n, unsigned done, unsigned owner = 0, int heavy = -1) {
    wblat::GroupScope group(c, true);
    for (unsigned i = 0; i < n; ++i) {
        const auto id = c.rob().dispatch_id();
        auto* op = c.rob().acquire<false>(); check(op, "ROB room");
        wblat::prepare(*op); op->wb_class = int(i) == heavy ? wblat::Heavy : wblat::Read;
        wblat::route(c, *op, id, owner);
        op->reply.append("+OK\r\n", 5);
        c.rob().publish();
        op->state.store(i < done ? OpState::Done : OpState::Issued, std::memory_order_release);
    }
}
static bool hold(Client& c) {
    wb_rule::PassClock clock{UINT64_MAX};
    const bool result = wb_rule::defer(c, wb_rule::Settings{2, 0, 1}, nullptr, clock);
    check(clock.park_wait_us == UINT32_MAX, "policy 2 never sets a deadline, regardless of clock/config");
    return result;
}
static void ready(Client& c, unsigned from, unsigned to) {
    const auto head = c.rob().flush_id();
    for (unsigned i = from; i < to; ++i)
        c.rob().at(head + i).state.store(OpState::Done, std::memory_order_release);
}
static unsigned drain(Client& c) {
    wblat::SendScope cut(c, true);
    const auto n = c.rob().drain([](Op&) {});
    wblat::retired(c);
    if (n) wblat::note_send(c);
    return n;
}
static void decisions() {
    wblat::Thread thread; wblat::Binding binding(&thread);
    for (unsigned n = 1; n <= 64; ++n) for (unsigned done = 0; done <= n; ++done) {
        Client c(-1); append(c, n, done);
        check(hold(c) == (done != n), "complete-group truth table, every ROB depth/prefix");
        if (done == n) check(drain(c) == n, "complete group drains in one send");
    }
    for (unsigned start : {0u, 61u, 129u, 65531u}) {
        Client c(-1);
        for (unsigned i = 0; i < start; ++i) { append(c, 1, 1); check(!hold(c), "singleton"); drain(c); }
        append(c, 8, 2);
        const auto before = thread.counters[wblat::Scanned];
        check(hold(c), "normal incomplete group holds");
        for (unsigned i = 0; i < 1000; ++i) check(hold(c), "no-progress held visit");
        check(thread.counters[wblat::Scanned] - before == 2, "held visits never re-walk Done prefix");
        append(c, 8, 3); ready(c, 2, 8);
        check(!hold(c) && drain(c) == 8 && c.rob().flush_id() == start + 8,
              "R1/R3/R4: later group's ready prefix cannot extend or join a normal hold");
        check(hold(c), "next group holds independently");
        ready(c, 3, 8); check(!hold(c) && drain(c) == 8, "second group completes");
    }
    Client several(-1); append(several, 2, 2); append(several, 3, 3); append(several, 4, 2);
    check(!hold(several) && wblat::send_end == 5 && drain(several) == 5,
          "several complete groups share one send and exclude incomplete group's prefix");
    check(hold(several), "excluded prefix stays reachable");
    Client stream(-1); append(stream, 4, 2);
    for (unsigned turn = 0; turn < 256; ++turn) {
        check(hold(stream), "continuous arrivals hold begins");
        append(stream, 4, 2); ready(stream, 2, 4);
        check(!hold(stream) && drain(stream) == 4, "continuous arrivals never extend a group");
    }
}
static void escapes() {
    wblat::Thread threads[3]; auto& t = threads[0]; t.threads = threads; t.nthreads = 3;
    wblat::Binding binding(&t);
    // Every unfinished position, including slow work behind an ordinary hole.
    for (unsigned slow = 2; slow < 8; ++slow) {
        Client c(-1); append(c, 8, 2, 1, slow);
        check(!hold(c) && wblat::partial_reason == 1 && drain(c) == 2,
              "R2a: any unfinished slow command in the same group releases prefix");
    }
    Client done_slow(-1); append(done_slow, 8, 2, 1, 7); ready(done_slow, 7, 8);
    check(hold(done_slow), "completed slow command behind a hole is not an exception");
    Client later(-1); append(later, 4, 2); append(later, 4, 0, 1, 0);
    check(hold(later), "later group's slow command cannot release this group");
    Client owner(-1); append(owner, 8, 2, 1);
    check(hold(owner), "owner exception begins from a real hold");
    unsigned wakes = 0;
    {
        wblat::SlowScope running(&threads[1], true, [&] { ++wakes; });
        check(t.busy_changed(), "slow start is visible at the park recheck");
        t.snapshot_busy();
        check(!hold(owner) && wblat::partial_reason == 2 && drain(owner) == 2,
              "R2b: busy owner releases ordinary prefix");
        { wblat::SlowScope nested(&threads[1], true, [&] { ++wakes; }); }
        check(wakes == 1 && threads[1].slow.running.load(), "nested slow work does not clear outer word");
    }
    check(!threads[1].slow.running.load() && t.busy_changed(), "slow end clears only its owner word");
    t.snapshot_busy();
    Client unrelated(-1); append(unrelated, 4, 2, 2);
    threads[1].slow.running.store(1); t.snapshot_busy();
    check(hold(unrelated), "an unrelated busy owner is not an exception");
    Client moved(-1); append(moved, 8, 2, 2);
    for (unsigned i = 0; i < 8; ++i) moved.rob().at(i).wb_route_shard = 4;
    check(hold(moved), "migration starts with a held normal group");
    const auto scanned = t.counters[wblat::Scanned];
    wblat::remap(moved, 0, [](Slice) { return 4; }, [](unsigned) { return 1; });
    check(!hold(moved) && wblat::partial_reason == 2 && t.counters[wblat::Scanned] == scanned,
          "owner migration refreshes routing without restarting the prefix or widening the group");
    Client completed_owner(-1); append(completed_owner, 4, 1, 2);
    auto& op = completed_owner.rob().at(3); op.wb_owners_lo = uint64_t{1} << 1;
    completed_owner.rob().at(3).wb_group.owners[0] |= uint64_t{1} << 1;
    ready(completed_owner, 3, 4);
    check(hold(completed_owner), "busy owner whose group requests are Done cannot release");
    for (unsigned i = 0; i < 100; ++i) check(hold(completed_owner), "completed busy-owner bit stays pruned");
    Client fragments(-1); append(fragments, 4, 2, 2);
    for (unsigned i = 2; i < 4; ++i) {
        auto& op = fragments.rob().at(i); op.hash = uint64_t{1} << 2;
        wblat::route(fragments, op, i, 1, true);
    }
    static unsigned queries = 0; queries = 0;
    t.scatter_queued = [](const Op& op, uint64_t lo, uint64_t) { ++queries; return bool(op.hash & lo); };
    check(hold(fragments), "finished scatter participants cannot trigger busy-owner escape");
    const auto checked = queries;
    for (unsigned i = 0; i < 100; ++i) check(hold(fragments), "pruned fragment owner remains held");
    check(queries == checked, "held visits never recheck completed scatter fragments");
    fragments.rob().at(2).hash = uint64_t{1} << 1;
    wblat::route(fragments, fragments.rob().at(2), 2, 1, true);
    check(!hold(fragments) && wblat::partial_reason == 2, "redispatch re-arms a previously completed owner");
    t.scatter_queued = nullptr;
    Client durable(-1); append(durable, 4, 2, 1);
    for (unsigned i = 2; i < 4; ++i) durable.rob().at(i).state.store(OpState::AofWait);
    check(hold(durable), "persistence-owned completion is not queued command execution");
    for (unsigned bytes : {511u, 512u}) {
        Client c(-1); append(c, 8, 2); c.fill_buf().append(std::string(bytes, 's').data(), bytes);
        check(!hold(c), "staged output remains sendable");
        check(wblat::send_end == (bytes == 512 ? 2u : 0u), "staged escape exact boundary");
    }
    for (unsigned bytes : {16383u, 16384u}) {
        Client c(-1); append(c, 8, 2);
        c.rob().at(0).reply.clear(); c.rob().at(0).reply.append(std::string(bytes - 5, 'b').data(), bytes - 5);
        check(hold(c) == (bytes < 16384), "prefix escape exact boundary");
    }
    Client poison(-1); append(poison, 4, 1);
    poison.rob().at(1).direct_len = UINT32_MAX;
    check(hold(poison), "unacquired reply length cannot trigger escape");
    Client race(-1); append(race, 4, 2, 1, 3);
    check(!hold(race), "select partial cut"); ready(race, 2, 4);
    check(drain(race) == 2, "R4 retirement obeys the chosen cut despite concurrent completion");
    // Retired slow slots must not be consulted after they wrap into a later group.
    threads[1].slow.running.store(0); t.snapshot_busy();
    Client wrap(-1); append(wrap, 8, 2, 1, 0); ready(wrap, 0, 2);
    wrap.fill_buf().append(std::string(512, 's').data(), 512);
    check(!hold(wrap) && drain(wrap) == 2, "partial retire before slow-bit wrap");
    wrap.fill_buf().clear(); append(wrap, 56, 0); append(wrap, 2, 0, 1, 0);
    ready(wrap, 0, 1); check(hold(wrap), "retired slow slot reused by a later group is excluded");
}
struct ServerStub { static constexpr unsigned kClimonReply = 1, kClimonTracking = 2; };
struct Engine {
    unsigned sends = 0;
    template <bool, bool, bool> bool serve(Client& c) {
        const auto n = c.rob().drain([](Op&) {});
        wblat::retired(c);
        if (n) { ++sends; wblat::note_send(c); }
        return n;
    }
};
struct Loop {
    ServerStub* srv_ = nullptr; unsigned climon_armed_cached_ = 0;
    std::deque<Client*> pending_serve_;
    wb_rule::Settings wb_config_{2, 0, 1}; wb_rule::PassClock wb_clock_{1000}; Engine wb_;
    bool climon_reply_suppressed(Client*) { return false; }
    unsigned climon_serve_suppressed(Client*) { return 0; }
};
static void parking_counters() {
    wblat::Thread t; wblat::Binding binding(&t); Loop loop; Client first(-1), second(-1);
    append(first, 8, 2); append(second, 8, 3);
    first.set_serve_pending(true); second.set_serve_pending(true); loop.pending_serve_ = {&first, &second};
    t.pass(1000);
    check(wb_rule::Phase2::serve<false, false>(loop) == 0 && t.held_replies == 5,
          "all normal held prefixes report zero work and permit indefinite completion parking");
    t.pass(1100);
    check(t.counters[wblat::HeldReplyNs] == 500 && t.counters[wblat::HeldRepliesPasses] == 5,
          "held reply accounting weights the parked interval");
    ready(first, 2, 8); append(first, 4, 2);
    check(wb_rule::Phase2::serve<false, false>(loop) > 0 && first.rob().flush_id() == 8 && first.serve_pending(),
          "bounded retirement retains FIFO lifetime for next group's already-ready prefix");
    check(t.held_replies == 5 && t.counters[wblat::Holds] == 3,
          "R1 sends count the held suffix in the same pass without restarting its hold");
    ready(first, 2, 4); ready(second, 3, 8);
    check(wb_rule::Phase2::serve<false, false>(loop) > 0 && loop.pending_serve_.empty() && !t.held_replies,
          "completion clears holds and pins without any timeout");
    t.publish(); std::string info; wblat::info(info, &t, 1);
    check(info.find("wb_groups_formed:3") != std::string::npos &&
          info.find("wb_mean_group_size:6.666667") != std::string::npos &&
          info.find("wb_sends_per_group:1.000000") != std::string::npos &&
          info.find("wb_thread_0_replies_held_time_weighted:5.000000") != std::string::npos,
          "per-thread and total counters/ratios describe actual groups and sends");
}
static void send_accounting() {
    wblat::Thread t; wblat::Binding binding(&t);
    Client staged(-1); append(staged, 4, 2);
    staged.fill_buf().append("old", 3);
    for (unsigned i = 0; i < 8; ++i) {
        t.held_replies = 0;
        check(!hold(staged) && wblat::send_end == 0 && t.held_replies == 2,
              "old staged output pumps without ending or forgetting this group's hold");
    }
    check(t.counters[wblat::Holds] == 1, "staged-only sends do not restart hold tenure");
    Client coalesced(-1); append(coalesced, 4, 2, 1, 3);
    check(!hold(coalesced) && wblat::partial_reason == 1, "partial accounting arms");
    {
        wblat::SendScope cut(coalesced, true);
        check(coalesced.rob().drain([](Op&) {}) == 2, "stage partial without submitting");
        wblat::retired(coalesced);
    }
    check(coalesced.wb_partial_send() >> 8 == 1, "unsent partial retains its cause");
    ready(coalesced, 0, 2);
    check(!hold(coalesced) && drain(coalesced) == 2, "remaining group joins staged output");
    check(t.counters[wblat::Sends] == 1 && !t.counters[wblat::PartialSends],
          "coalesced whole send is not counted as a partial kernel send");
}
static void continuation_news() {
    // Owner notices also carry blocking-move/XREAD remaps, script retries and
    // barrier progress. None of these need have published Done yet.
    for (unsigned kind = 0; kind != 4; ++kind) {
        wblat::Thread t; t.threads = &t; t.nthreads = 1;
        wblat::Binding binding(&t);
        Client c(-1); c.set_wb_slot(0); t.attach(c, 1);
        append(c, 1, 0, 0, kind == 0 ? 0 : -1);
        t.begin_visit(c); check(hold(c), "unfinished continuation starts dormant");
        t.end_visit(c); t.hold(c);
        check(c.wb_dormant(), "continuation notification window really opened");
        if (kind == 1) c.set_blocked(true);
        if (kind == 2) c.barrier_acquire(BarrierOwner::Scatter);
        if (kind == 3) c.set_atomic_backpressure(true);
        unsigned wakes = 0;
        t.notify_context = &wakes;
        t.notify = [](void* raw, Client* client) {
            ++*static_cast<unsigned*>(raw); wblat::local->wake(*client);
        };
        check(t.news(c, wblat::CompletionNews) && wakes == 1 && !c.wb_dormant(),
              "unfinished blocking/script/parked continuation must wake before Done");
        check(c.rob().at(0).state.load() != OpState::Done,
              "continuation wake cannot manufacture a finished reply");
        t.detach(c);
    }
    wblat::Thread t; wblat::Binding binding(&t);
    Client c(-1); c.set_wb_slot(0); t.attach(c, 1);
    append(c, 3, 1);
    t.begin_visit(c); check(hold(c), "ordinary group opens held prefix");
    t.end_visit(c); t.hold(c); ready(c, 2, 3);
    check(!t.news(c, wblat::CompletionNews) && c.wb_dormant(),
          "ordinary younger completion still coalesces behind unfinished head");
    t.detach(c);
    for (unsigned kind = 0; kind != 3; ++kind) {
        Client parked(-1); append(parked, 3, 1);
        check(hold(parked), "ordinary prefix is held before parking");
        if (kind == 0) parked.set_blocked(true);
        if (kind == 1) parked.barrier_acquire(BarrierOwner::Scatter);
        if (kind == 2) parked.set_atomic_backpressure(true);
        check(!hold(parked) && drain(parked) == 1,
              "parking releases a previously held finished prefix");
    }
    for (auto flag : {CmdFlags::Blocking, CmdFlags::StreamRoute, CmdFlags::ScriptRoute,
                      CmdFlags::Transaction, CmdFlags::DeferredLocal, CmdFlags::ConfigRoute,
                      CmdFlags::FlipAsync, CmdFlags::Climon, CmdFlags::PubSub}) {
        CommandSpec spec{"continuation", 1, 1, flag, nullptr, 0, 0, 0};
        check(wblat::classify(spec, CommandLengthClass::Point) == wblat::Heavy,
              "continuation-capable commands cannot be ordinary group tails");
    }
}
static void first_route() {
    Client c(-1);
    for (unsigned owner : {0u, 1u, 63u, 64u, 73u, 127u}) {
        for (int shard : {-1, 0, 16, 4095}) {
            Op a, b;
            a.shard = b.shard = shard;
            wblat::prepare(a); wblat::prepare(b);
            wblat::route(c, a, 0, owner);
            wblat::route_first(b, owner);
            check(a.wb_owners_lo == b.wb_owners_lo && a.wb_owners_hi == b.wb_owners_hi &&
                  a.wb_route_shard == b.wb_route_shard && !b.wb_group_valid,
                  "first ordinary route matches general route across both owner words");
        }
    }
}
static void slow_epoch_cache() {
    wblat::Thread threads[2];
    for (auto& row : threads) { row.threads = threads; row.nthreads = 2; }
    auto& t = threads[0];
    t.notify = [](void*, Client*) {};
    t.pass(1000); t.ensure_busy(2, 0);
    const auto checked = t.counters[wblat::OwnerChecks];
    for (unsigned pass = 0; pass < 100; ++pass) {
        t.pass(2000 + pass); t.ensure_busy(2, 0);
        check(!t.busy_changed(), "unchanged owner state permits parking");
    }
    check(t.counters[wblat::OwnerChecks] == checked, "quiet epochs reuse the owner snapshot");
    t.watched[0] = 2;
    {
        wblat::SlowScope outer(&threads[1], true, [] {});
        check(t.busy_changed(), "slow epoch wakes a cached idle owner");
        t.poll();
        check(t.busy[0] == 2 && t.counters[wblat::OwnerChecks] == checked + 1,
              "slow start invalidates cached owner state");
        const auto epoch = threads[0].routes.slow_epoch.load();
        { wblat::SlowScope inner(&threads[1], true, [] {}); }
        check(threads[0].routes.slow_epoch.load() == epoch, "nested slow work adds no epoch edge");
    }
    check(t.busy_changed(), "slow end wakes a cached busy owner");
    t.poll();
    check(!t.busy[0] && t.counters[wblat::OwnerChecks] == checked + 2,
          "slow end invalidates cached owner state");
}
static void run() {
    static_assert(sizeof(Op) == 384 && sizeof(Client) == 1984 && sizeof(Op::WbPrefix) == 24);
    decisions(); escapes(); parking_counters(); send_accounting(); continuation_news(); slow_epoch_cache(); first_route();
    std::puts("PASS wblat groups: exhaustive R1-R4, boundaries/wrap, continuous arrivals, all slow positions, owner words, byte edges, incremental holds, parking and counters");
}
}  // namespace wblat_checks
