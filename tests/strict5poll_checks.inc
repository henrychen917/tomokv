// STRICT5POLL: forced owner schedules for the polling write gate (the strict build's gate).
// Real production owners (Strict3: 8 fused loops, 16 shards) driven step by step; no server.
//   strict5poll              positive rows (the poll, the FIFO, R6 exactness, the sleep rule)
//   strict5poll-nc-early     MP and 2+2W witnesses; the negative-control
//                            TOMO_STRICT5POLL_NC_EARLY_RELEASE (the poll runs a deferred write
//                            before its predecessor is performed) must fail them
//   strict5poll-nc-sleep     liveness witness with a bounded wait; the negative-control
//                            TOMO_STRICT5POLL_NC_NO_SLEEP_REGISTER (an owner sleeps without
//                            registering) must fail it
#if TOMO_STRICT_BUILD
static uint64_t strict5poll_info(const Server& server, const char* field) {
    const auto info = server.strict_iop().info();
    const auto label = std::string("strict_") + field + ':';
    const auto offset = info.find(label); require(offset != std::string::npos, "strict counter exists");
    return std::stoull(info.substr(offset + label.size()));
}
static bool strict5poll_sleeper(Client& c, unsigned owner) {
    return c.strict_sleepers(owner / 64).load() & (uint64_t{1} << (owner % 64));
}
// A pass evaluates one head per connection with deferred work, not every deferred write; once
// the predecessor is performed one poll runs the whole chain in program order.
static void strict5poll_head_only() {
    Strict3 s; auto& p = s.client();
    auto w0 = s.write(p, 0, "0");
    // The Op's argument slices borrow the caller's bytes until execution: static literals.
    static const char* const values[] = {"1", "2", "3", "4", "5", "6", "7", "8"};
    std::vector<Task> chain;
    for (const char* value : values) chain.push_back(s.write(p, 1, value));
    for (auto t : chain) s.run(t);
    auto& loop = s.f.loops[s.owner(chain[0])];
    auto& st = *loop.strict_state_;
    require(st.count == 8 && loop.strict_chain_find(p) != FusedExLoop::kStrictNone,
            "8 writes deferred in one connection chain ARMED");
    const auto probes = st.probes;
    for (unsigned pass = 0; pass < 16; ++pass)
        require(loop.service_atomic_deferred() == 0, "an unready head is no polled work");
    std::printf("ARMED witness 16 passes over an 8-write chain evaluated %llu heads\n",
                (unsigned long long)(st.probes - probes));
    require(st.probes - probes == 16, "a pass MUST evaluate one head per connection, not every deferred write");
    s.run(w0);
    const auto before = st.probes;
    require(loop.service_atomic_deferred() == 8, "one poll runs the whole chain once its head is performed");
    require(st.probes - before == 8 && !loop.strict_has_gated(), "one evaluation per released head");
    require(s.value(1) == "$1\r\n8\r\n" && s.retire(p) == 9, "program order: the last write wins; all retire");
    std::puts("ARMED strict5poll head-only poll: one predicate per connection per pass PASS");
}
// A connection's deferred writes and same-key followers on one owner run in program order.
static void strict5poll_fifo_order() {
    Strict3 s; auto& p = s.client();
    auto w0 = s.write(p, 0);
    auto w1 = s.write(p, 1, "5"); auto r1 = s.read(p, 1); auto w2 = s.write(p, 1, "6"); auto r2 = s.read(p, 1);
    for (auto t : {w1, r1, w2, r2}) s.run(t);
    auto& loop = s.f.loops[s.owner(w1)];
    require(loop.strict_state_->count == 4 && !s.done(r1) && !s.done(r2),
            "write, R6 follower, write, R6 follower deferred ARMED");
    s.run(w0);
    require(loop.service_atomic_deferred() == 4, "one poll releases the chain");
    require(s.reply(r1) == "$1\r\n5\r\n" && s.reply(r2) == "$1\r\n6\r\n",
            "each follower reads its own preceding write (RYOW, program order)");
    require(s.retire(p) == 5, "chain retires");
    std::puts("ARMED strict5poll writes and same-key followers run in program order PASS");
}
// A chain is ordered by op id, not arrival: a late older task becomes the head. An appended
// late arrival would sit behind a younger write whose predecessor waits for it (a deadlock).
static void strict5poll_sorted_insert() {
    Strict3 s; auto& p = s.client();
    auto w0 = s.write(p, 0), w1 = s.write(p, 1, "1"), w2 = s.write(p, 2), w3 = s.write(p, 1, "3");
    s.run(w3); s.run(w1);  // the younger task reaches owner 1 first (a forwarded or retried arrival)
    auto& loop = s.f.loops[s.owner(w1)]; auto& st = *loop.strict_state_;
    const auto c = loop.strict_chain_find(p);
    require(c != FusedExLoop::kStrictNone && st.chains[c].size == 2 &&
            st.entries[st.chains[c].head].task.op_id == w1.op_id,
            "an older late arrival is inserted before the younger deferred write ARMED");
    s.run(w0); s.pump();
    require(s.done(w1) && !s.done(w3), "the older write runs; the younger still waits for its predecessor");
    s.run(w2); s.pump();
    require(s.done(w3) && s.value(1) == "$1\r\n3\r\n" && s.retire(p) == 4, "program order on the shared key");
    std::puts("ARMED strict5poll a late older arrival becomes the chain head PASS");
}
// R6 stays exact under DEBUG holds: a held head does not hide a runnable entry of another key.
static void strict5poll_hold_walk() {
    Strict3 s; auto& p = s.client();
    const auto& shards = s.f.server.thread(1).shards();
    require(shards.size() >= 2, "owner 1 owns two shards");
    const auto held_shard = shards[0]->id();
    const std::string other = s.f.key(shards[1]->id());
    auto w0 = s.write(p, 0);
    auto r = s.read(p, 1);                                        // owner 1, held shard
    auto w = s.post(p, {Slice("SET"), slice(other), Slice("x")});  // owner 1, other shard; G on w0
    s.f.server.strict_iop().hold(p.id(), held_shard, true, s.f.io_id);
    s.run(r); s.run(w);
    auto& loop = s.f.loops[1];
    require(s.owner(r) == 1 && s.owner(w) == 1 && !s.done(r) && !s.done(w) && loop.strict_state_->count == 2,
            "held read and G-deferred write of another key in one chain ARMED");
    s.run(w0);
    std::puts("ARMED witness held head with a runnable write of another key behind it");
    std::fflush(stdout);  // a failing witness _Exits: keep its ARMED line
    loop.service_atomic_deferred();
    require(s.done(w) && !s.done(r), "a held head MUST NOT hide a runnable entry of another key");
    s.f.server.strict_iop().hold(p.id(), held_shard, false, s.f.io_id);
    loop.service_atomic_deferred();
    require(s.done(r) && !loop.strict_has_gated() && s.retire(p) == 3, "hold release runs the head");
    std::puts("ARMED strict5poll DEBUG hold: the poll walks past a held head PASS");
}
// The sleep rule. An owner about to sleep registers on its deferred connections; the
// predecessor's completer rings it; awake, it unregisters (busy owners take no messages).
static void strict5poll_sleep_completer() {
    Strict3 s; auto& p = s.client();
    auto a = s.write(p, 0), b = s.write(p, 1); s.run(b);
    const unsigned id = s.owner(b); auto& owner = s.f.loops[id];
    require(id != s.owner(a) && !s.done(b) && owner.strict_has_gated() && !strict5poll_sleeper(p, id),
            "deferred write on a busy, unregistered owner ARMED");
    const auto regs = strict5poll_info(s.f.server, "sleep_registrations");
    const auto rung = strict5poll_info(s.f.server, "wakes_completer");
    require(!s.f.server.ord_prepare_park(id), "an owner whose head must wait may sleep");
    require(strict5poll_sleeper(p, id) && strict5poll_info(s.f.server, "sleep_registrations") == regs + 1,
            "the owner registered on the connection before sleeping");
    std::puts("ARMED witness owner registered as a sleeper; the predecessor completes on another owner");
    std::fflush(stdout);  // a failing witness _Exits: keep its ARMED line
    s.run(a);
    require(owner.strict_wake_.load() && strict5poll_info(s.f.server, "wakes_completer") == rung + 1,
            "the predecessor's completer MUST ring the registered sleeper");
    owner.service_atomic_deferred();
    require(s.done(b) && !strict5poll_sleeper(p, id) && !owner.strict_wake_.load(),
            "the woken owner unregisters and its poll runs the write");
    require(s.retire(p) == 2, "chain retires");
    std::puts("ARMED strict5poll registered sleeper rung by the completer, unregistered when awake PASS");
}
// The pre-sleep re-check finds a predecessor that completed before the registration.
static void strict5poll_sleep_recheck() {
    Strict3 s; auto& p = s.client();
    auto a = s.write(p, 0), b = s.write(p, 1); s.run(b); s.run(a);
    const unsigned id = s.owner(b); auto& owner = s.f.loops[id];
    require(s.done(a) && !s.done(b), "predecessor performed after the deferral ARMED");
    require(s.f.server.ord_prepare_park(id), "the re-check MUST find the runnable head (no sleep)");
    owner.service_atomic_deferred();
    require(s.done(b) && !strict5poll_sleeper(p, id) && s.retire(p) == 2, "the next poll runs it and unregisters");
    std::puts("ARMED strict5poll pre-sleep re-check sees a performed predecessor PASS");
}
// A head whose predecessor is applied above M: the sleeper arms M; the M advance rings it.
static void strict5poll_sleep_m() {
    Strict3 s; auto& p = s.client(); s.pin(0);
    s.f.server.strict_m_hold(true);
    auto a = s.write(p, 0), b = s.write(p, 1); s.run(a); s.run(b);
    const unsigned id = s.owner(b); auto& owner = s.f.loops[id];
    require(s.done(a) && s.op(a).ord_x > s.f.server.atomic_snapshot() && !s.done(b),
            "predecessor applied above held M ARMED");
    require(!s.f.server.ord_prepare_park(id), "an M-gated head may sleep");
    bool armed = false;
    s.f.server.strict_iop().m_waiters().each([&](unsigned w) { armed |= w == id; });
    require(armed, "the sleeping owner armed its M target");
    std::puts("ARMED witness sleeper armed on M above an applied predecessor");
    std::fflush(stdout);  // a failing witness _Exits: keep its ARMED line
    s.f.server.strict_m_hold(false);
    require(owner.strict_wake_.load(), "the M advance MUST ring the sleeper");
    owner.service_atomic_deferred();
    require(s.done(b) && s.retire(p) == 2, "the woken owner's poll runs the M-gated write");
    std::puts("ARMED strict5poll M-gated sleeper rung by the M advance PASS");
}
// A completer that lost the race against an early retirement and a younger write's publication
// publishes late; it must leave the progress word at the younger write.
inline static std::function<void()> strict5poll_hook;
static void strict5poll_hook_call() { strict5poll_hook(); }
static void strict5poll_progress_monotone() {
    Strict3 s; auto& p = s.client();
    auto w1 = s.write(p, 0), w2 = s.write(p, 1), w3 = s.write(p, 2);
    bool armed = false;
    strict5poll_hook = [&] {
        order::test_strict_before_progress = nullptr;
        require(s.done(w1) && (p.strict_progress().load() >> 1) < w1.op_id + 1, "w1 Done, its progress unpublished");
        require(s.retire(p) == 1, "the IO retires w1 first");
        s.run(w2); require(s.done(w2), "w2 passes on the retired predecessor and publishes its progress");
        require((p.strict_progress().load() >> 1) == w2.op_id + 1, "w2's progress published ARMED");
        armed = true;
    };
    order::test_strict_before_progress = strict5poll_hook_call;
    s.run(w1);
    order::test_strict_before_progress = nullptr; strict5poll_hook = {};
    require(armed, "late publication window reached");
    std::puts("ARMED witness w1 publishes its progress after the younger w2 did");
    std::fflush(stdout);  // a failing witness _Exits: keep its ARMED line
    require((p.strict_progress().load() >> 1) == w2.op_id + 1, "a late completer MUST leave the progress word at the younger write");
    s.run(w3); require(s.done(w3) && s.retire(p) == 2, "w3 passes on the published progress");
    std::puts("ARMED strict5poll a late completer leaves the progress word at the younger write PASS");
}
// A read claim on another key makes a neighbour's SET retry. The tail of that
// batch has not reached the gate yet when an older write becomes runnable.
static void strict5poll_retry_suffix() {
    Strict3 s;
    auto& p = s.client();
    auto& neighbour = s.client();
    auto& reader = s.client();
    const auto first = s.write(p, 0), write = s.write(p, 1, "new"), get = s.read(p, 1);
    auto& loop = s.f.loops[s.owner(write)];
    s.run(write);
    require(s.owner(first) != s.owner(write) && loop.strict_has_gated() && !s.done(write),
            "own SET waits for the unscheduled first write");

    const auto& shards = s.f.server.thread(s.owner(write)).shards();
    const auto other = s.f.key(shards.back()->id());
    const auto retry = s.post(neighbour, {Slice("SET"), slice(other), Slice("x")});
    std::atomic<uint64_t> epoch{0};
    std::atomic<bool> aborted{false};
    std::atomic<uint32_t> refs{0};
    require(other != s.keys[1] && s.owner(retry) == s.owner(write) &&
                shards.back()->watch_validate_and_reserve(slice(other), &reader,
                    reader.watch_generation(), &epoch, &epoch, &aborted, &refs, false) &&
                refs.load() == 1, "unrelated owner-local read claim");
    Task batch[] = {retry, get};
    loop.exec_batch(batch, 2);
    require(!loop.xshard_retries_.empty() && loop.ordered_deferred_.size() == 1 &&
                loop.ordered_deferred_.front().client == &p &&
                loop.ordered_deferred_.front().op_id == get.op_id && !s.done(get),
            "retry split the batch immediately before GET");
    s.run(first);
    require(loop.strict_gate_ready(write), "SET ready before the retry drains");
    std::puts("ARMED witness strict gate release with GET in the unexecuted suffix");
    std::fflush(stdout);
    // The real owner-pass order. The reservation may finish after the gate poll.
    loop.service_atomic_deferred();
    epoch.store(s.f.server.atomic_commit());
    loop.service_xshard_retries();
    require(s.done(retry) && !refs.load(), "neighbour finished on retry");
    loop.service_ordered_deferred();
    require(s.done(write) && s.done(get), "gate makes progress before the next inbox batch");
    require(s.reply(get) == "$3\r\nnew\r\n", "GET ran past its own SET at a retry boundary");
    require(s.retire(p) == 3 && s.retire(neighbour) == 1, "both pipelines retire");
    std::puts("ARMED strict5poll retry suffix preserves read-your-writes PASS");
}

