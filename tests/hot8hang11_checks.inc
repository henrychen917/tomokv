// Included in CoreConcurrencyTest after collapse11_checks.inc.
// hot8hang11 (TomoKV 1.1 stabilization): the permanent hang of pipelined MULTI/MSET/EXEC beside
// bare atomic MSET on a few keys (collapse11 section 1.9; v1.0 and 1.1). Every step is a
// production-order owner pass. The only test hook is DEBUG TXN-PLACE-DEFER (a two-shard EXEC's lead
// fragment places its claims at once, the other waits for the deadline); its deadlines are the only
// wall-clock input (E 1 s, F 3 s), and every precondition is asserted before E's deadline expires,
// so a slow host fails loudly instead of passing vacuously.
//
// The cycle, on owner A (shard a, key ka) and owner B (shard b, key kb), writer connection W:
//  1. A foreign EXEC E holds its unit claim on ka (placed, its other fragment not yet placed).
//     W pipelines G0 (MSET on two other shards: an atomic group in flight, so the IO stamps the
//     owner hazard on everything after it), G1 = MSET ka . kb ., G2 = MSET ka . kb .
//     G1's part on a is refused by E's claim (txn_scatter_write_ready raises TxnBlindNote and
//     parks it); G1's part on b installs; G2's part on a parks behind G1's
//     (has_parked_predecessor); G2's part on b parks behind G1's undecided b record
//     (atomic_has_own_undecided).
//  2. service_atomic_deferred polls W's oldest parked op, G1's part on a; it is refused again and
//     re-parks at the FIFO tail, behind G2's part.
//  3. E releases its claim. The next service_txn_boundary (here: the fast multi-retry loop, before
//     the next fast waiter F, a second foreign EXEC on owner A) removes EVERY markless task from
//     atomic_deferred_ -- bare atomic group parts are markless -- and executes them in FIFO order:
//     G2's part first. Its predecessor G1 is out of the parked index (it sits in the same batch),
//     so has_parked_predecessor is false; G1 has no record on a yet: G2 INSTALLS on a ahead of G1.
//  4. G1's part on a now meets G2's undecided record on ka (age-blind own-undecided check) and
//     parks; G2's part on b still waits for G1's undecided record on kb. G1 waits for G2 and G2
//     for G1: neither decides, the connection never gets another reply, and every later unit of W
//     and every EXEC that blind-scans ka or kb waits behind them. No timeout ends it.
//
// Asserts: all commands complete, replies in order, final values in program order (ka = kb = G2's),
// no apply window left open. 2s and 1s fixtures, 1 and 16 databases.
template <bool Fused>
static void hot8hang11_cycle(unsigned databases) {
    const char* mode = Fused ? "1s" : "2s";
    Fixture<Fused> f(false, 8, 16, databases, 6, false, -1, 1);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "hot8hang11 default ACL");
    Client w(-1), e(-1), x(-1);
    f.client(w);
    f.client(e);
    f.client(x);
    e.set_id(2);
    x.set_id(3);
    const uint32_t A = f.source, B = f.destination;
    auto& a_shards = f.server.thread(A).shards();
    auto& b_shards = f.server.thread(B).shards();
    require(a_shards.size() >= 2 && b_shards.size() >= 2, "two shards on each of owners A and B");
    const int32_t sa = a_shards[0]->id(), sd = a_shards[1]->id();
    const int32_t sb = b_shards[0]->id(), sc = b_shards[1]->id();
    // F's second key and G0's two keys: shards outside {a, b, c, d}, owners other than A.
    std::vector<int32_t> spare;
    for (uint32_t s = 0; s < f.server.nshards(); ++s) {
        const int32_t sid = static_cast<int32_t>(s);
        if (sid != sa && sid != sb && sid != sc && sid != sd && f.server.worker_of_shard(sid) != A)
            spare.push_back(sid);
    }
    require(spare.size() >= 3, "three spare shards off owner A");
    const std::string ka = f.key(sa), kb = f.key(sb), kc = f.key(sc), kd = f.key(sd);
    const std::string ke = f.key(spare[0]), kz1 = f.key(spare[1]), kz2 = f.key(spare[2]);

    auto post = [&](Client& client, const Task& task) {
        const int32_t shard = task.shard >= 0 ? task.shard : client.rob().at(task.op_id).shard;
        require(f.server.thread(f.server.worker_of_shard(shard))
                    .post_task_quiet(f.io_id, task, f.io.self_->sig()),
                "post owner work");
    };
    // One owner pass in the production order (ex_loop.h: split run() and the fused pass).
    auto pass = [&](uint32_t tid) {
        auto& loop = f.loops[tid];
        loop.service_multi_retries();
        loop.service_atomic_deferred();
        loop.service_xshard_retries();
        if (loop.xshard_retries_.empty()) loop.service_ordered_deferred();
        if (loop.xshard_retries_.empty() && loop.ordered_deferred_.empty()) loop.drain_tasks(true);
        loop.flush_xshard_commits();
    };
    auto pump_all = [&] {
        for (auto tid : f.server.placement().ex_threads()) pass(tid);
        multi_owner_pass_entry(f.io);
    };
    // The IO stamps the owner hazard on every op parsed while the connection has an atomic group
    // in flight (io_loop.h, phase 6), before the op's own group is counted.
    uint64_t last_id = 0;
    auto scatter = [&](std::initializer_list<Slice> args) -> Op& {
        Op& op = prepare(w, args, f.server);
        if (w.has_atomic_group_io()) op.mark_atomic_hazard();
        const uint64_t id = w.rob().dispatch_id();
        last_id = id;
        ScatterDispatch dispatch;
        require(xshard_prepare(f.server, op, f.io.scatter_pool_, f.io_id, w.id(), dispatch, false,
                               &w) == ScatterPrepare::Ready &&
                    dispatch.nshards == 2 && dispatch.atomic_write,
                "an atomic two-shard MSET group");
        op.attach_scatter_state(dispatch.state);
        w.atomic_group_started();
        w.rob().publish();
        for (uint32_t i = 0; i < dispatch.nshards; ++i)
            post(w, Task{&w, id, xshard_dispatch_shard(dispatch, i), dispatch.state});
        return op;
    };
    auto txn = [&](Client& client, std::initializer_list<Slice> args) -> Op& {
        auto* op = client.rob().acquire<false>();
        require(op != nullptr, "transaction ROB slot");
        for (auto arg : args) require(op->push_arg(arg), "transaction argument");
        op->spec = command_lookup(op->arg(0));
        require(multi_dispatch_entry(f.io, client, *op, 0), "transaction dispatch");
        return *op;
    };
    // A foreign EXEC whose lead fragment places its claims at once while the other fragment waits
    // for DEBUG TXN-PLACE-DEFER's deadline (multi.inc, execute_watch_phase).
    Op* exec_op = nullptr;
    auto held_exec = [&](Client& client, const std::string& lead, const std::string& other,
                         const char* value, uint32_t hold_us) -> MultiExecState* {
        f.server.set_debug_txn_place_defer(hold_us);
        txn(client, {Slice("MULTI")});
        txn(client, {Slice("MSET"), slice(lead), Slice(value), slice(other), Slice(value)});
        Op& exec = txn(client, {Slice("EXEC")});
        exec_op = &exec;
        auto* state = static_cast<MultiExecState*>(exec.multi_state());
        require(state && multi_dispatch_count(state) == 2 && !f.server.take_debug_txn_place_defer(),
                "a two-shard EXEC took the placement deadline");
        return state;
    };
    // A placed EXEC fragment holds unit claims on its shard (Shard::watch_place_unit).
    auto placed = [&](int32_t sid) { return f.server.shard(sid).has_watches(); };
    const uint64_t began = now_ns();

    // 1. E holds its claim on ka; F (lead fragment on d, also owner A) waits behind it in owner
    //    A's fast multi-retry list.
    MultiExecState* es = held_exec(e, ka, kc, "e", 1'000'000);
    Op& e_exec = *exec_op;
    require(multi_dispatch_shard(es, 0) == sa, "E's lead fragment is ka's");
    for (unsigned i = 0; i < 8 && !placed(sa); ++i) pump_all();
    require(placed(sa) && !placed(sc), "E holds its claim on ka; its kc fragment waits");
    MultiExecState* fs = held_exec(x, kd, ke, "f", 3'000'000);
    Op& f_exec = *exec_op;
    require(multi_dispatch_shard(fs, 0) == sd, "F's lead fragment is kd's");
    for (unsigned i = 0; i < 8 && !placed(sd); ++i) pump_all();
    require(placed(sd) && !placed(spare[0]), "F holds its claim on kd; its other fragment waits");
    auto& owner = f.loops[A];
    auto tagged = [](MultiExecState* state) {
        return reinterpret_cast<ScatterState*>(reinterpret_cast<uintptr_t>(state) | 1u);
    };
    const auto* fast = owner.multi_retries_.fast_head;
    require(fast && fast->task.scatter == tagged(es) && fast->next &&
                fast->next->task.scatter == tagged(fs),
            "owner A's fast multi-retry list is E then F");

    // 2. W: G0 (hazard source), G1, G2. G1 is refused on a by E's claim; G2 parks behind it.
    Op& g0 = scatter({Slice("MSET"), slice(kz1), Slice("z"), slice(kz2), Slice("z")});
    Op& g1 = scatter({Slice("MSET"), slice(ka), Slice("g1"), slice(kb), Slice("g1")});
    Op& g2 = scatter({Slice("MSET"), slice(ka), Slice("g2"), slice(kb), Slice("g2")});
    const uint64_t g2_id = last_id;
    require(g1.atomic_hazard() && g2.atomic_hazard(), "G1 and G2 carry the owner hazard");
    for (unsigned i = 0; i < 4; ++i) pump_all();
    require(g1.state.load() != OpState::Done && g2.state.load() != OpState::Done &&
                f.server.shard(sb).store().atomic_has_records() &&
                !f.server.shard(sa).store().atomic_has_records(),
            "G1 installed on kb only; G1 and G2 wait on ka behind E's claim");
    // The FIFO is not program order: the oldest-op poll re-parked G1's part behind G2's.
    {
        auto it = owner.atomic_deferred_.begin();
        while (it != owner.atomic_deferred_.end() && it->client != &w) ++it;
        require(it != owner.atomic_deferred_.end() && it->op_id == g2_id,
                "W's first parked task on owner A is G2's part (FIFO order after a re-park)");
    }

    require(now_ns() - began < 900'000'000ull && placed(sa) && !placed(sc) && !placed(spare[0]),
            "every precondition held inside E's placement window (host too slow otherwise)");
    // 3. E's deadline expires: its kc fragment places, E executes, decides and releases ka inside
    //    owner A's fast multi-retry loop, with F still waiting behind it. F stays held.
    while (e_exec.state.load() != OpState::Done && now_ns() - began < 2'500'000'000ull) pump_all();
    require(e_exec.state.load() == OpState::Done && f_exec.state.load() != OpState::Done &&
                !placed(spare[0]),
            "E committed (ka released) while F still waits behind it");
    unsigned passes = 0;
    for (; passes < 2000 && (g1.state.load() != OpState::Done || g2.state.load() != OpState::Done ||
                             g0.state.load() != OpState::Done);
         ++passes)
        pump_all();
    if (g1.state.load() != OpState::Done || g2.state.load() != OpState::Done) {
        std::fprintf(stderr,
                     "hot8hang11 %s db%u: after %u passes G1 done=%d G2 done=%d ka records=%u "
                     "kb records=%u owner A parked=%zu owner B parked=%zu apply_inflight=%llu\n",
                     mode, databases, passes, g1.state.load() == OpState::Done,
                     g2.state.load() == OpState::Done,
                     f.server.shard(sa).store().atomic_live_records(),
                     f.server.shard(sb).store().atomic_live_records(),
                     owner.atomic_deferred_.size(), f.loops[B].atomic_deferred_.size(),
                     static_cast<unsigned long long>(f.server.atomic_apply_inflight()));
        require(false,
                "same-connection MSET cycle: the boundary service ran G2's ka part ahead of G1's, "
                "G1 waits for G2's undecided ka record and G2 for G1's undecided kb record");
    }
    // 4. F's deadline expires; F places and completes.
    while ((f_exec.state.load() != OpState::Done || f.server.atomic_apply_inflight() != 0) &&
           now_ns() - began < 10'000'000'000ull)
        pump_all();
    require(f_exec.state.load() == OpState::Done, "F commits after its deadline");
    require(f.server.atomic_apply_inflight() == 0, "no apply window left open");
    std::string w_replies, e_replies, x_replies;
    auto retire = [&](Client& client, std::string& out) {
        client.rob().drain([&](Op& done) {
            if (done.has_scatter_state())
                xshard_retire(f.server, *f.io.self_, f.io.ring_, client, done, f.io.scatter_pool_,
                              f.io_id, nullptr, nullptr, nullptr);
            else if (done.has_multi_state())
                multi_retire_entry(f.io, client, done);
            out.append(done.reply.data(), done.reply.size());
        });
    };
    retire(w, w_replies);
    retire(e, e_replies);
    retire(x, x_replies);
    require(w_replies == "+OK\r\n+OK\r\n+OK\r\n", "G0, G1, G2 acknowledged in order");
    require(e_replies == "+OK\r\n+QUEUED\r\n*1\r\n+OK\r\n" &&
                x_replies == "+OK\r\n+QUEUED\r\n*1\r\n+OK\r\n",
            "both foreign EXECs commit");
    // Program order: E's ka write precedes G1's (E held ka before G1 arrived), G1 precedes G2.
    Client r(-1);
    f.client(r);
    r.set_id(4);
    std::string values;
    for (const std::string* key : {&ka, &kb, &kc, &kd, &ke, &kz1}) {
        Op& op = prepare(r, {Slice("GET"), slice(*key)}, f.server);
        const uint64_t id = r.rob().dispatch_id();
        r.rob().publish();
        post(r, Task{&r, id, -1, nullptr});
        for (unsigned i = 0; i < 100 && op.state.load() != OpState::Done; ++i) pump_all();
        require(op.state.load() == OpState::Done, "final-value GET completes");
        r.rob().drain([&](Op& done) { values.append(done.reply.data(), done.reply.size()); });
    }
    if (values != "$2\r\ng2\r\n$2\r\ng2\r\n$1\r\ne\r\n$1\r\nf\r\n$1\r\nf\r\n$1\r\nz\r\n") {
        std::fprintf(stderr, "hot8hang11 %s db%u final values=%s\n", mode, databases,
                     values.c_str());
        require(false, "final values contradict the connection's program order");
    }
    multi_owner_reap_entry(f.io);
    for (unsigned pass = 0; pass < 100; ++pass) {
        for (auto tid : f.server.placement().ex_threads()) {
            f.loops[tid].service_multi_retries();
            f.loops[tid].atomic_cleanup_cycle(256);
        }
        multi_owner_reap_entry(f.io);
    }
    for (unsigned shard = 0; shard < f.server.nshards(); ++shard)
        f.server.shard(shard).store().atomic_shutdown_release_records();
    f.io.scatter_pool_.reap_deferred();
    for (Client* client : {&w, &e, &x, &r}) {
        script_window_forget(f.server, f.io_id, *client);
        f.server.thread(f.io_id).release_wb_slot(client->wb_slot());
    }
    acl_shutdown();
    command_bind_server(nullptr);
    std::printf("ARMED hot8hang11 cycle %s db%u passes=%u\n", mode, databases, passes);
}
