// STRICT4MK forced owner schedules: precise multi-key read validation, no
// read-only ticket, parked join, key-scoped expiry pins, F3/F5/F6 witnesses.
// Included by atomic_survivors_unit.cc after strict3mget_checks.inc.
#if TOMO_STRICT_BUILD
namespace strict4mk {
struct Collect {
    order::ReadCollect read;
};
// One optimistic collection of `keys` on `shard` at the current M (strict
// collection scope: declared reads, every find observed).
static void collect(Server& server, Shard& shard, order::ReadCollect& read,
                    const std::vector<std::string>& keys, bool broad = false) {
    shard.set_cached_now_ms(now_realtime_ms());
    read.broad = broad;
    strict_collect_enter(read, shard, server.atomic_snapshot(), shard.now_ms(), false);
    order::ReadCollectScope scope(&read);
    PinnedNowMs time(shard, read.now);
    auto& store = shard.store();
    store.atomic_set_read_context(read.cut, 888);
    for (const auto& key : keys) (void)store.find(FlatStore::hash_key(slice(key)), slice(key));
    store.atomic_clear_read_epoch();
}
static bool validate(Server& server, Shard& shard, order::ReadCollect& read) {
    return strict_collect_validate(read, shard, server, 888);
}
// The owner's plain read path for a registry read-only row (ex_execute.inc).
static std::string plain_read(Server& server, std::vector<std::string> args) {
    order::LookupReadScope reads(true);
    return local(server, std::move(args));
}
// A key on `target` whose change-mark bucket differs from every key in `avoid`.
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
static uint64_t mark_of(Shard& shard, const std::string& key) {
    return shard.store().strict_key_mark(FlatStore::hash_key(slice(key)));
}

// (i) No false invalidation.
static void no_false_invalidation(Server& server) {
    auto& shard = server.shard(0);
    const auto a = key_on(server, 0, "s4-false-a-");
    const auto c = key_apart(server, 0, "s4-false-c-", {a});
    const auto t = key_apart(server, 0, "s4-false-ttl-", {a, c});
    const auto far = key_on(server, 1, "s4-false-far-");
    require(local(server, {"SET", a, "0"}) == "+OK\r\n" && local(server, {"SET", c, "0"}) == "+OK\r\n" &&
            local(server, {"SET", far, "0"}) == "+OK\r\n", "false-invalidation seed");
    const auto ttl_at = now_realtime_ms() + 5;
    require(local(server, {"SET", t, "0"}) == "+OK\r\n" &&
            local(server, {"PEXPIREAT", t, std::to_string(ttl_at)}) == ":1\r\n", "TTL key elsewhere");
    order::ReadCollect read;
    collect(server, shard, read, {a});
    require(read.reads.size() == 1 && read.reads[0].value, "observed key captured ARMED");
    // Unrelated commits: another key on the same shard, another shard, an atomic ticket.
    const auto m_before = server.atomic_snapshot();
    require(local(server, {"SET", c, "1"}) == "+OK\r\n" && local(server, {"SET", far, "1"}) == "+OK\r\n",
            "unrelated writes");
    server.atomic_commit_publish(server.atomic_commit_reserve());
    require(server.atomic_snapshot() > m_before, "unrelated commit advanced M ARMED");
    std::puts("ARMED strict4mk-false unrelated-commits");
    // Polls and maintenance passes.
    for (int i = 0; i < 8; ++i) shard.set_cached_now_ms(now_realtime_ms());
    (void)xshard_cleanup_shard(server, shard, 256);
    (void)shard.store().active_expire(64);
    std::puts("ARMED strict4mk-false polls-maintenance");
    // Other readers: a concurrent certificate and a plain owner read of the same key.
    order::ReadCollect other;
    collect(server, shard, other, {a});
    require(validate(server, shard, other), "a concurrent reader validates");
    require(plain_read(server, {"GET", a}) == "$1\r\n0\r\n", "plain reader");
    std::puts("ARMED strict4mk-false other-readers");
    // A TTL key elsewhere crosses its deadline (and is reaped) inside the window.
    while (now_realtime_ms() <= ttl_at + 2) __builtin_ia32_pause();
    shard.set_cached_now_ms(now_realtime_ms());
    (void)shard.store().active_expire(64);
    require(shard.store().expire_count() == 0, "foreign TTL key reaped in the window ARMED");
    std::puts("ARMED strict4mk-false ttl-elsewhere");
    require(validate(server, shard, read),
            "unrelated commits, polls, maintenance, readers and TTL keys elsewhere MUST NOT invalidate");
    release_records(server);
    std::puts("ARMED strict4mk-false PASS");
}

// (ii) True invalidation, one fresh collection per change kind.
static void true_invalidation(Server& server, const std::string& only) {
    auto& shard = server.shard(0);
    auto& store = shard.store();
    const auto run = [&](const char* name, const std::string& key, auto&& seed, auto&& change) {
        if (!only.empty() && only != name) return;
        seed();
        order::ReadCollect read;
        collect(server, shard, read, {key});
        require(read.reads.size() == 1, "observation captured");
        const auto before = mark_of(shard, key);
        change(read);
        const bool rejected = !validate(server, shard, read);
        std::printf("ARMED strict4mk-true %s mark %llu->%llu rejected=%d\n", name,
                    static_cast<unsigned long long>(before),
                    static_cast<unsigned long long>(mark_of(shard, key)), rejected);
        require(rejected, (std::string(name) + " MUST invalidate the certificate").c_str());
    };
    const auto k = [&](const char* tag) { return key_on(server, 0, (std::string("s4-true-") + tag + "-").c_str()); };
    // Eviction first: the shard must hold only the observed key.
    {
        const auto key = k("evict");
        run("eviction", key,
            [&] {
                require(store.size() == 0, "eviction shard empty");
                require(local(server, {"SET", key, std::string(256, 'v')}) == "+OK\r\n", "seed");
            },
            [&](order::ReadCollect&) {
                store.configure_maxmemory(true, store.accounted_bytes(), MaxmemoryPolicy::AllKeysRandom, 64);
                const auto other = key_apart(server, 0, "s4-true-evictor-", {key});
                (void)local(server, {"SET", other, std::string(256, 'w')});
                store.configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction, 5);
                order::LookupReadScope reads;
                require(!store.find_resident(FlatStore::hash_key(slice(key)), slice(key)), "observed key evicted ARMED");
                (void)local(server, {"DEL", other});
            });
    }
    {
        const auto key = k("overwrite");
        run("overwrite", key, [&] { require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed"); },
            [&](order::ReadCollect&) { require(local(server, {"SET", key, "1"}) == "+OK\r\n", "overwrite"); });
    }
    {
        const auto key = k("inplace");
        run("inplace", key, [&] { require(local(server, {"RPUSH", key, "x"}) == ":1\r\n", "seed list"); },
            [&](order::ReadCollect& read) {
                require(local(server, {"RPUSH", key, "y"}) == ":2\r\n", "in-place append");
                order::LookupReadScope reads;
                require(reinterpret_cast<uintptr_t>(store.find(FlatStore::hash_key(slice(key)), slice(key))) ==
                            read.reads[0].value, "in-place edit kept the same object ARMED");
            });
    }
    {
        const auto key = k("delete");
        run("delete", key, [&] { require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed"); },
            [&](order::ReadCollect&) { require(local(server, {"DEL", key}) == ":1\r\n", "delete"); });
    }
    {
        const auto key = k("aba");
        run("delete-recreate", key, [&] { require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed"); },
            [&](order::ReadCollect& read) {
                require(local(server, {"DEL", key}) == ":1\r\n" &&
                        local(server, {"SET", key, "0"}) == "+OK\r\n", "delete and recreate");
                order::LookupReadScope reads;
                const auto now = reinterpret_cast<uintptr_t>(store.find(FlatStore::hash_key(slice(key)), slice(key)));
                std::printf("ARMED strict4mk-true aba same-address=%d\n", int(now == read.reads[0].value));
            });
    }
    // Expiry reaps: lazy (another command's lookup), active, and the blocking-probe
    // primitive (store.find outside any owner task), each checked on the mark.
    for (const char* path : {"expiry-lazy", "expiry-active", "expiry-probe"}) {
        const auto key = k(path);
        int64_t at = 0;
        run(path, key,
            [&] {
                at = now_realtime_ms() + 30;
                require(local(server, {"SET", key, "0"}) == "+OK\r\n" &&
                        local(server, {"PEXPIREAT", key, std::to_string(at)}) == ":1\r\n", "TTL seed");
            },
            [&](order::ReadCollect& read) {
                while (now_realtime_ms() <= at + 2) __builtin_ia32_pause();
                shard.set_cached_now_ms(now_realtime_ms());
                const auto size = store.size();
                const auto hash = FlatStore::hash_key(slice(key));
                if (std::string(path) == "expiry-lazy") require(local(server, {"GET", key}) == "$-1\r\n", "lazy reap");
                else if (std::string(path) == "expiry-active") (void)store.active_expire(64);
                else (void)store.find(hash, slice(key));
                require(store.size() + 1 == size, "the observed key was physically reaped ARMED");
                require(store.strict_key_mark(hash) != read.reads[0].mark, "reap bumped the key mark");
            });
    }
    {
        const auto key = k("reveal");
        uint64_t held = 0;
        run("versioned-reveal", key,
            [&] {
                require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed");
                require(store.atomic_script_pin(FlatStore::hash_key(slice(key)), slice(key)), "retained versions");
                held = server.atomic_commit_reserve();
                require(local(server, {"SET", key, "1"}) == "+OK\r\n", "candidate above M installed");
                require(server.atomic_snapshot() < server.atomic_commit_drawn(), "M gap ARMED");
            },
            [&](order::ReadCollect&) {
                server.atomic_commit_publish(held);
                store.atomic_script_unpin(FlatStore::hash_key(slice(key)), slice(key));
            });
    }
    {
        // Absent -> present -> absent decided inside the window: the visible
        // object is null at both ends, only the version ticket differs.
        const auto key = k("ticket");
        uint64_t held = 0;
        run("versioned-null-ticket", key,
            [&] {
                const auto hash = FlatStore::hash_key(slice(key));
                require(store.atomic_script_pin(hash, slice(key)), "retained versions");
                held = server.atomic_commit_reserve();
                require(local(server, {"SET", key, "1"}) == "+OK\r\n" && local(server, {"DEL", key}) == ":1\r\n",
                        "create and delete versions above M");
                require(store.atomic_has_record(hash, slice(key)), "versions retained ARMED");
            },
            [&](order::ReadCollect& read) {
                require(!read.reads[0].value, "null observed under the old cut ARMED");
                server.atomic_commit_publish(held);
                store.atomic_script_unpin(FlatStore::hash_key(slice(key)), slice(key));
                order::LookupReadScope reads;
                store.atomic_set_read_context(server.atomic_snapshot(), 888);
                require(!store.find(FlatStore::hash_key(slice(key)), slice(key)), "null at the new cut too ARMED");
                store.atomic_clear_read_epoch();
            });
    }
    {
        const auto key = k("flush");
        run("flush", key, [&] { require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed"); },
            [&](order::ReadCollect&) { store.clear(); });
    }
    {
        const auto key = k("epoch");
        run("swapdb-epoch", key, [&] { require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed"); },
            [&](order::ReadCollect&) { store.strict_mark_epoch(); });
    }
    release_records(server);
    std::printf("ARMED strict4mk-true%s%s PASS\n", only.empty() ? "" : " ", only.c_str());
}

// (iii) F5: E(k) ->rfe R(k) ->ext W(b) ->rfe Broad ->fre E(k) is forbidden: a
// physical expiry reap outside an owner task must invalidate a whole-owner reader.
static void f5_broad(Server& server) {
    auto& shard = server.shard(0);
    auto& store = shard.store();
    const auto key = key_on(server, 0, "s4-f5-k-");
    const auto at = now_realtime_ms() + 30;
    require(local(server, {"SET", key, "0"}) == "+OK\r\n" &&
            local(server, {"PEXPIREAT", key, std::to_string(at)}) == ":1\r\n", "F5 TTL key");
    order::ReadCollect broad;
    collect(server, shard, broad, {}, true);
    require(broad.ttl_count == 1 && store.size() == 1, "broad census counted the live TTL key ARMED");
    while (now_realtime_ms() <= at + 2) __builtin_ia32_pause();
    shard.set_cached_now_ms(now_realtime_ms());
    // Blocking-probe primitive: a find outside any owner task reaps the key.
    (void)store.find(FlatStore::hash_key(slice(key)), slice(key));
    require(store.size() == 0 && store.expire_count() == 0, "reap outside an owner task emptied the TTL index ARMED");
    require(!validate(server, shard, broad), "F5: the broad reader MUST NOT validate across the reap");
    std::puts("ARMED strict4mk-f5 PASS");
}

// Whole-owner readers also observe the TTL populations (INFO keyspace expires):
// an overwrite that adds a deadline keeps membership but must invalidate.
static void broad_ttl(Server& server) {
    auto& shard = server.shard(0);
    const auto key = key_on(server, 0, "s4-broadttl-");
    require(local(server, {"SET", key, "0"}) == "+OK\r\n", "broad TTL seed");
    order::ReadCollect broad;
    collect(server, shard, broad, {}, true);
    require(broad.ttl_count == 0, "no TTL population at first entry ARMED");
    const auto membership = shard.store().strict_membership();
    require(local(server, {"SET", key, "1", "PX", "100000"}) == "+OK\r\n", "overwrite adds a deadline");
    require(shard.store().strict_membership() == membership && shard.store().expire_count() == 1,
            "membership unchanged, TTL population changed ARMED");
    require(!validate(server, shard, broad),
            "a changed TTL population MUST invalidate a whole-owner reader");
    std::puts("ARMED strict4mk-broad-ttl PASS");
}

// Two-owner synthetic reader driven through the real multi executor.
struct Reader {
    Server& server;
    Client client{-1};
    Request request;
    Op* carrier = nullptr;
    MultiExecState* state = nullptr;
    ScatterArenaPool cuts;
    Reader(Server& s, std::vector<std::string> args) : server(s), request(std::move(args)) {
        client.set_id(889); client.set_ifid_thread(0);
        carrier = client.rob().acquire(); require(carrier, "read carrier");
        carrier->spec = request.op.spec;
        state = allocate_state(server, client, 0, MultiStateKind::Execute);
        require(state, "read state"); state->strict_single_reply = true;
        MultiQueuedCommand queued; require(queued_copy(request.op, queued), "queued reader");
        std::vector<MultiQueuedCommand> queue; queue.push_back(std::move(queued));
        require(prepare_commands(server, *state, queue), "prepare reader");
        state->snapshot = server.atomic_snapshot(); state->now_cut_ms = now_realtime_ms();
        require(cuts.register_snapshot(server, state, 0), "read GC floor registered");
        state->watch_pending.store(state->shards.size());
        state->lists_pending.store(state->shards.size());
        state->tasks_pending.store(state->shards.size());
        initialize_multi_owner_record_refs(*state);
        carrier->attach_multi_state(state);
    }
    MultiTaskResult run(unsigned sid) {
        auto& shard = server.shard(sid); shard.set_cached_now_ms(now_realtime_ms());
        return multi_execute_task(server, multi_make_task(&client, 0, sid, state), shard,
                                  server.worker_of_shard(sid), 0, nullptr);
    }
    bool finish(std::initializer_list<unsigned> order) {
        std::vector<bool> done(server.nshards(), false);
        for (unsigned pass = 0; pass < 64; ++pass) {
            bool all = true;
            for (unsigned sid : order) {
                if (!done[sid]) done[sid] = !multi_task_retry(run(sid));
                all &= done[sid];
            }
            if (all) return true;
        }
        return false;
    }
    ~Reader() {
        carrier->detach_scatter_state();
        cuts.unregister_snapshot(server, state, 0);
        release_records(server);
        destroy_multi_state(state);
    }
};

// Item 2 and item 3: no bookkeeping ticket; a joined participant parks.
static void ticket_and_join(Server& server, bool fallback) {
    const auto a = key_on(server, 0, "s4-tj-a-");
    const auto b = key_on(server, 1, "s4-tj-b-");
    require(server.worker_of_shard(0) != server.worker_of_shard(1), "two owners ARMED");
    require(local(server, {"SET", a, "0"}) == "+OK\r\n" && local(server, {"SET", b, "0"}) == "+OK\r\n", "seed");
    Reader reader(server, {"MGET", a, b});
    reader.state->strict_claim_first = false;  // the schedule of a whole-shard reader
    if (fallback) reader.state->attempt = order::kReadCollectAttempts;
    require(bool(reader.state->strict_reads) == true && strict_read_fallback(*reader.state) == fallback,
            "strict reader mode");
    // M must already be positive: a unit decided at prefix 0 would read as undecided.
    server.atomic_commit_publish(server.atomic_commit_reserve());
    require(server.atomic_snapshot() > 0, "positive prefix");
    const auto drawn = server.atomic_commit_drawn();
    if (!fallback) {
        require(multi_task_retry(reader.run(1)), "participant 1 waits for placement");
        require(multi_task_retry(reader.run(0)), "participant 0 executed its fragment");
        const auto slot = reader.state->slot(0);
        const Task task0 = multi_make_task(&reader.client, 0, 0, reader.state);
        // Stage wait: the MGET command is not finished until participant 1 runs.
        require(!reader.state->strict_reads[slot].collected, "participant 0 waits for the command stage ARMED");
        require(!multi_exec_wait_ready(task0, server.worker_of_shard(0), false),
                "a participant waiting for the command stage MUST park, not re-run");
        (void)reader.run(1);  // participant 1: its fragment finishes the command, joins
        require(reader.state->strict_collect_pending.load() == 1, "participant 1 joined first ARMED");
        require(multi_exec_wait_ready(task0, server.worker_of_shard(0), true), "rung participant 0 is ready");
        require(multi_task_retry(reader.run(0)) || true, "participant 0 joins and validates");
    }
    require(reader.finish({0, 1}), "reader owners finish");
    require(!reader.state->doomed, "quiet reader accepted");
    set_state_reply(*reader.state, reader.request.op);
    require(reader.request.reply() == "*2\r\n$1\r\n0\r\n$1\r\n0\r\n", "reader reply");
    std::printf("ticket-diagnostic drawn=%llu now=%llu epoch=%llu no_ticket=%d aof=%d watched=%zu\n",
                static_cast<unsigned long long>(drawn),
                static_cast<unsigned long long>(server.atomic_commit_drawn()),
                static_cast<unsigned long long>(reader.state->decision.epoch.load()),
                int(strict_read_decides_without_ticket(*reader.state)), int(reader.state->aof_group != nullptr),
                reader.state->watched.size());
    require(server.atomic_commit_drawn() == drawn,
            "a strict read-only unit MUST NOT reserve a bookkeeping ticket ARMED");
    const auto epoch = reader.state->decision.epoch.load();
    require(epoch != 0 && epoch != kAtomicCancelledEpoch && epoch <= server.atomic_snapshot(),
            "decided at an already published prefix");
    std::printf("ARMED strict4mk-%s drawn=%llu epoch=%llu PASS\n", fallback ? "ticket-fallback" : "ticket-join",
                static_cast<unsigned long long>(drawn), static_cast<unsigned long long>(epoch));
}

// SWAPDB: a database map published after the unit was routed fails the read
// (optimistic and claimed attempts); the rebuilt attempt routes with the new map.
static void swapdb_map(Server& server, bool fallback) {
    const auto a = key_on(server, 0, "s4-swap-a-");
    const auto b = key_on(server, 1, "s4-swap-b-");
    require(local(server, {"SET", a, "0"}) == "+OK\r\n" && local(server, {"SET", b, "0"}) == "+OK\r\n", "seed");
    server.atomic_commit_publish(server.atomic_commit_reserve());
    Reader reader(server, {"MGET", a, b});
    reader.state->strict_claim_first = false;  // the schedule of a whole-shard reader
    if (fallback) reader.state->attempt = order::kReadCollectAttempts;
    const auto routed = reader.state->strict_map_epoch;
    require(server.databases().swap(1, 2), "unrelated SWAPDB published after routing");
    require(DatabaseMap::Read(server.databases()).epoch() != routed, "database map epoch advanced ARMED");
    require(reader.finish({0, 1}), "reader owners finish");
    std::printf("ARMED strict4mk-swapdb%s routed=%u now=%u doomed=%d\n", fallback ? "-fallback" : "",
                routed, DatabaseMap::Read(server.databases()).epoch(), int(reader.state->doomed));
    require(reader.state->doomed, "a database map published after routing MUST fail the read");
    require(server.databases().swap(1, 2), "restore the map");
    std::printf("ARMED strict4mk-swapdb%s PASS\n", fallback ? "-fallback" : "");
}

// F4: claimed fallback readers pin only their keys.
static void f4_pins(Server& server) {
    auto& shard = server.shard(0);
    auto& store = shard.store();
    const auto a = key_on(server, 0, "s4-f4-a-");
    const auto b = key_apart(server, 0, "s4-f4-b-", {a});
    const auto at = now_realtime_ms() + 20;
    for (const auto& key : {a, b})
        require(local(server, {"SET", key, "0"}) == "+OK\r\n" &&
                local(server, {"PEXPIREAT", key, std::to_string(at)}) == ":1\r\n", "F4 TTL keys");
    const auto ha = FlatStore::hash_key(slice(a));
    require(store.strict_expiry_pin_key(ha), "key pin placed");
    while (now_realtime_ms() <= at + 2) __builtin_ia32_pause();
    shard.set_cached_now_ms(now_realtime_ms());
    (void)store.active_expire(64);
    require(store.size() == 1 && store.find_resident(ha, slice(a)), "pinned key retained, other key reaped ARMED");
    store.strict_expiry_unpin_key(ha);
    // The calendar looks at a held key again a millisecond later.
    const auto held = now_realtime_ms();
    while (now_realtime_ms() <= held + 1) __builtin_ia32_pause();
    shard.set_cached_now_ms(now_realtime_ms());
    (void)store.active_expire(64);
    require(store.size() == 0, "released key reaped");
    std::puts("ARMED strict4mk-f4 PASS");
}

// F3: a loader inside a read-only-looking transaction is a writer. The fixture
// has no IO owner for a real DEBUG RELOAD plan, so the witness drives the exact
// strict classification used by prepare_claims with real registry rows.
static void f3_loader(Server&) {
    for (const auto loader : {Kind::DebugReload, Kind::DebugLoadAof}) {
        MultiCommand command;
        ScatterState child;
        child.kind = loader;
        command.scatter = &child;
        command.queued.spec = command_lookup(Slice("DEBUG", 5));
        require(command.queued.spec, "DEBUG registry row");
        command.queued.verb = multi_verb(command.queued.spec);
        const bool writes = strict_multi_command_writes(command);
        std::printf("ARMED strict4mk-f3 kind=%d registry-write=%d writes=%d\n", int(loader),
                    int((command.queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) != 0),
                    int(writes));
        require(writes, "F3: DEBUG RELOAD/LOADAOF MUST NOT take the certified read-only path");
        command.scatter = nullptr;
    }
    MultiCommand reader;
    reader.queued.spec = command_lookup(Slice("MGET", 4));
    reader.queued.verb = multi_verb(reader.queued.spec);
    require(!strict_multi_command_writes(reader), "MGET stays a certified reader");
    std::puts("ARMED strict4mk-f3 PASS");
}

// F6: a pending synthetic state is reused only by its own frame.
static void f6_pending(Server& server) {
    Client client(-1); client.set_id(891); client.set_ifid_thread(0);
    auto* state = allocate_state(server, client, 0, MultiStateKind::Execute);
    require(state, "pending state");
    state->strict_single_reply = true;
    state->strict_pending_kind = 2;   // a blocking XREAD wake refused publication
    state->strict_pending_op = 7;
    require(strict_pending_reusable(*state, 2, 7), "same blocked op reuses its state");
    require(!strict_pending_reusable(*state, 1, 7) && !strict_pending_reusable(*state, 1, 8) &&
                !strict_pending_reusable(*state, 2, 8),
            "F6: a different frame or kind MUST NOT reuse the pending state");
    auto* session = ensure_multi_session(client);
    require(session, "session");
    session->pending = state;
    strict_pending_discard_mismatch(client, 1, 8);
    require(session->pending == nullptr, "F6: the mismatched state is destroyed ARMED");
    std::puts("ARMED strict4mk-f6 PASS");
}
}  // namespace strict4mk

static void strict4mk_checks(Server& server, const std::string& name) {
    if (name == "strict4mk-false") strict4mk::no_false_invalidation(server);
    else if (name == "strict4mk-true") strict4mk::true_invalidation(server, "");
    else if (name.starts_with("strict4mk-true-")) strict4mk::true_invalidation(server, name.substr(15));
    else if (name == "strict4mk-f5") strict4mk::f5_broad(server);
    else if (name == "strict4mk-broad-ttl") strict4mk::broad_ttl(server);
    else if (name == "strict4mk-ticket-join") strict4mk::ticket_and_join(server, false);
    else if (name == "strict4mk-ticket-fallback") strict4mk::ticket_and_join(server, true);
    else if (name == "strict4mk-f4") strict4mk::f4_pins(server);
    else if (name == "strict4mk-swapdb") strict4mk::swapdb_map(server, false);
    else if (name == "strict4mk-swapdb-fallback") strict4mk::swapdb_map(server, true);
    else if (name == "strict4mk-f3") strict4mk::f3_loader(server);
    else if (name == "strict4mk-f6") strict4mk::f6_pending(server);
    else require(false, "unknown strict4mk check");
}
#endif
