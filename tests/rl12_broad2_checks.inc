// Included inside the real broad-route fixture after its setup/cleanup helpers.
// The pipeline arm also compiles against frozen v1.1.7 headers and objects.
if (variant.starts_with("pipeline-")) {
    const std::string kind = variant.substr(9);
    std::string packet;
    constexpr unsigned depth = 16;
    const bool transaction = kind == "EXEC";
    for (unsigned i = 0; i < (transaction ? 4 : depth); ++i) {
        if (transaction)
            packet += wire({"MULTI"}) + wire({"SET", x, "first"}) +
                      wire({"SET", y, "second"}) + wire({"EXEC"});
        else if (kind == "PUBLISH") packet += wire({"PUBLISH", "broad2", "message"});
        else if (kind == "ECHO") packet += wire({"ECHO", std::to_string(i)});
        else if (kind == "COMMAND") {
            // All public subcommands, including key extraction with key arguments.
            switch (i % 8) {
            case 0: packet += wire({"COMMAND"}); break;
            case 1: packet += wire({"COMMAND", "COUNT"}); break;
            case 2: packet += wire({"COMMAND", "LIST"}); break;
            case 3: packet += wire({"COMMAND", "INFO", "GET"}); break;
            case 4: packet += wire({"COMMAND", "DOCS", "GET"}); break;
            case 5: packet += wire({"COMMAND", "GETKEYS", "GET", x}); break;
            case 6: packet += wire({"COMMAND", "GETKEYSANDFLAGS", "GET", x}); break;
            case 7: packet += wire({"COMMAND", "HELP"}); break;
            }
        } else packet += wire({kind});
    }
    require(reader.rob().quiesced(), "pipeline starts with a quiesced connection");
    input(reader, packet);
    const auto first = reader.rob().dispatch_id();
    unsigned passes = 0;
    for (unsigned group = 0; group < (transaction ? 4u : 1u); ++group) {
        const auto start = reader.rob().dispatch_id();
        parse(reader); ++passes;
        require(reader.rob().dispatch_id() - start == (transaction ? 4u : depth),
                "pipeline dispatches its entire synchronous prefix in one parse pass");
        for (uint64_t id = start; id < reader.rob().dispatch_id() - (transaction ? 1 : 0); ++id)
            require(reader.rob().at(id).state.load(std::memory_order_acquire) == OpState::Done,
                    "PING/PUBLISH and MULTI/QUEUED are finished at dispatch in both modes");
        require(reader.rob().flush_id() == start, "pipeline assertion precedes all reply retirement");
        if (transaction) {
            require(reader.scatter_barrier() && reader.barrier_held_by(BarrierOwner::Exec),
                    "only the existing EXEC barrier ends each transaction parse pass");
            // Finish this EXEC without another parser call. The next group must
            // start in exactly the next pass, with MULTI/QUEUED adding no passes.
            for (unsigned attempt = 0; attempt < 128 && !reader.rob().quiesced(); ++attempt) {
                lane(); owners(); multi_owner_pass_entry(f.io); retire(reader);
            }
            require(reader.rob().quiesced() && !reader.scatter_barrier(),
                    "EXEC completes and releases its existing barrier");
        }
    }
    require(!reader.has_input() && reader.rob().dispatch_id() - first == depth,
            "whole pipeline consumed without new input");
    if (!transaction) retire(reader);
    require(replies.size() == depth, "every pipeline reply retires exactly once");
    for (unsigned i = 0; i < depth; ++i) {
        require(!replies[i].empty() && replies[i][0] != '-', "pipeline reply is successful");
        if (kind == "PING") require(replies[i] == "+PONG\r\n", "ordered PING replies");
        if (kind == "PUBLISH") require(replies[i] == ":0\r\n", "no-subscriber PUBLISH completes locally");
        if (kind == "ECHO") {
            const auto v = std::to_string(i);
            require(replies[i] == "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n",
                    "ECHO replies retain pipeline order");
        }
        if (transaction)
            require(replies[i] == (i % 4 == 0 ? "+OK\r\n" : i % 4 == 3 ? "*2\r\n+OK\r\n+OK\r\n"
                                                                         : "+QUEUED\r\n"),
                    "transaction replies retain MULTI/QUEUED/EXEC order");
    }
    std::printf("ARMED rl12broad2 %s %s %s rl%d at%u dispatched=16 parse_passes=%u finished_at_dispatch=%u\n",
                variant.c_str(), r7 ? "r7" : "plain", Fused ? "1s" : "2s", local, atomic,
                passes, transaction ? 12 : 16);
    cleanup(); return;
}

