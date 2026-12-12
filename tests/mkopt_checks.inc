// MKOPT (prototype A, lean optimistic strict MGET) forced owner schedules. Included by
// atomic_survivors_unit.cc after strict4mk_checks.inc; built as a strict fixture
// (tests/strictplumb_fixture.mk). No server boots: round 1 runs each
// owner fragment through the production xshard_execute, the mutation lands between round 1 and
// round 2, and round 2 is the production strict_lean_remote_check / owner validation /
// strict_lean_round2 driver.
#if TOMO_STRICT_BUILD
namespace mkopt {
// MKOPT3 (fixture only): ScatterRun's destructor drains `remaining` of EVERY owner slot, but only
// the participants' slots are constructed (initialize_owner_completion); a non-participant slot
// keeps whatever the allocation held (ASAN fills fresh blocks with 0xbe: billions of drain steps).
// Zero those slots before a ScatterRun is destroyed.
static void scatter_run_quiesce(ScatterRun& run) {
    ScatterState& state = *run.state;
    if (!state.owner_record_refs) return;
    bool participant[kMaxThreads] = {};
    for (uint32_t g = 0; g < state.nsub; ++g)
        participant[state.server->executor_slot(state.server->worker_of_shard(state.groups[g].shard))] = true;
    for (uint32_t i = 0; i < state.owner_slots && i < kMaxThreads; ++i)
        if (!participant[i]) state.owner_record_refs[i].remaining = 0;
}
struct LeanRun {
    Server& server;
    Client client{-1};
    Request request;
    ScatterArenaPool pool;
    ScatterState* state = nullptr;
    LeanRun(Server& s, std::vector<std::string> args) : server(s), request(std::move(args)) {
        client.set_id(4242);
        ScatterDispatch dispatch;
        order::strict_lean_request = true;
        const auto prepared =
            xshard_prepare(server, request.op, pool, 0, client.id(), dispatch, false, &client);
        order::strict_lean_request = false;
        require(prepared == ScatterPrepare::Ready && dispatch.state && dispatch.state->strict_lean != nullptr,
                "lean strict reader prepared ARMED");
        state = dispatch.state;
        // Item 3: an optimistic attempt holds no per-IO cut slot.
        require(state->snapshot == UINT64_MAX && !state->snapshot_registered,
                "lean attempt registered no snapshot cut ARMED");
        state->strict_lean->client = &client;
        state->strict_lean->op = 0;
        state->strict_lean->attempt = 1;
    }
    // Round 1: every group, as its owner would run it.
    void gather() {
        for (uint32_t g = 0; g < state->nsub; ++g) {
            const int s = state->groups[g].shard;
            server.shard(s).set_cached_now_ms(now_realtime_ms(), 0);
            require(xshard_execute(Task{&client, 0, s, state}, server.shard(s), request.op,
                                   server.worker_of_shard(s)) == ScatterTaskResult::Complete,
                    "lean fragment completed");
        }
    }
    bool remote() {
        int64_t instant = 0;
        return strict_lean_remote_check(*state, instant);
    }
    bool owner_check(uint32_t g) const { return state->strict_lean->groups[g].owner_check != 0; }
    uint32_t group_of(const std::string& key) const {
        const int s = sid(server, key);
        for (uint32_t g = 0; g < state->nsub; ++g)
            if (state->groups[g].shard == s) return g;
        require(false, "key's group");
        return 0;
    }
    // The owner validation wave for the groups that need it (production fragment body).
    bool owner_validate() {
        state->strict_lean->failed.store(false);
        state->strict_lean->wave = 1;
        state->now_cut_ms = now_realtime_ms();
        for (uint32_t g = 0; g < state->nsub; ++g) {
            if (!owner_check(g)) continue;
            const int s = state->groups[g].shard;
            require(xshard_execute(Task{&client, 0, s, state}, server.shard(s), request.op,
                                   server.worker_of_shard(s)) == ScatterTaskResult::Complete,
                    "lean validation fragment completed");
        }
        state->strict_lean->wave = 0;
        return !state->strict_lean->failed.load();
    }
    std::string value(uint32_t pos) const {
        const ValueSlot& slot = state->values[pos];
        if (slot.kind == ValueKind::Nil) return "(nil)";
        return std::string(slot.kind == ValueKind::Inline ? slot.small : slot.ptr, slot.len);
    }
    ~LeanRun() {
        strict_lean_reset_values(*state);
        xshard_destroy(state, pool, 0);
        pool.reap_deferred();
    }
};

static std::string key_apart(Server& server, int target, const char* prefix,
                             const std::vector<std::string>& avoid) {
    for (unsigned i = 0; i < 100000; i++) {
        std::string key = std::string(prefix) + std::to_string(i);
        if (sid(server, key) != target) continue;
        bool apart = true;
        for (const auto& other : avoid)
            apart &= order::KeyMarks::index(FlatStore::hash_key(slice(key))) !=
                     order::KeyMarks::index(FlatStore::hash_key(slice(other)));
        if (apart) return key;
    }
    require(false, "find a key on the required shard and bucket");
    return {};
}

// No false invalidation: unrelated commits, maintenance, other readers, TTL keys elsewhere.
static void no_false_invalidation(Server& server) {
    const auto a = key_on(server, 0, "mk-false-a-");
    const auto b = key_on(server, 1, "mk-false-b-");
    const auto c = key_apart(server, 0, "mk-false-c-", {a});
    const auto t = key_apart(server, 0, "mk-false-ttl-", {a, c});
    require(local(server, {"SET", a, "0"}) == "+OK\r\n" && local(server, {"SET", b, "0"}) == "+OK\r\n" &&
            local(server, {"SET", c, "0"}) == "+OK\r\n", "seed");
    const auto ttl_at = now_realtime_ms() + 5;
    require(local(server, {"SET", t, "0"}) == "+OK\r\n" &&
            local(server, {"PEXPIREAT", t, std::to_string(ttl_at)}) == ":1\r\n", "TTL key elsewhere");
    LeanRun run(server, {"MGET", a, b});
    run.gather();
    require(run.state->nsub == 2 && !run.owner_check(0) && !run.owner_check(1),
            "two in-place groups: remote check applies ARMED");
    const auto m_before = server.atomic_snapshot();
    require(local(server, {"SET", c, "1"}) == "+OK\r\n", "unrelated write on the shard");
    server.atomic_commit_publish(server.atomic_commit_reserve());
    require(server.atomic_snapshot() > m_before, "unrelated commit advanced M ARMED");
    for (int i = 0; i < 8; ++i) server.shard(0).set_cached_now_ms(now_realtime_ms(), 0);
    (void)xshard_cleanup_shard(server, server.shard(0), 256);
    (void)server.shard(0).store().active_expire(64);
    {
        LeanRun other(server, {"MGET", a, b});
        other.gather();
        require(other.remote(), "a concurrent lean reader validates");
        order::LookupReadScope reads(true);
        require(local(server, {"GET", a}) == "$1\r\n0\r\n", "plain owner reader");
    }
    while (now_realtime_ms() <= ttl_at + 2) __builtin_ia32_pause();
    server.shard(0).set_cached_now_ms(now_realtime_ms(), 0);
    (void)server.shard(0).store().active_expire(64);
    std::puts("ARMED mkopt-false unrelated-commits polls-maintenance other-readers ttl-elsewhere");
    require(run.remote(),
            "unrelated commits, maintenance, readers and TTL keys elsewhere MUST NOT invalidate");
    require(run.value(0) == "0" && run.value(1) == "0", "values copied at collect time ARMED");
    release_records(server);
    std::puts("ARMED mkopt-false PASS");
}

// True invalidation: every change kind of an observed key between round 1 and round 2 is seen by
// the remote mark check (in-place keys) or by the owner validation wave (versioned keys).
static void true_invalidation(Server& server, const std::string& only) {
    auto& shard = server.shard(0);
    auto& store = shard.store();
    const auto other = key_on(server, 1, "mk-true-other-");
    require(local(server, {"SET", other, "x"}) == "+OK\r\n", "second shard seed");
    unsigned armed = 0;
    const auto run_case = [&](const char* name, const std::string& key, auto&& seed, auto&& change) {
        if (!only.empty() && only != name) return;
        seed();
        LeanRun run(server, {"MGET", key, other});
        run.gather();
        const uint32_t g = run.group_of(key);
        const bool versioned = run.owner_check(g);
        change(run);
        const bool rejected = versioned ? !run.owner_validate() : !run.remote();
        std::printf("ARMED mkopt-true %s route=%s rejected=%d\n", name,
                    versioned ? "owner" : "remote", int(rejected));
        require(rejected, (std::string(name) + " MUST invalidate the lean attempt").c_str());
        ++armed;
    };
    const auto k = [&](const char* tag) {
        return key_on(server, 0, (std::string("mk-true-") + tag + "-").c_str());
    };
    {
        const auto key = k("evict");
        run_case("eviction", key,
            [&] {
                require(store.size() == 0, "eviction shard empty");
                require(local(server, {"SET", key, std::string(256, 'v')}) == "+OK\r\n", "seed");
            },
            [&](LeanRun&) {
                store.configure_maxmemory(true, store.accounted_bytes(), MaxmemoryPolicy::AllKeysRandom, 64);
                const auto evictor = key_apart(server, 0, "mk-true-evictor-", {key});
                (void)local(server, {"SET", evictor, std::string(256, 'w')});
                store.configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction, 5);
                order::LookupReadScope reads;
                require(!store.find_resident(FlatStore::hash_key(slice(key)), slice(key)),
                        "observed key evicted ARMED");
                (void)local(server, {"DEL", evictor});
            });
    }
    {
        const auto key = k("overwrite");
        run_case("overwrite", key, [&] { require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed"); },
            [&](LeanRun&) { require(local(server, {"SET", key, "1"}) == "+OK\r\n", "overwrite"); });
    }
    {
        const auto key = k("inplace");
        run_case("inplace", key, [&] { require(local(server, {"SET", key, "abc"}) == "+OK\r\n", "seed"); },
            [&](LeanRun& run) {
                require(local(server, {"SETRANGE", key, "0", "x"}) == ":3\r\n", "in-place edit");
                order::LookupReadScope reads;
                const auto now = reinterpret_cast<uintptr_t>(
                    store.find(FlatStore::hash_key(slice(key)), slice(key)));
                std::printf("ARMED mkopt-true inplace same-object=%d\n",
                            int(now == run.state->strict_lean->keys[0].value));
            });
    }
    {
        const auto key = k("delete");
        run_case("delete", key, [&] { require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed"); },
            [&](LeanRun&) { require(local(server, {"DEL", key}) == ":1\r\n", "delete"); });
    }
    {
        const auto key = k("aba");
        run_case("delete-recreate", key, [&] { require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed"); },
            [&](LeanRun& run) {
                require(local(server, {"DEL", key}) == ":1\r\n" &&
                        local(server, {"SET", key, "0"}) == "+OK\r\n", "delete and recreate (ABA)");
                order::LookupReadScope reads;
                const auto now = reinterpret_cast<uintptr_t>(
                    store.find(FlatStore::hash_key(slice(key)), slice(key)));
                std::printf("ARMED mkopt-true aba same-value same-address=%d\n",
                            int(now == run.state->strict_lean->keys[0].value));
            });
    }
    {
        const auto key = k("create");
        run_case("absent-create", key, [&] { (void)local(server, {"DEL", key}); },
            [&](LeanRun&) { require(local(server, {"SET", key, "1"}) == "+OK\r\n", "create"); });
    }
    {
        const auto key = k("ttl");
        run_case("ttl-change", key, [&] { require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed"); },
            [&](LeanRun&) { require(local(server, {"PEXPIRE", key, "100000"}) == ":1\r\n", "TTL set"); });
    }
    // Expiry: a deadline crossed with no reap (time only), and reaps on each path.
    for (const char* path : {"expiry-time", "expiry-lazy", "expiry-active", "expiry-probe"}) {
        const auto key = k(path);
        int64_t at = 0;
        run_case(path, key,
            [&] {
                at = now_realtime_ms() + 30;
                require(local(server, {"SET", key, "0"}) == "+OK\r\n" &&
                        local(server, {"PEXPIREAT", key, std::to_string(at)}) == ":1\r\n", "TTL seed");
            },
            [&](LeanRun& run) {
                require(run.state->strict_lean->keys[0].deadline == at, "deadline recorded in round 1 ARMED");
                while (now_realtime_ms() <= at + 2) __builtin_ia32_pause();
                shard.set_cached_now_ms(now_realtime_ms(), 0);
                if (std::string(path) == "expiry-time") return;  // no physical change at all
                const auto size = store.size();
                const auto hash = FlatStore::hash_key(slice(key));
                if (std::string(path) == "expiry-lazy")
                    require(local(server, {"GET", key}) == "$-1\r\n", "lazy reap");
                else if (std::string(path) == "expiry-active")
                    (void)store.active_expire(64);
                else
                    (void)store.find(hash, slice(key));  // the blocking-probe primitive
                (void)size;
                order::LookupReadScope reads;
                require(!store.find_resident(hash, slice(key)),
                        "the observed key was physically reaped ARMED");
            });
    }
    {
        const auto key = k("flush");
        run_case("flush", key, [&] { require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed"); },
            [&](LeanRun&) { store.clear(); });
    }
    {
        const auto key = k("epoch");
        run_case("swapdb-epoch", key, [&] { require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed"); },
            [&](LeanRun&) { store.strict_mark_epoch(); });
    }
    {
        // A decided version above the cut becomes visible when M covers it, without any physical
        // change. MKOPT3 item 4: its group takes the remote check bounded by the version's ticket
        // (the key's horizon), which rejects once M reaches it (prototype A: owner validation).
        const auto key = k("reveal");
        uint64_t held = 0;
        run_case("versioned-reveal", key,
            [&] {
                require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed");
                require(store.atomic_script_pin(FlatStore::hash_key(slice(key)), slice(key)), "retained versions");
                held = server.atomic_commit_reserve();
                require(local(server, {"SET", key, "1"}) == "+OK\r\n", "candidate above M installed");
                require(server.atomic_snapshot() < server.atomic_commit_drawn(), "M gap ARMED");
            },
            [&](LeanRun& run) {
                const uint32_t g = run.group_of(key);
                const uint64_t horizon = run.state->strict_lean->keys[0].horizon;
                std::printf("ARMED mkopt-true versioned-reveal horizon=%llu m=%llu route=%s\n",
                            static_cast<unsigned long long>(horizon),
                            static_cast<unsigned long long>(server.atomic_snapshot()),
                            run.owner_check(g) ? "owner" : "remote");
                require(!run.owner_check(g) && horizon != UINT64_MAX &&
                            horizon > server.atomic_snapshot(),
                        "a decided version above the cut MUST record its ticket as the key's horizon");
                require(run.remote(), "while M is below the horizon the remote check accepts ARMED");
                require(run.value(0) == "0", "the old version was read under the old M ARMED");
                const auto mark = store.strict_key_mark(FlatStore::hash_key(slice(key)));
                server.atomic_commit_publish(held);
                store.atomic_script_unpin(FlatStore::hash_key(slice(key)), slice(key));
                require(store.strict_key_mark(FlatStore::hash_key(slice(key))) == mark,
                        "the reveal changed no mark (only M moved) ARMED");
                require(server.atomic_snapshot() >= horizon, "M covers the horizon ARMED");
            });
    }
    {
        // MKOPT3 item 4: an undecided version (a group candidate installed, its group not yet
        // decided) may be decided at any ticket above the cut: its group keeps the owner wave.
        const auto key = k("undecided");
        const auto peer = key_on(server, 1, "mk-true-undecided-peer-");
        std::unique_ptr<ScatterRun> writer;
        run_case("versioned-undecided", key,
            [&] {
                require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed");
                writer = std::make_unique<ScatterRun>(
                    server, std::vector<std::string>{"MSET", key, "1", peer, "1"});
                require(xshard_execute(Task{&writer->client, 0, 0, writer->state}, server.shard(0),
                                       writer->request.op, server.worker_of_shard(0)) ==
                            ScatterTaskResult::Complete,
                        "the group's candidate installed on the key's shard");
                require(writer->state->epoch.load() == 0, "the writer group is undecided ARMED");
            },
            [&](LeanRun& run) {
                const uint32_t g = run.group_of(key);
                require(run.owner_check(g), "an undecided version MUST route its group to owner validation");
                require(run.value(0) == "0", "the undecided candidate was invisible ARMED");
                const auto mark = store.strict_key_mark(FlatStore::hash_key(slice(key)));
                require(xshard_execute(Task{&writer->client, 0, 1, writer->state}, server.shard(1),
                                       writer->request.op, server.worker_of_shard(1)) ==
                            ScatterTaskResult::Complete,
                        "the group's other candidate installed");
                (void)server.atomic_commit_group(writer->state->epoch);  // decided, M covers it
                require(store.strict_key_mark(FlatStore::hash_key(slice(key))) == mark,
                        "the decision changed no mark of the key (only its epoch word and M) ARMED");
                std::printf("ARMED mkopt-true versioned-undecided remote-alone-accepts=%d\n",
                            int(run.remote()));
            });
        if (writer) scatter_run_quiesce(*writer);
        writer.reset();
    }
    release_records(server);
    std::printf("ARMED mkopt-true%s%s cases=%u PASS\n", only.empty() ? "" : " ", only.c_str(), armed);
}

// Round 2 driver: a conflicting change retries once (attempt 2 reads the new value and is
// accepted); a second conflict hands the frame to the IO's claim fallback; one shard: no check.
static void round2(Server& server) {
    for (unsigned tid = 0; tid < server.nthreads(); ++tid)
        require(server.thread(tid).init_task_inbox_local_fused(), "owner inbox initialized");
    Ring ring;
    const auto a = key_on(server, 0, "mk-r2-a-");
    const auto b = key_on(server, 1, "mk-r2-b-");
    require(local(server, {"SET", a, "0"}) == "+OK\r\n" && local(server, {"SET", b, "0"}) == "+OK\r\n", "seed");
    auto drain = [&](LeanRun& run) {
        std::vector<Task> tasks;
        for (unsigned tid = 0; tid < server.nthreads(); ++tid)
            server.thread(tid).drain_tasks([&](const Task& task) { tasks.push_back(task); });
        for (const Task& task : tasks) {
            server.shard(task.shard).set_cached_now_ms(now_realtime_ms(), 0);
            require(xshard_execute(task, server.shard(task.shard), run.request.op,
                                   server.worker_of_shard(task.shard)) == ScatterTaskResult::Complete,
                    "reposted fragment completed");
        }
        return tasks.size();
    };
    {
        LeanRun run(server, {"MGET", a, b});
        run.gather();
        require(local(server, {"SET", a, "1"}) == "+OK\r\n", "a changes between the rounds");
        const auto step = strict_lean_round2<false>(server, server.thread(0), ring, *run.state);
        require(step == StrictLeanStep::Waiting && run.state->strict_lean->attempt == 2,
                "a detected change MUST retry the whole wave");
        require(drain(run) == 2, "attempt 2 reposted both groups ARMED");
        require(strict_lean_round2<false>(server, server.thread(0), ring, *run.state) ==
                    StrictLeanStep::Accept,
                "attempt 2 with no further change is accepted");
        require(run.value(0) == "1" && run.value(1) == "0", "attempt 2 returned the new value ARMED");
        std::puts("ARMED mkopt-round2 retry-accept");
    }
    {
        // MKOPT3 item 2: kLeanAttempts optimistic attempts, then the claim fallback.
        LeanRun run(server, {"MGET", a, b});
        run.gather();
        for (unsigned conflict = 1; conflict < order::kLeanAttempts; ++conflict) {
            require(local(server, {"SET", b, std::to_string(conflict + 1)}) == "+OK\r\n", "conflict");
            require(strict_lean_round2<false>(server, server.thread(0), ring, *run.state) ==
                        StrictLeanStep::Waiting, "a conflict before the last attempt retries");
            require(run.state->strict_lean->attempt == conflict + 1 &&
                        server.multi_retry_lane(0).head.load() == nullptr,
                    "a failed attempt before the last one MUST retry, not hand off");
            require(drain(run) == 2, "the next attempt posted both groups");
        }
        std::printf("ARMED mkopt-round2 attempts=%u\n", unsigned(run.state->strict_lean->attempt));
        require(local(server, {"SET", b, "9"}) == "+OK\r\n", "conflict on the last attempt");
        require(strict_lean_round2<false>(server, server.thread(0), ring, *run.state) ==
                    StrictLeanStep::Waiting, "the last conflict hands off");
        require(server.multi_retry_lane(0).head.exchange(nullptr) == &run.state->strict_lean->node &&
                    run.state->strict_lean->node.kind == MultiRetryNode::Kind::StrictLean,
                "kLeanAttempts failed attempts MUST hand the frame to the claim fallback exactly once");
        require(drain(run) == 0, "the hand-off posted no owner task ARMED");
        std::puts("ARMED mkopt-round2 fallback-handoff");
    }
    {
        const auto c = key_apart(server, 0, "mk-r2-c-", {a});
        require(local(server, {"SET", c, "0"}) == "+OK\r\n", "seed c");
        LeanRun run(server, {"MGET", a, c});
        require(run.state->nsub == 1, "one shard group ARMED");
        run.gather();
        require(local(server, {"SET", a, "9"}) == "+OK\r\n", "a change after the one owner step");
        require(strict_lean_round2<false>(server, server.thread(0), ring, *run.state) ==
                    StrictLeanStep::Accept,
                "one owner step at one cut is one instant: no round 2");
        std::puts("ARMED mkopt-round2 single-group");
    }
    release_records(server);
    std::puts("ARMED mkopt-round2 PASS");
}

// The key-overlap hold (item 1), on the IO's own predicates.
// Op arguments are slices: the argv strings must outlive the ROB slot.
static std::deque<std::vector<std::string>> rob_argv;
static Op* rob_op(Client& client, const std::vector<std::string>& args, uint64_t& id) {
    id = client.rob().dispatch_id();
    auto* op = client.rob().acquire();
    require(op != nullptr, "ROB slot");
    rob_argv.push_back(args);
    for (const auto& arg : rob_argv.back()) require(op->push_arg(slice(arg)), "argv");
    op->spec = command_lookup(op->arg(0));
    require(op->spec != nullptr, "registered command");
    op->state.store(OpState::Issued);
    client.rob().publish();
    return op;
}
static void hold(Server& server) {
    (void)server;
    Client client{-1};
    client.set_id(5151);
    auto* session = ensure_multi_session(client);
    require(session != nullptr, "session");
    const auto younger = [&](std::vector<std::string> args) {
        Request r(std::move(args));
        return strict_key_hold_blocks(client, r.op);
    };
    uint64_t id1 = 0, id2 = 0, id3 = 0;
    Op* reader = rob_op(client, {"MGET", "ha", "hb"}, id1);
    MultiSession::StrictLeanHold h1;
    strict_lean_hold_build(h1, *reader, id1);
    session->strict_lean_holds.push_back(h1);
    struct Case { std::vector<std::string> args; bool held; };
    const Case cases[] = {
        {{"GET", "ha"}, true},           {{"GET", "hc"}, false},
        {{"SET", "hb", "1"}, true},      {{"SET", "hc", "1"}, false},
        {{"MSET", "hc", "1", "hd", "1"}, false}, {{"MSET", "hd", "1", "ha", "1"}, true},
        {{"MGET", "hc", "hd"}, false},   {{"MGET", "hd", "hb"}, true},
        {{"DEL", "hc"}, false},          {{"DEL", "hd", "ha"}, true},
        {{"EXISTS", "hc"}, false},       {{"TOUCH", "hb"}, true},
        {{"SUNION", "hc", "hd"}, true},  {{"KEYS", "*"}, true},
        {{"PING"}, false},               {{"FLUSHALL"}, true},
        {{"MULTI"}, true},               {{"EVAL", "return 1", "0"}, true},
    };
    for (const auto& c : cases) {
        const bool held = younger(c.args);
        std::printf("ARMED mkopt-hold %s %s held=%d\n", c.args[0].c_str(),
                    c.args.size() > 1 ? c.args[1].c_str() : "", int(held));
        require(held == c.held, (c.args[0] + (c.held ? " sharing a key (or opaque) MUST be held"
                                                    : " on other keys MUST pass")).c_str());
    }
    // A second, disjoint lean reader in flight at the same time; the precondition passes it.
    Request second_request({"MGET", "hc", "hd"});
    MultiSession::StrictLeanHold h2;
    strict_lean_hold_build(h2, second_request.op, client.rob().dispatch_id());
    require(strict_lean_older_overlap_unfinished(client, h2, second_request.op) == UINT64_MAX,
            "a disjoint MGET does not wait for an older MGET ARMED");
    Op* reader2 = rob_op(client, {"MGET", "hc", "hd"}, id2);
    strict_lean_hold_build(h2, *reader2, id2);
    session->strict_lean_holds.push_back(h2);
    require(younger({"GET", "ha"}) && younger({"GET", "hd"}) && !younger({"GET", "he"}),
            "two held readers each hold their own keys");
    // An older unfinished write: the precondition waits only when it shares a key.
    Op* write = rob_op(client, {"SET", "hf", "1"}, id3);
    Request shares({"MGET", "hf", "hg"}), apart({"MGET", "hg", "hh"});
    MultiSession::StrictLeanHold probe;
    strict_lean_hold_build(probe, shares.op, client.rob().dispatch_id());
    const uint64_t blocker = strict_lean_older_overlap_unfinished(client, probe, shares.op);
    std::printf("ARMED mkopt-hold precondition blocker=%llu write=%llu flush=%llu dispatch=%llu\n",
                static_cast<unsigned long long>(blocker), static_cast<unsigned long long>(id3),
                static_cast<unsigned long long>(client.rob().flush_id()),
                static_cast<unsigned long long>(client.rob().dispatch_id()));
    require(blocker == id3, "an MGET MUST wait for an older unfinished write to one of its keys");
    // STRICT10EFF item 1: the same precondition through the connection's frame memo, twice (the
    // second answer comes from the memo), must name the same older write.
    const uint64_t memo1 = strict_lean_older_overlap_unfinished(client, probe, shares.op, session);
    const uint64_t memo2 = strict_lean_older_overlap_unfinished(client, probe, shares.op, session);
    std::printf("ARMED mkopt-hold memo blocker=%llu,%llu\n", static_cast<unsigned long long>(memo1),
                static_cast<unsigned long long>(memo2));
    require(memo1 == id3 && memo2 == id3, "the memo path MUST find the older unfinished write");
    strict_lean_hold_build(probe, apart.op, client.rob().dispatch_id());
    require(strict_lean_older_overlap_unfinished(client, probe, apart.op) == UINT64_MAX,
            "an MGET does not wait for an older write to other keys ARMED");
    require(strict_lean_older_overlap_unfinished(client, probe, apart.op, session) == UINT64_MAX,
            "through the memo an MGET does not wait for an older write to other keys ARMED");
    // Done releases the hold of that reader only.
    reader->state.store(OpState::Done);
    require(!younger({"GET", "ha"}) && younger({"GET", "hd"}) && strict_order_still_held(client),
            "a finished reader releases its keys; the other still holds ARMED");
    reader2->state.store(OpState::Done);
    write->state.store(OpState::Done);
    require(!younger({"GET", "hd"}) && !strict_order_still_held(client),
            "every reader finished: nothing is held");
    require(session->strict_lean_holds.empty(), "finished holds were dropped");
    std::puts("ARMED mkopt-hold PASS");
}
#include "mkopt3_checks.inc"  // MKOPT3 items 1 and 4, index-backed collapse
}  // namespace mkopt

static void mkopt_checks(Server& server, const std::string& name) {
    if (name == "mkopt-false") mkopt::no_false_invalidation(server);
    else if (name == "mkopt-true") mkopt::true_invalidation(server, {});
    else if (name.starts_with("mkopt-true-")) mkopt::true_invalidation(server, name.substr(11));
    else if (name == "mkopt-round2") mkopt::round2(server);
    else if (name == "mkopt-hold") mkopt::hold(server);
    else if (name == "mkopt-index") mkopt::opt3::index_checks(server);
    else if (name == "mkopt-collapse") mkopt::opt3::collapse_checks(server);
    else if (name == "mkopt-settled") mkopt::opt3::settled_checks(server);
    else if (name == "mkopt-hold-wide") mkopt::opt3::hold_wide_checks(server);
    else require(false, "known mkopt check");
}
#endif
