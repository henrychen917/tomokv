// Audit regressions use the production registry, MVCC resolver and pop path.
#if TOMO_STRICT_BUILD
static void strict3fix_blocking(Server& server, const std::string& name) {
    auto& shard = server.shard(0);
    auto& store = shard.store();
    auto& owner = server.thread(server.worker_of_shard(0));
    Ring ring;
    if (name == "strict3fix-rearm") {
        auto* registry = blocking_registry_get(shard, true);
        const auto first = server.atomic_commit_reserve();
        const auto later = server.atomic_commit_reserve();
        require(server.strict_m_wait(owner.id(), first), "earlier consumer armed");
        registry->strict_m_target = later;
        require(server.strict_m_wait(owner.id(), later), "registry later target armed");
        server.atomic_commit_publish(first);
        // A completer/IO poll consumes the shared earliest registration between
        // the registry's original probe and the next blocking owner pass.
        server.ord_poll(owner.id());
        bool registered = false;
        server.strict_iop().m_waiters().each([&](unsigned id) { registered |= id == owner.id(); });
        require(!registered && server.atomic_snapshot() < later,
                "mid-pass earliest target consumed while registry target is pending ARMED");
        require(!registry->strict_m_ready(shard), "later registry stays pending");
        server.strict_iop().m_waiters().each([&](unsigned id) { registered |= id == owner.id(); });
        require(registered, "pending registry MUST re-arm after another consumer disarms");
        server.atomic_commit_publish(later);
        require(server.ord_prepare_park(owner.id()),
                "later target supplies a targeted pre-park wake");
        require(registry->strict_m_ready(shard), "later registry becomes ready");
        std::puts("ARMED strict3fix-rearm mid-pass later registry target PASS");
        return;
    }
    const bool stale = name == "strict3fix-stale-probe";
    const auto key = key_on(server, 0, stale ? "strict-stale-pop-" : "strict-priority-pop-");
    const auto hash = FlatStore::hash_key(slice(key));
    if (stale) require(local(server, {"RPUSH", key, "old"}) == ":1\r\n", "old list seeded");
    require(store.atomic_script_pin(hash, slice(key)), "version retention pinned");
    server.strict_m_hold(true);
    const auto cut = server.atomic_snapshot();
    if (stale) require(local(server, {"DEL", key}) == ":1\r\n", "newest list deleted above M");
    Client client(-1); client.set_id(9901);
    Op* op = client.rob().acquire(); require(op, "blocked reply carrier");
    op->spec = command_lookup(Slice("BLPOP")); order::mark_barrier(*op);
    BlockingState state;
    state.server = &server; state.client = &client; state.kind = BlockingKind::Blpop;
    state.keys.emplace_back(); state.keys[0].key = key; state.keys[0].hash = hash;
    state.keys[0].shard = 0; state.selected = 0; state.active_tasks.store(1);
    state.phase.store(BlockingPhase::Parked);
    auto* registry = blocking_registry_get(shard, true);
    require(registry && registry->add(shard, state, 0), "waiter registered before producer ARMED");
    if (stale) {
        require(store.atomic_has_record(hash, slice(key)) && server.atomic_commit_drawn() > cut,
                "old nonempty image and newest deletion above held M ARMED");
        std::puts("ARMED witness held-M cut still shows the old element; newest image is empty");
        for (unsigned pass = 0; pass < 64; ++pass) {
            const auto work = registry->sweep(shard, shard.now_ms(), true, owner, ring);
            require(work == 0 && !shard.take_blocking_dirty(),
                    "newest-empty probe MUST NOT busy-loop on an old-cut element");
        }
        state.phase.store(BlockingPhase::Cancelled);
        registry->sweep(shard, shard.now_ms(), false, owner, ring);
        std::puts("ARMED strict3fix-stale-probe 64 held-M passes have zero work PASS");
    } else {
        require(blocking_probe_key(shard, state, state.keys[0]) == BlockingProbe::Empty,
                "empty waiter probe before push");
        require(local(server, {"RPUSH", key, "priority"}, 9902) == ":1\r\n", "push above M");
        require(store.atomic_has_record(hash, slice(key)) && server.atomic_snapshot() == cut,
                "producer version hidden by M ARMED");
        registry->publish(shard, hash, slice(key), shard.now_ms(), owner, ring);
        const auto foreign = local(server, {"LPOP", key}, 9903);
        std::puts("ARMED witness blocked pop precedes foreign LPOP while M is held");
        require(state.phase.load() == BlockingPhase::Completed && foreign == "$-1\r\n",
                "blocked waiter MUST retain push priority over foreign LPOP");
        require(std::string(op->reply.data(), op->reply.size()).find("priority") != std::string::npos &&
                op->ord_x.load() > cut, "blocked reply carries popped value and rule-R X");
        std::puts("ARMED strict3fix-priority producer serves blocked pop above held M PASS");
    }
    require(!registry->strict_m_target, "write probes MUST NOT arm an M reprobe");
    // A read probe on an unversioned key must not subscribe to unrelated M.
    state.kind = BlockingKind::Xread;
    state.keys[0].key = key_on(server, 0, "strict-no-record-stream-");
    state.keys[0].hash = FlatStore::hash_key(slice(state.keys[0].key));
    require(blocking_probe_key(shard, state, state.keys[0]) == BlockingProbe::Empty &&
            !registry->strict_m_target, "unversioned XREAD MUST NOT arm an M reprobe");
    server.strict_m_hold(false);
    store.atomic_script_unpin(hash, slice(key));
    release_records(server);
}
#endif
