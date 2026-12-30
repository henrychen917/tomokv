// Deterministic publication/escape schedules inside the production broad fixture.
// Mailboxes are stepped explicitly: an unserviced home cannot finish its publish.
if (variant.starts_with("pub-")) {
    const auto first = reader.rob().dispatch_id();
    auto homes = std::make_unique<IoLoop[]>(f.server.nthreads());
    for (uint32_t tid : f.server.placement().ifid_threads()) {
        homes[tid].srv_ = &f.server; homes[tid].self_ = &f.server.thread(tid);
    }
    auto home = [&](uint32_t tid) -> IoLoop& { return tid == f.io_id ? f.io : homes[tid]; };
    auto mail = [&] {
        for (uint32_t tid : f.server.placement().ifid_threads()) {
            home(tid).pubsub_drain_events(); home(tid).pubsub_pass_flush();
        }
    };
    auto settle = [&](Client& c) {
        for (unsigned pass = 0; pass < 128; ++pass) {
            if (c.has_input()) parse(c);
            lane(); owners(); mail(); retire(c);
            if (!c.has_input() && c.rob().quiesced()) return;
        }
        require(false, "publication fixture bounded completion");
    };
    if (variant.starts_with("pub-busy-")) {
        const bool function = variant.find("function") != std::string::npos;
        const bool shutdown = variant.find("shutdown") != std::string::npos;
        const bool ordinary = variant.find("ordinary") != std::string::npos;
        const bool remote = variant.find("remote") != std::string::npos;
        // The real GET is deliberately never drained while the busy service runs.
        const auto key = Fused && !local ? f.key(f.server.thread(f.io_id).shards().front()->id()) : x;
        input(reader, wire({variant.ends_with("-strict") ? "STRLEN" : "GET", key})); parse(reader);
        require(reader.rob().dispatch_id() == first + 1 && !broad_all_finished(reader.rob()),
                "busy escape has an unfinishable older owner/local read");
        if constexpr (Fused) if (local && !variant.ends_with("-strict"))
            require(reader.rob().pending_read_local(first), "busy escape holds a real local read");
        f.server.set_script_time_limit(1);
        f.server.script_publish(f.io_id, now_ns() - 100000000, false, function);
        f.server.script_busy_enter(function);
        f.io.script_busy_global_ = f.server.script_busy_global_word();
        f.io.script_busy_active_ = !remote;
        f.io.script_busy_client_ = &writer;
        input(reader, shutdown ? wire({"SHUTDOWN", "NOSAVE"}) : wire({function ? "FUNCTION" : "SCRIPT", "KILL"}));
        if (ordinary) parse(reader); else f.io.script_busy_parse_entry(&reader);
        if (reader.rob().dispatch_id() != first + 2 || reader.has_input())
            std::fprintf(stderr, "busy fixture: id=%llu first=%llu cursor=%u/%u eligible=%d barrier=%d backpressure=%d blocked=%d requested=%d strict=%d\n",
                (unsigned long long)reader.rob().dispatch_id(), (unsigned long long)first,
                reader.rpos(), reader.rlen(), f.io.script_busy_eligible(&reader), reader.scatter_barrier(),
                reader.parse_backpressure(), reader.blocked(), f.server.script_requested(f.io_id), f.io.strict_order_);
        require(reader.rob().dispatch_id() == first + 2 && !reader.has_input(),
                "busy escape executes behind the unfinishable prefix");
        require(shutdown ? f.server.shutting_down().load() : f.server.script_requested(f.io_id),
                "busy escape applies its cross-client effect");
        require(reader.rob().flush_id() == first && !broad_all_finished(reader.rob()) &&
                    reader.rob().at(first + 1).state.load() == OpState::Done,
                "busy escape reply stays behind the unfinished older reply");
        if (variant.ends_with("-strict") && !shutdown) {
            input(reader, wire({"HELLO", "2"}));
            f.io.script_busy_parse_entry(&reader);
            require(reader.rob().dispatch_id() == first + 2,
                    "strict busy service joins the full prefix after an escape");
        }
        f.io.script_busy_active_ = false; f.io.script_busy_client_ = nullptr;
        f.server.script_busy_leave(function); f.server.script_unpublish(f.io_id);
        if (variant.ends_with("-strict") && !shutdown) {
            parse(reader);
            require(reader.rob().dispatch_id() == first + 2 && reader.scatter_barrier(),
                    "strict ordinary parser cannot trust the completed escape tail");
        }
        lane(); owners();
        if (variant.ends_with("-strict") && !shutdown) {
            for (auto& client : clients) client->set_recv_armed(true);
            PassRequests traversal_budget;
            traversal_budget.allowance = kRobWindow;
            PassRequests* saved_budget = pass_requests_local; pass_requests_local = &traversal_budget;
            if constexpr (Fused) {
                if (r7) f.io.template r7_visit_active_rotating<false, false, Fused>();
                else f.io.template visit_active_rotating<false, false, Fused>();
            } else f.io.template visit_active_rotating<false, false, Fused>();
            pass_requests_local = saved_budget;
            for (auto& client : clients) client->set_recv_armed(false);
            require(reader.rob().dispatch_id() == first + 3 && reader.rob().flush_id() == first,
                    "strict escape hold releases on prefix effects before retirement");
        }
        retire(reader);
        require(reader.rob().quiesced(), "busy escape drains in ROB order after unwind");
    } else {
        const auto& ios = f.server.placement().ifid_threads();
        const uint32_t remote = ios.front() == f.io_id ? ios.back() : ios.front();
        require(remote != f.io_id, "publication fixture has two distinct homes");
        auto channel_for = [&](uint32_t tid, const std::string& tag) {
            for (unsigned i = 0; i < 10000; ++i) {
                auto channel = tag + std::to_string(i);
                if (f.io.pubsub_home_for(channel) == tid) return channel;
            }
            require(false, "publication home search is bounded"); return std::string();
        };
        const auto a = channel_for(f.io_id, "pub-a-");
        const auto b = channel_for(remote, "pub-b-");
        const auto c = channel_for(f.io_id, "pub-c-");
        Client& subscriber = connect(23);
        const auto subscriber_route_flags = subscriber.op_route_flags();
        input(subscriber, wire({"SUBSCRIBE", a, b, c})); settle(subscriber);
        input(subscriber, wire({"SSUBSCRIBE", a, b, c})); settle(subscriber);
        require(subscriber.subscriber_mode() && !subscriber.parse_backpressure() &&
                    subscriber.op_route_flags() == subscriber_route_flags,
                "subscriber flag neither parks input nor marks an atomic hazard");
        require(f.server.pubsub_any_subscribers() && f.server.pubsub_any_shard_subscribers(),
                "publication fixture arms real normal and shard subscribers");
        replies.clear(); subscriber.fill_buf().clear();
        auto delivered = [&] { return std::string(subscriber.fill_buf().data(), subscriber.fill_buf().size()); };
        if (variant == "pub-prefix") {
            input(reader, wire({"SET", x, "changed"}) + wire({"PUBLISH", a, "signal"}) + wire({"SPUBLISH", b, "signal"}));
            parse(reader);
            require(reader.rob().dispatch_id() == first + 1 && !broad_all_finished(reader.rob()),
                    "publication waits for older non-publish effects");
            for (unsigned i = 0; i < 4; ++i) mail();
            require(delivered().empty(), "no signal is delivered before the older SET finishes");
            owners(); require(broad_all_finished(reader.rob()), "older SET completes without retirement");
            require(reader.rob().flush_id() == first, "publication prefix retains its completed SET reply");
            parse(reader);
            require(reader.rob().dispatch_id() == first + 3, "both publications admit after SET completion");
            for (unsigned i = 0; i < 8; ++i) mail();
            require(delivered().find("signal") != std::string::npos, "completed SET releases signal delivery");
            require(command(f, writer, {Slice("GET"), slice(x)}) == "$7\r\nchanged\r\n",
                    "signal recipient reads the older SET value");
        } else {
            // Two different homes plus a second channel at the first home. Mixed
            // PUBLISH/SPUBLISH must keep their producer FIFO at that home.
            input(reader, wire({"PUBLISH", a, "one"}) + wire({"SPUBLISH", b, "two"}) +
                          wire({"SPUBLISH", c, "three"}) + wire({"PUBLISH", a, "four"}) +
                          wire({"SET", x, "changed"}));
            parse(reader);
            require(reader.rob().dispatch_id() == first + 4 && reader.has_input(),
                    "consecutive publications reach different homes in one parse pass");
            require(f.io.pubsub_local_.at(reader.id()).pending == 4 &&
                        reader.barrier_held_by(BarrierOwner::Publish),
                    "four actual home results are outstanding");
            require(!reader.barrier_held_by(BarrierOwner::Scatter) && !reader.barrier_held_by(BarrierOwner::Broad),
                    "publications own only their dedicated conditional barrier");
            owners(); parse(reader);
            require(reader.rob().dispatch_id() == first + 4, "younger SET cannot dispatch before publish completion");
            // Complete the later local-home results first. The older remote
            // result still holds the suffix even though the last ROB publish is Done.
            f.io.pubsub_drain_events(); f.io.pubsub_pass_flush();
            require(f.io.pubsub_local_.at(reader.id()).pending == 1,
                    "out-of-order completion leaves exactly the remote home pending");
            parse(reader); owners();
            require(command(f, writer, {Slice("GET"), slice(x)}) ==
                        "$100\r\n" + value + "\r\n", "younger SET effect stays absent while a home is held");
            require(reader.rob().dispatch_id() == first + 4,
                    "every older publication must finish before the younger SET");
            const auto text = delivered();
            const auto p1 = text.find("one"), p3 = text.find("three"), p4 = text.find("four");
            require(p1 != std::string::npos && p3 != std::string::npos && p4 != std::string::npos &&
                        p1 < p3 && p3 < p4,
                    "same-home delivery keeps mixed publication order across channels");
            f.io.active_.erase(&reader); reader.set_in_active(false);
            home(remote).pubsub_drain_events(); home(remote).pubsub_pass_flush();
            f.io.pubsub_drain_events(); f.io.pubsub_pass_flush();
            require(broad_all_finished(reader.rob()) && reader.rob().flush_id() == first,
                    "all home results arrive while every publisher reply remains unretired");
            require(!reader.barrier_held_by(BarrierOwner::Publish) && reader.in_active() && reader.serve_pending(),
                    "last home result releases and wakes buffered input without retirement");
            // Exercise the actual buffered-input traversal after the completion
            // wake. No WB retirement, new input, or quiescence backstop runs.
            for (auto& client : clients) client->set_recv_armed(true);
            PassRequests traversal_budget;
            traversal_budget.allowance = kRobWindow;
            PassRequests* saved_budget = pass_requests_local;
            pass_requests_local = &traversal_budget;
            if constexpr (Fused) {
                if (r7) f.io.template r7_visit_active_rotating<false, false, Fused>();
                else f.io.template visit_active_rotating<false, false, Fused>();
            } else f.io.template visit_active_rotating<false, false, Fused>();
            pass_requests_local = saved_budget;
            for (auto& client : clients) client->set_recv_armed(false);
            require(reader.rob().dispatch_id() == first + 5 && !reader.has_input(),
                    "same-pass retry admits SET without reply retirement or an extra IO pass");
        }
        settle(reader);
        require(reader.rob().quiesced() && !reader.barrier_held_by(BarrierOwner::Publish),
                "publication batch fully drains");
        input(subscriber, wire({"UNSUBSCRIBE"})); settle(subscriber);
        input(subscriber, wire({"SUNSUBSCRIBE"})); settle(subscriber);
        for (unsigned i = 0; i < 4; ++i) mail();
        for (uint32_t tid : ios) home(tid).pubsub_shutdown_events();
    }
    std::printf("ARMED rl12pub %s %s %s rl%d at%u\n", variant.c_str(), r7 ? "r7" : "plain",
                Fused ? "1s" : "2s", local, atomic);
    cleanup(); return;
}