static void strict5poll_positive() {
    strict5poll_retry_suffix();
    strict5poll_head_only();
    strict5poll_fifo_order();
    strict5poll_sorted_insert();
    strict5poll_hold_walk();
    strict5poll_sleep_completer();
    strict5poll_sleep_recheck();
    strict5poll_sleep_m();
    strict5poll_progress_monotone();
}
// Witnesses for TOMO_STRICT5POLL_NC_EARLY_RELEASE: owners poll between a successor's deferral
// and its predecessor; the deferred write must not run (MP, 2+2W).
static void strict5poll_nc_early(bool mp, bool w22) {
    if (mp) {
        Strict3 s; auto& w = s.client(); auto& observer = s.client();
        auto a = s.write(w, 0), b = s.write(w, 1);
        s.run(b);
        std::puts("ARMED witness MP: successor deferred; every owner polls before the predecessor runs");
        std::fflush(stdout);  // a failing witness _Exits: keep its ARMED line
        s.pump();
        auto rb = s.read(observer, 1); s.run(rb);
        auto ra = s.read(observer, 0); s.run(ra);
        const bool target = s.reply(rb) == "$1\r\n1\r\n" && s.reply(ra) == "$1\r\n0\r\n";
        require(!target, "MP: a deferred write MUST NOT run before its predecessor is performed");
        s.run(a); s.pump();
        require(s.done(b) && s.retire(w) == 2 && s.retire(observer) == 2, "MP schedule retires");
    }
    if (w22) {
        Strict3 s; auto& p = s.client(); auto& q = s.client();
        auto x1 = s.write(p, 0, "1"), y2 = s.write(p, 1, "2");
        auto y1 = s.write(q, 1, "1"), x2 = s.write(q, 0, "2");
        s.run(y2); s.run(x2);
        std::puts("ARMED witness 2+2W: both successors deferred; every owner polls");
        std::fflush(stdout);  // a failing witness _Exits: keep its ARMED line
        s.pump();
        s.run(x1); s.run(y1); s.pump();
        const bool target = s.value(0) == "$1\r\n1\r\n" && s.value(1) == "$1\r\n1\r\n";
        require(!target, "2+2W: the final state x=1, y=1 is forbidden");
        require(s.retire(p) == 2 && s.retire(q) == 2, "2+2W schedule retires");
    }
    std::printf("ARMED strict5poll-nc-early%s PASS\n", mp && w22 ? "" : mp ? "-mp" : "-22w");
}
// Witness for TOMO_STRICT5POLL_NC_NO_SLEEP_REGISTER: an owner asleep with a deferred write runs
// nothing until rung. Its predecessor completes on another owner; within a bounded wait (1 s)
// the sleeper must have been rung.
static void strict5poll_nc_sleep() {
    Strict3 s; auto& p = s.client();
    auto a = s.write(p, 0), b = s.write(p, 1); s.run(b);
    const unsigned id = s.owner(b); auto& owner = s.f.loops[id];
    require(!s.f.server.ord_prepare_park(id), "owner with an unready head goes to sleep");
    std::puts("ARMED witness owner asleep with a deferred write; its predecessor completes elsewhere");
    std::fflush(stdout);  // a failing witness _Exits: keep its ARMED line
    s.run(a);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!owner.strict_wake_.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    require(owner.strict_wake_.load(),
            "liveness: a sleeping owner MUST be rung by its predecessor's completion within 1 s");
    owner.service_atomic_deferred();
    require(s.done(b) && s.retire(p) == 2, "the rung owner runs the write");
    std::puts("ARMED strict5poll-nc-sleep PASS");
}
static void strict5poll_all(const std::string& row) {
    if (row == "strict5poll") strict5poll_positive();
    else if (row == "strict5poll-nc-early") strict5poll_nc_early(true, true);
    else if (row == "strict5poll-nc-early-mp") strict5poll_nc_early(true, false);
    else if (row == "strict5poll-nc-early-22w") strict5poll_nc_early(false, true);
    else if (row == "strict5poll-nc-sleep") strict5poll_nc_sleep();
    else require(false, "unknown strict5poll row");
}
#else
static void strict5poll_all(const std::string&) {
    require(false, "strict5poll rows need the strict build");
}
#endif
