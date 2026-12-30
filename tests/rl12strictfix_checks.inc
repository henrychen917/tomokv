// Included inside strict_order_cycle: reuse its real parser/owners and cleanup.
// Every witness arms real production state before checking the forbidden step.
require(enabled || klass == "fix-f3-default", "strictfix witnesses select their ordering mode");
std::printf("ARMED rl12strictfix %s %s rl%d\n", klass.c_str(),
            r7 ? "r7" : Fused ? "plain" : "split", local);
std::fflush(stdout);
multi_bind_retry_lane(f.server, f.io_id);
require(f.io.ring_.init(8), "strictfix mailbox initialized");
auto clear_ready = [&] {
    while (!f.io.pending_serve_.empty()) {
        f.io.pending_serve_.front()->set_serve_pending(false);
        f.io.pending_serve_.pop_front();
    }
};
auto serve = [&] {
    return f.io.template strict_serve<false, false, Fused>();
};
// Other IO homes are manually stepped, never threaded or listening. Holding
// their mailbox is the existing fixture's deterministic notification delay.
auto homes = std::make_unique<IoLoop[]>(f.server.nthreads());
for (uint32_t tid : f.server.placement().ifid_threads()) {
    homes[tid].srv_ = &f.server;
    homes[tid].self_ = &f.server.thread(tid);
    require(homes[tid].ring_.init(8), "strictfix home mailbox initialized");
}
auto mail = [&] {
    for (uint32_t tid : f.server.placement().ifid_threads()) {
        IoLoop& io = tid == f.io_id ? f.io : homes[tid];
        io.pubsub_drain_events(); io.pubsub_pass_flush();
    }
};
// The mailbox of a worker, opened: what lies there is found by the test, and by the worker at its next pass.
auto letters = [&](uint32_t tid) -> std::deque<PubSubEvent*>& {
    IoLoop& io = tid == f.io_id ? f.io : homes[tid];
    std::deque<PubSubEvent*> events;
    f.server.thread(tid).take_pubsub_events(events);
    for (auto* event : events) io.pubsub_local_events_.push_back(event);
    return io.pubsub_local_events_;
};
auto settle = [&] {
    for (unsigned pass = 0; pass < 128; ++pass) {
        if (reader.has_input()) parse(reader);
        lane(); owners(); multi_owner_pass_entry(f.io); mail(); retire(reader);
        if (!reader.has_input() && reader.rob().quiesced() &&
            !f.server.notify_backlog(f.io_id).load()) return;
    }
    std::fprintf(stderr, "strictfix stalled: parsed=%u/%u rob=%llu/%llu state=%u barrier=%d chains=%llu bytes local=%zu\n",
                 reader.rpos(), reader.rlen(), (unsigned long long)reader.rob().flush_id(),
                 (unsigned long long)reader.rob().dispatch_id(),
                 reader.rob().quiesced() ? 99u : (unsigned)reader.rob().at(reader.rob().flush_id()).state.load(),
                 reader.scatter_barrier(), (unsigned long long)f.server.notify_backlog(f.io_id).load(),
                 f.io.pubsub_local_events_.size());
    require(false, "strictfix bounded completion without backstop");
};
std::string channel;
for (unsigned i = 0; i < 10000; ++i) {
    channel = "strictfix-home-" + std::to_string(i);
    if (f.io.pubsub_home_for(channel) == f.io_id) break;
}
require(f.io.pubsub_home_for(channel) == f.io_id, "strictfix local channel home");
if (klass.starts_with("fix-f2")) {
    clear_ready();
    // The historical wb selectors now share the release writeback policy.
    f.io.wb_.bind(&f.io.ring_, nullptr, [](void*, int32_t, const char*) {},
        nullptr, [](void*, Client&, Op&) {},
        f.server.client_obuf_armed_ptr(), nullptr, [](void*, Client&) { return true; },
        &f.io.cached_now_s_, &f.io.self_->sig());
    // Empty encoded replies exercise the production drain without a kernel send.
    auto& prefix = prepare(reader, {Slice("PING")}, f.server);
    prefix.state.store(OpState::Done, std::memory_order_release); reader.rob().publish();
    auto& write = prepare(reader, {Slice("SET"), slice(x), Slice("new")}, f.server);
    write.state.store(OpState::Done, std::memory_order_release); reader.rob().publish();
    const uint64_t ticket = f.server.atomic_commit_reserve();
#if TOMO_STRICT_BUILD
    write.ord_record_x(ticket); // Rule R depends on this write's X, not drawn.
#endif
    require(f.server.atomic_snapshot() < ticket && f.io.strict_retire_limit(reader) == first + 1,
            "F2 real commit window holds a write after a completed read prefix");
    f.io.enqueue_serve(&reader);
    serve();
    require(reader.rob().flush_id() == first + 1,
            "F2 serve retires exactly its allowed prefix");
    require(reader.serve_pending() && f.io.pending_serve_.size() == 1,
            "F2 partial ack cut keeps the client queued in every policy");

#if TOMO_STRICT_BUILD
    f.server.atomic_commit_publish(ticket);
#else
    f.server.atomic_commit_publish();
#endif

    serve();
    // An empty window starts again at its first slot.
    require(reader.rob().flush_id() >= first + 2 && reader.rob().quiesced(),
            "F2 next serve completes without any new notice or backstop");
    clear_ready();
} else if (klass == "fix-f5") {
#if TOMO_STRICT_BUILD
    auto& store=f.server.shard(f.server.router().shard_of(FlatStore::hash_key(slice(x)))).store();
    require(store.atomic_script_pin(FlatStore::hash_key(slice(x)),slice(x)),"F5 MVCC write ARMED");
#endif
    input(reader, wire({"SET", x, "new"})); parse(reader);
    const uint64_t ticket = f.server.atomic_commit_reserve();
    // This thread plays the other worker too. The clock of commands has to go on by now, and must not wait for it.
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    owners();
    require(reader.rob().strict_all_finished() && f.server.atomic_snapshot() < ticket,
            "F5 Done strict write exists inside an open commit bracket");
    f.io.script_busy_active_ = true; f.io.script_busy_client_ = &writer;
    require(!f.io.script_busy_can_serve(&reader),
            "F5 busy-script direct WB gate holds the invisible acknowledgement");

#if TOMO_STRICT_BUILD
    f.server.atomic_commit_publish(ticket);
#else
    f.server.atomic_commit_publish();
#endif

    require(f.io.script_busy_can_serve(&reader), "F5 busy-script WB resumes when visible");
    f.io.script_busy_active_ = false; f.io.script_busy_client_ = nullptr;
    finish(reader);
#if TOMO_STRICT_BUILD
    store.atomic_script_unpin(FlatStore::hash_key(slice(x)),slice(x));
#endif
 } else if (klass == "fix-f3-default") {
    require(!f.server.cfg().strict_order, "F3 default witness boots with strict ordering off");
    f.server.pubsub_active_channel_added();
    auto& publish = prepare(reader, {Slice("PUBLISH"), slice(channel), Slice("pending")}, f.server);
    require(f.io.pubsub_start_command(&reader, publish) == IoLoop::PubSubStartResult::Async,
            "F3 default publish enters the ordinary home-request FIFO");
    reader.mark_closing(); f.io.pubsub_disconnect_ready(&reader);
    for (uint32_t tid : f.server.placement().ifid_threads())
        if (tid != f.io_id) homes[tid].pubsub_drain_events();
    f.io.pubsub_drain_events();
    require(f.io.pubsub_local_.at(reader.id()).cleanup_done &&
                f.io.pubsub_local_.at(reader.id()).pending == 1 && !f.io.pubsub_outbox_dirty_.empty(),
            "F3 default cleanup can precede the home's batched publish result");
    require(!f.io.pubsub_disconnect_ready(&reader),
            "F3 completed cleanup cannot release a pending publisher");
    f.io.pubsub_pass_flush(); retire(reader);
    require(f.io.pubsub_disconnect_ready(&reader), "F3 default publisher drains at its ordinary pass boundary");
    f.server.pubsub_active_channel_removed();
} else if (klass == "fix-f3" || klass == "fix-f6-shutdown") {
    f.server.pubsub_active_channel_added(); f.io.notify_config_armed_ = true;
    auto blocker = std::make_shared<PubSubNotificationChain>();
    blocker->items.push_back({channel, "older"});
    // An event of an earlier command of this connection.
    blocker->turn = NotifyTurn(now_ticks());
    reader.events_ahead() = std::make_unique<NotifyAhead>(NotifyAhead{blocker->turn.place(), {}});
    f.io.pubsub_notification_enqueue(blocker);
    require(letters(f.io_id).size() == 1, "F3 blocker request is parked before its home");
    auto* held = f.io.pubsub_local_events_.front(); f.io.pubsub_local_events_.pop_front();
    // Links for one home follow each other there. This one goes to another home, which holds it back.
    std::string elsewhere;
    for (unsigned i = 0;; ++i)
        if (elsewhere = "strictfix-other-" + std::to_string(i);
            f.io.pubsub_home_for(elsewhere) != f.io_id) break;
    input(reader, wire({"PUBLISH", elsewhere, "later"})); parse(reader);
    auto& away = homes[f.io.pubsub_home_for(elsewhere)];
    away.pubsub_drain_events();
    const PubSubNotificationChain* const waiting = blocker->turn.place()->followers.get();
    require(waiting && waiting->arrived && !waiting->arrived->next && waiting->arrived->channel == elsewhere &&
                away.pubsub_holds_first_ == waiting && letters(f.io_id).empty() &&
                f.io.pubsub_local_.at(reader.id()).pending == 1,
            "F3 publisher really waits behind another notification chain");
    if (klass == "fix-f6-shutdown") {
        std::weak_ptr<void> completion = waiting->completion_owner;
        require(!completion.expired(), "F6 pending publish completion has an owning lifetime");
        f.io.pubsub_delete_event(held); blocker.reset();
        f.io.pubsub_shutdown_events();
        require(completion.expired(), "F6 shutdown frees an uncompleted publish context");
        reader.rob().at(first).state.store(OpState::Done, std::memory_order_release);
        f.io.pubsub_local_.clear(); f.server.pubsub_pending_finished(); retire(reader);
    } else {
        reader.mark_closing();
        require(!f.io.pubsub_disconnect_ready(&reader), "F3 cleanup starts with pending publisher");
        for (unsigned pass = 0; pass < 8; ++pass) mail();
        require(f.io.pubsub_local_.at(reader.id()).cleanup_done &&
                    f.io.pubsub_local_.at(reader.id()).pending == 1 &&
                    reader.rob().at(first).state.load() != OpState::Done,
                "F3 every cleanup home finishes before the chain is released");
        require(!f.io.pubsub_disconnect_ready(&reader) && f.io.pubsub_local_.contains(reader.id()),
                "F3 completed cleanup cannot release a pending publisher");
        f.io.pubsub_local_events_.push_back(held);
        for (unsigned pass = 0; pass < 8; ++pass) mail();
        require(reader.rob().strict_all_finished() &&
                    f.io.pubsub_local_.at(reader.id()).pending == 0,
                "F3 chain completes safely after disconnect cleanup");
        retire(reader);
        require(f.io.pubsub_disconnect_ready(&reader), "F3 publisher can be released after completion");
        // Not the length of a line ends a wait, but a worker that stands in one pass, or a unit not retired.
        const uint32_t home = away.self_->id();
        const uint64_t limit = f.server.script_time_limit(home);
        auto& pass = f.server.thread(f.io_id).sig().iterations;
        away.cached_now_ms_ = limit;  // no loop runs here that would read the clock
        for (const bool retired : {true, false}) {
            NotifyTurn late(now_ticks());
            late.place()->retired = retired;
            auto behind = std::make_shared<PubSubNotificationChain>();
            behind->turn = NotifyTurn(now_ticks());
            behind->items.push_back({elsewhere, "later"});
            pass = 1;
            require(limit && behind->turn.place()->follow(late.place()), "F3 a unit stands behind another one");
            f.io.pubsub_notification_enqueue(behind);
            away.pubsub_drain_events();
            require(away.pubsub_holds_first_ == behind.get(), "F3 the home holds it back");
            const uint64_t due = behind->held_since + limit;
            require(away.pubsub_give_up(due - 1) == due - 1 + limit && away.pubsub_holds_first_ == behind.get(),
                    "F3 nobody is given up before the limit");
            pass = 2;
            require(away.pubsub_give_up(due) == (retired ? due + limit : 0) &&
                        away.pubsub_holds_first_ == (retired ? behind.get() : nullptr),
                    "F3 a line that moves is waited for, but not a unit that has not retired");
            require(!retired || (!away.pubsub_give_up(due + limit) && !away.pubsub_holds_first_),
                    "F3 nobody waits longer for a worker that stands");
            for (unsigned pass = 0; pass < 8; ++pass) mail();
            require(behind->index == 1 && !behind->under_way && !behind->arrived, "F3 what was held goes");
            pass = 0;
        }
    }
    f.server.pubsub_active_channel_removed();
 } else if (klass == "fix-f4-tracking") {
    // D-W1 routes by the keys a particular IO holds. The global IO bit
    // alone says nothing about x. Give the recipient a real RESP3 cache.
    const auto target = f.server.placement().ifid_threads().front();
    require(target != f.io_id, "F4 tracking recipient is on a different IO");
    auto& home = homes[target];
    Client cache(-1);
    cache.set_id(23);
    cache.set_resp3(true);
    cache.set_ifid_thread(target);
    cache.set_wb_slot(home.self_->assign_wb_slot(&cache));
    auto& tracking = home.climon_conn_get(&cache);
    tracking.tracking_on = true;
    ++home.climon_local_trackers_;
    command_client_directory_add(&cache, target);
    f.server.climon_tracking_added(); f.server.climon_set_tracking_io(target, true);
    f.io.refresh_notify_config(); f.io.climon_refresh_armed();
    for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) f.loops[tid].refresh_live_config();
    f.server.pubsub_active_channel_added();
    notify_subscription("__key*", true, true);

    const std::string push = ">2\r\n$10\r\ninvalidate\r\n";
    const std::string keyed = push + "*1\r\n$" + std::to_string(x.size()) + "\r\n" + x + "\r\n";
    const auto limit = f.server.pubsub_hard_limit(), room = f.server.pubsub_room_limit();
    auto& inbox = f.server.pubsub_inbox(target);
    const auto next = f.server.placement().ifid_threads()[1];
    require(next != target && next != f.io_id, "F4 REDIRECT uses a third IO");
    Client redirect(-1);
    redirect.set_id(24);
    redirect.set_resp3(true);
    redirect.set_ifid_thread(next);
    redirect.set_wb_slot(homes[next].self_->assign_wb_slot(&redirect));
    homes[next].climon_conn_get(&redirect);
    command_client_directory_add(&redirect, next);
    // What a worker has sent in one pass is room again in the next.
    auto end_pass = [](IoLoop& io) {
        for (unsigned pass = 0; pass < 2; ++pass) {
            io.self_->sig().iterations++;
            io.pubsub_pass_flush();
        }
    };
    auto check = [&](bool full, bool lost, const char* value, bool move = false) {
        require(!tracking_route(slice(x)).contains(target) && !inbox.held(), "F4 clean route and inbox");
        home.tracking_register_key(cache.id(), x, {tracking_clock_observe(), 0});
        require(tracking_route(slice(x)).contains(target) && tracking.tracking_enrolled.contains(x),
                "F4 remote registration armed");
        auto& recipient = tracking.redirect ? redirect : cache;
        const auto before = recipient.fill_buf().size();
        const auto bound = lost ? keyed.size() - 1 : keyed.size();
        f.server.live_obuf_pubsub_hard_.store(bound);
        f.server.live_pubsub_room_.store(bound);
        if (full)
            require(inbox.reserve(bound, bound, bound) == bound, "F4 destination inbox full");
        auto& redirected = f.server.pubsub_inbox(next);
        if (tracking.redirect)
            require(redirected.reserve(bound, bound, bound) == bound, "F4 REDIRECT inbox full");
        input(reader, wire({"MULTI"}) + wire({"SET", x, value}) +
                      wire({"PUBLISH", channel, "later"}) + wire({"EXEC"}));
        parse(reader); retire(reader); parse(reader); owners(); multi_owner_pass_entry(f.io);
        const auto& arrived = letters(target);
        const auto chain = arrived.size() == 1 ? arrived.front()->notification : nullptr;
        std::printf("F4 %s keys=%zu pending=%u inbox=%llu\n", value, chain ? chain->tracking_keys.size() : 0,
                    chain ? unsigned(chain->tracking_pending.load()) : 0, (unsigned long long)inbox.held());
        std::fflush(stdout);
        require(chain && (lost ? chain->tracking_flush : (chain->tracking_keys.size() == 1 &&
                                                chain->tracking_keys.front().value == x)) &&
                    chain->tracking_pending.load() == 1,
                "F4 remote invalidation owns the FIFO ahead of the child PUBLISH");
        require(inbox.held() == (lost ? 0 : bound), "F4 exact destination byte charge");
        for (unsigned pass = 0; pass < 4; ++pass) {
            f.io.pubsub_drain_events(); f.io.pubsub_pass_flush(); multi_owner_pass_entry(f.io);
            require(chain->tracking_pending.load() == 1 && f.io.pubsub_local_events_.empty() &&
                        !reader.rob().strict_all_finished() && recipient.fill_buf().size() == before,
                    "F4 held tracking recipient prevents publication and EXEC acknowledgement");
        }
        if (move) {
            // The keyless control is already queued to the old owner. Move
            // the actual registration before that IO can consume it.
            IoLoop::ClientMigration migration;
            migration.client = &cache;
            migration.destination = next;
            std::string error;
            require(home.client_routing_prepare(migration, error), "F4 prepare routing move");
            home.client_routing_commit_extract(migration);
            home.self_->release_wb_slot(cache.wb_slot());
            cache.set_ifid_thread(next);
            cache.set_wb_slot(homes[next].self_->assign_wb_slot(&cache));
            require(homes[next].client_routing_install(migration.routing, &cache, target) &&
                        home.tracking_moved_to().contains(next) &&
                        homes[next].climon_conn_get(&cache).tracking_enrolled.contains(x),
                    "F4 registration arrived with the old route open");
        }
        home.pubsub_drain_events();
        if (move) {
            f.io.pubsub_drain_events(); multi_owner_pass_entry(f.io);
            require(chain->tracking_pending.load() == 1 && !reader.rob().strict_all_finished() &&
                        recipient.fill_buf().size() == before,
                    "F4 forwarded flush retains the stage until the new owner drains");
            homes[next].pubsub_drain_events();
        }
        if (tracking.redirect) {
            home.pubsub_pass_flush();
            f.io.pubsub_drain_events(); multi_owner_pass_entry(f.io);
            require(tracking.tracking_flush && chain->tracking_pending.load() == 1 &&
                        !reader.rob().strict_all_finished() && recipient.fill_buf().size() == before,
                    "F4 denied REDIRECT retains the strict stage");
            homes[next].pubsub_return_room(next, bound);
            home.pubsub_pass_flush();
            require(!tracking.tracking_flush && redirected.held() && redirected.held() <= bound,
                    "F4 REDIRECT resumes within destination room");
            homes[next].pubsub_drain_events();
        }
        const std::string expected = full || lost || tracking.redirect ? push + "_\r\n" : keyed;
        auto received = [&] {
            return std::string(recipient.fill_buf().data() + before, recipient.fill_buf().size() - before);
        };
        require(received() == expected && !tracking.tracking_enrolled.contains(x) &&
                    !chain->tracking_pending.load() && !reader.rob().strict_all_finished(),
                "F4 cache invalidation is staged before the coordinator resumes");
        if (full) home.pubsub_return_room(target, bound);
        end_pass(home);
        require(!inbox.held(), "F4 releases exactly the charged bytes");
        f.io.pubsub_drain_events(); multi_owner_pass_entry(f.io);
        require(letters(f.io_id).size() == 1 &&
                    f.io.pubsub_local_events_.front()->notification != chain &&
                    f.io.pubsub_local_events_.front()->kind == PubSubEventKind::NotificationRequest &&
                    f.io.pubsub_local_events_.front()->message == "later",
                "F4 child PUBLISH starts after the invalidation acknowledgement");
        settle();
        mail();  // retirement must not queue a duplicate pass-boundary flush
        end_pass(homes[next]);
        require(!redirected.held() && received() == expected && !replies.empty() && replies.back() == "*2\r\n+OK\r\n:0\r\n",
                "F4 one invalidation and the committed EXEC reply");
    };
    check(false, false, "new");
    check(true, false, "full");
    check(false, true, "lost");
    tracking.redirect = redirect.id();
    check(false, false, "redirect");
    tracking.redirect = 0;
    check(true, false, "moved", true);
    mail(); mail();
    require(!home.tracking_moved_to() && !homes[next].routing_arrived_.contains(cache.id()),
            "F4 old route closed after forwarding");
    command_client_directory_remove(cache.id());
    command_client_directory_remove(redirect.id());
    homes[next].self_->release_wb_slot(redirect.wb_slot());
    f.server.live_obuf_pubsub_hard_.store(limit);
    f.server.live_pubsub_room_.store(room);
    homes[next].self_->release_wb_slot(cache.wb_slot());
    f.server.climon_set_tracking_io(next, false); f.server.climon_tracking_removed();
    f.server.pubsub_active_channel_removed();
} else if (klass == "fix-f4-prefix" || klass == "fix-f4-children") {
    f.server.set_notify_events(NOTIFY_KEYSPACE | NOTIFY_STRING);
    f.io.refresh_notify_config();
    for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) f.loops[tid].refresh_live_config();
    f.server.pubsub_active_channel_added();
    notify_subscription("__key*", true, true);
    if (klass == "fix-f4-prefix") {
        input(reader, wire({"SET", x, "older"})); parse(reader); owners();
        require(reader.rob().strict_all_finished() && !reader.rob().quiesced(),
                "F4 older write is Done but policy-one retirement has not run");
        input(reader, wire({"MULTI"}) + wire({"PUBLISH", channel, "later"}) + wire({"EXEC"}));
        parse(reader);
        require(reader.has_input() && reader.rob().strict_all_finished(),
                "F4 EXEC waits for older notification retirement");
        retire(reader); settle();
    } else {
        input(reader, wire({"MULTI"}) + wire({"SET", x, "new"}) +
                      wire({"PUBLISH", channel, "later"}) + wire({"SET", y, "last"}) + wire({"EXEC"}));
        parse(reader); retire(reader); parse(reader); owners(); multi_owner_pass_entry(f.io);
        // send moves the text out of the chain into its mailbox event. Inspect
        // the held real request, then leave it queued for the completion phase.
        unsigned requests = 0;
        bool first_is_keyspace = false;
        for (uint32_t tid : f.server.placement().ifid_threads())
            for (auto* event : letters(tid)) {
                if (event->kind != PubSubEventKind::NotificationRequest) continue;
                ++requests;
                first_is_keyspace = event->channel == "__keyspace@0__:" + x && event->message == "set";
            }
        require(requests == 1 && first_is_keyspace,
                "F4 EXEC child keyspace event enters delivery before its PUBLISH");
        settle();
    }
    f.server.pubsub_active_channel_removed();
} else if (klass == "fix-f6-latency") {
    f.server.set_latency_tracking(true); latency_tracking_reset();
    f.io.refresh_notify_config();
    f.io.notify_config_armed_ = true;
    input(reader, wire({"PUBLISH", channel, "timed"})); parse(reader); finish(reader);
    Op histogram;
    histogram.push_arg(Slice("LATENCY")); histogram.push_arg(Slice("HISTOGRAM"));
    histogram.push_arg(Slice("PUBLISH")); latency_tracking_histogram(histogram);
    const std::string result(histogram.reply.data(), histogram.reply.size());
    require(result.find("publish") != std::string::npos && result.find("calls") != std::string::npos,
            "F6 chained publish records its latency histogram");
    f.server.set_latency_tracking(false); latency_tracking_reset();
} else require(false, "known strictfix witness");
for (uint32_t tid : f.server.placement().ifid_threads()) homes[tid].pubsub_shutdown_events();