#ifndef TOMO_BROAD_PUBLIC117
if (variant == "wake-read" || variant == "wake-write" || variant == "wake-demoted" ||
    variant == "wake-hash" || variant == "wake-mget") {
    const bool write = variant == "wake-write";
    const bool hash_read = variant == "wake-hash";
    const bool mget = variant == "wake-mget";
    if (hash_read) {
        command(f, writer, {Slice("DEL"), slice(x)});
        command(f, writer, {Slice("HSET"), slice(x), Slice("field"), Slice("hash")});
        for (unsigned i = 0; i < 3; ++i)
            command(f, writer, {Slice("HGET"), slice(x), Slice("field")});
    }
    if constexpr (Fused) {
        f.loops[f.io_id].bind_fused_completion(&f.io, [](void* p, Client* c) {
            static_cast<IoLoop*>(p)->fused_executor_completion(c);
        });
    }
    const auto first = reader.rob().dispatch_id();
    input(reader, write ? wire({"SET", x, "changed"}) : hash_read ? wire({"HGET", x, "field"}) :
                  mget ? wire({"MGET", x, y}) : wire({"GET", x}));
    parse(reader);
    require(reader.rob().dispatch_id() == first + 1 &&
                reader.rob().at(first).state.load() != OpState::Done &&
                reader.rob().at(first).state.load() != OpState::AofWait,
            "NOT-ARMED: wake witness has a real unfinished older command");
    if constexpr (Fused) if (local && !write) {
        require(reader.rob().pending_read_local(first), "wake read entered the real local lane");
        if (variant == "wake-demoted") {
            const ReadLocalFallbackReason why = ReadLocalFallbackReason::ContextRoute;
            uint32_t demoted = 0;
            const bool moved = r7
                ? f.io.r7_fused_demote_local_read_batch(&reader, &first, &why, 1, demoted)
                : f.io.fused_demote_local_read_batch(&reader, &first, &why, 1, demoted);
            require(moved && demoted == 1 && !reader.rob().pending_read_local(first),
                    "wake read really demoted to its owner");
        }
    }
    input(reader, wire({"DBSIZE"}));
    const auto stopped = reader.rpos();
    parse(reader);
    // The next frame may be parsed already, but it is not admitted.
    auto waits = [&] { return reader.rpos() == stopped || reader.has_frame(); };
    require(waits() && reader.rob().dispatch_id() == first + 1,
            "broad wake witness waits for the unfinished older command");
    // Drive the production buffered-input traversal, without a socket or new
    // receive event. Arming recv prevents the fixture from requesting kernel IO.
    for (auto& client : clients) client->set_recv_armed(true);
    PassRequests traversal_budget;
    traversal_budget.allowance = kRobWindow;
    PassRequests* saved_budget = pass_requests_local;
    pass_requests_local = &traversal_budget;
    auto visit = [&] {
        if constexpr (Fused) if (r7)
            return f.io.template r7_visit_active_rotating<false, false, Fused>();
        return f.io.template visit_active_rotating<false, false, Fused>();
    };
    visit();
    // It is not looked at again before one of its older commands ends (docs/design/sleep-and-wakeup.md). That
    // it does not keep its worker awake: tests/conn_wait.py.
    require(waits(), "unfinished broad waiter still waits");
    // Behind an MGET that this worker answers itself in this very pass, the parser stops before it
    // has seen a frame (local_mget_fence_pending): that connection is looked at again.
    require(!reader.in_active() || (mget && local), "it has left the walk");
    // Drain old readiness before completing the predecessor: the next activation
    // must be caused by its completion, not by a setup notification.
    f.io.template collect_retire_work<false, false>(true);
    lane(); owners();
    require(broad_all_finished(reader.rob()) && !reader.rob().quiesced(),
            "older effects finish while their replies remain unretired");
    f.io.template collect_retire_work<false, false>(true);
    require(reader.in_active(), "older completion reactivates broad waiter without new input");
    visit();
    require(!reader.has_input() && reader.rob().dispatch_id() == first + 2 &&
                reader.rob().at(first + 1).state.load() == OpState::Done &&
                reader.rob().flush_id() == first,
            "production retry admits broad command after completion before flush");
    pass_requests_local = saved_budget;
    retire(reader);
    for (auto& client : clients) client->set_recv_armed(false);
    require(replies.size() == 2, "wake witness retires both replies in order");
    std::printf("ARMED rl12broad2 %s %s %s rl%d at%u waited=1 completion_wake=1 resumed_before_flush=1\n",
                variant.c_str(), r7 ? "r7" : "plain", Fused ? "1s" : "2s", local, atomic);
    cleanup(); return;
}

if (variant == "atomic-visible") {
    command(f, writer, {Slice("DEL"), slice(x)});
    command(f, writer, {Slice("DEL"), slice(y)});
    const auto first = reader.rob().dispatch_id();
    const auto cut = f.server.atomic_snapshot();
    // An unrelated writer keeps the global watermark behind this connection's
    // completed MSET. Its own committed overlay must still be visible to KEYS;
    // broad ordering must not introduce a cross-client watermark fence.
    [[maybe_unused]] const uint64_t held_ticket = f.server.atomic_commit_reserve();
    input(reader, wire({"MSET", x, "new", y, "new"})); parse(reader); owners();
    require(reader.rob().dispatch_id() == first + 1 && broad_all_finished(reader.rob()) &&
                !reader.rob().quiesced() && !reader.scatter_barrier(),
            "atomic predecessor is complete and unretired without a scatter barrier");
    require(f.server.atomic_snapshot() == cut && f.server.atomic_commit_drawn() > cut,
            "NOT-ARMED: unrelated open commit keeps the read watermark behind");
    if (atomic)
        require(f.server.shard(f.server.router().shard_of(FlatStore::hash_key(slice(x))))
                    .store().atomic_has_record(FlatStore::hash_key(slice(x)), slice(x)),
                "NOT-ARMED: older write has a retained atomic version");
    input(reader, wire({"KEYS", "*"})); parse(reader);
    require(reader.rob().dispatch_id() == first + 2 && !reader.has_input(),
            "broad read admits after own effects despite a foreign open commit");
    for (unsigned attempt = 0; attempt < 128 && !broad_all_finished(reader.rob()); ++attempt)
        owners();
    require(broad_all_finished(reader.rob()), "broad atomic visibility witness finishes bounded scan");
    retire(reader);
    if (replies.size() != 2 || !replies[1].starts_with("*2\r\n")) {
        std::fprintf(stderr, "atomic-visible at%u replies=%zu cut=%llu drawn=%llu\n", atomic,
                     replies.size(), (unsigned long long)cut,
                     (unsigned long long)f.server.atomic_commit_drawn());
        for (const auto& reply : replies) std::fprintf(stderr, "reply=[%s]\n", reply.c_str());
    }
    require(replies.size() == 2 && replies[0] == "+OK\r\n" &&
                replies[1].starts_with("*2\r\n") &&
                replies[1].find("\r\n" + x + "\r\n") != std::string::npos &&
                replies[1].find("\r\n" + y + "\r\n") != std::string::npos,
            "broad KEYS sees completed own atomic effects beyond its snapshot cut");

#if TOMO_STRICT_BUILD
    f.server.atomic_commit_publish(held_ticket);
#else
    f.server.atomic_commit_publish();
#endif

    std::printf("ARMED rl12broad2 atomic-visible %s %s rl%d at%u foreign_commit_open=1 own_keys_visible=2\n",
                r7 ? "r7" : "plain", Fused ? "1s" : "2s", local, atomic);
    cleanup(); return;
}

if (variant == "window") {
    // Put the window across a ring wrap, then leave each possible older slot
    // unfinished with a Done youngest slot. A youngest-only scan must fail here.
    for (unsigned turn = 0; turn < 61; ++turn) {
        auto* op = reader.rob().template acquire<false>(); require(op, "window warm slot");
        op->state.store(OpState::Done, std::memory_order_release); reader.rob().publish();
        reader.rob().drain([](Op&) {});
    }
    const auto first = reader.rob().dispatch_id();
    for (unsigned i = 0; i < 16; ++i) {
        auto* op = reader.rob().template acquire<false>(); require(op, "window live slot");
        op->state.store(i % 2 ? OpState::Done : OpState::AofWait, std::memory_order_release);
        reader.rob().publish();
    }
    require(broad_all_finished(reader.rob()), "Done and AofWait prefix is effect complete before flush");
    for (unsigned i = 0; i < 16; ++i) {
        auto& op = reader.rob().at(first + i);
        for (auto state : {OpState::Free, OpState::Issued}) {
            op.state.store(state, std::memory_order_release);
            require(!broad_all_finished(reader.rob()), "every unfinished window slot blocks broad admission");
        }
        op.state.store(OpState::AofWait, std::memory_order_release);
    }
    input(reader, wire({"DBSIZE"})); parse(reader);
    require(!reader.has_input() && reader.rob().dispatch_id() == first + 17 &&
                reader.rob().flush_id() == first,
            "AofWait prefix admits a real broad command without retirement");
    for (unsigned i = 0; i < 16; ++i)
        reader.rob().at(first + i).state.store(OpState::Done, std::memory_order_release);
    retire(reader);
    std::printf("ARMED rl12broad2 window %s %s rl%d at%u wrapped=1 slots=16 unfinished_states=2 aofwait_admitted=1\n",
                r7 ? "r7" : "plain", Fused ? "1s" : "2s", local, atomic);
    cleanup(); return;
}
#endif
