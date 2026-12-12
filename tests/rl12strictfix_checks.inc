// Included inside strict_order_cycle: reuse its real parser/owners and cleanup.
// Every witness arms real production state before checking the forbidden step.
require(enabled || klass == "fix-f3-default", "strictfix witnesses select their ordering mode");
std::printf("ARMED rl12strictfix %s %s rl%d\n", klass.c_str(),
            r7 ? "r7" : Fused ? "plain" : "split", local);
std::fflush(stdout);
multi_bind_retry_lane(f.server, f.io_id);
auto clear_ready = [&] {
    while (!f.io.pending_serve_.empty()) {
        f.io.pending_serve_.front()->set_serve_pending(false);
        f.io.pending_serve_.pop_front();
    }
};
auto serve = [&] {
    return r7 ? f.io.template strict_serve<false, false, Fused, true>()
              : f.io.template strict_serve<false, false, Fused>();
};
// Other IO homes are manually stepped, never threaded or listening. Holding
// their mailbox is the existing fixture's deterministic notification delay.
auto homes = std::make_unique<IoLoop[]>(f.server.nthreads());
for (uint32_t tid : f.server.placement().ifid_threads()) {
    homes[tid].srv_ = &f.server;
    homes[tid].self_ = &f.server.thread(tid);
}
auto mail = [&] {
    for (uint32_t tid : f.server.placement().ifid_threads()) {
        IoLoop& io = tid == f.io_id ? f.io : homes[tid];
        io.pubsub_drain_events(); io.pubsub_pass_flush();
    }
};
auto settle = [&] {
    for (unsigned pass = 0; pass < 128; ++pass) {
        if (reader.rpos() < reader.rlen()) parse(reader);
        lane(); owners(); multi_owner_pass_entry(f.io); mail(); retire(reader);
        if (reader.rpos() == reader.rlen() && reader.rob().quiesced() &&
            f.io.pubsub_notification_chains_.empty()) return;
    }
    std::fprintf(stderr, "strictfix stalled: parsed=%u/%u rob=%llu/%llu state=%u barrier=%d chains=%zu local=%zu\n",
                 reader.rpos(), reader.rlen(), (unsigned long long)reader.rob().flush_id(),
                 (unsigned long long)reader.rob().dispatch_id(),
                 reader.rob().quiesced() ? 99u : (unsigned)reader.rob().at(reader.rob().flush_id()).state.load(),
                 reader.scatter_barrier(), f.io.pubsub_notification_chains_.size(), f.io.pubsub_local_events_.size());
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
    f.io.wb_config_.policy = klass.back() - '0';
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
    require(reader.rob().flush_id() == first + 2 && reader.rob().quiesced(),
            "F2 next serve completes without any new notice or backstop");
    clear_ready();
} else if (klass == "fix-f5") {
#if TOMO_STRICT_BUILD
    auto& store=f.server.shard(f.server.router().shard_of(FlatStore::hash_key(slice(x)))).store();
    require(store.atomic_script_pin(FlatStore::hash_key(slice(x)),slice(x)),"F5 MVCC write ARMED");
#endif
    input(reader, wire({"SET", x, "new"})); parse(reader);
    const uint64_t ticket = f.server.atomic_commit_reserve();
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
    f.io.pubsub_notification_enqueue(blocker);
    require(f.io.pubsub_local_events_.size() == 1, "F3 blocker request is parked before its home");
    auto* held = f.io.pubsub_local_events_.front(); f.io.pubsub_local_events_.pop_front();
    input(reader, wire({"PUBLISH", channel, "later"})); parse(reader);
    require(f.io.pubsub_notification_chains_.size() == 2 &&
                f.io.pubsub_local_.at(reader.id()).pending == 1,
            "F3 publisher really waits behind another notification chain");
    if (klass == "fix-f6-shutdown") {
        std::weak_ptr<void> completion = f.io.pubsub_notification_chains_.back()->completion_owner;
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
    }
    f.server.pubsub_active_channel_removed();
 } else if (klass == "fix-f4-tracking") {
    const uint32_t remote = f.server.placement().ifid_threads().front();
    const uint32_t target = remote == f.io_id ? f.server.placement().ifid_threads().back() : remote;
    require(target != f.io_id, "F4 tracking recipient is on a different IO");
    f.server.climon_tracking_added(); f.server.climon_set_tracking_io(target, true);
    f.io.refresh_notify_config(); f.io.climon_refresh_armed();
    for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) f.loops[tid].refresh_live_config();
    f.server.pubsub_active_channel_added();
    input(reader, wire({"MULTI"}) + wire({"SET", x, "new"}) +
                  wire({"PUBLISH", channel, "later"}) + wire({"EXEC"}));
    parse(reader); retire(reader); parse(reader); owners(); multi_owner_pass_entry(f.io);
    require(!f.io.pubsub_notification_chains_.empty(), "F4 tracking chain starts at transaction finalize");
    const auto tracking = f.io.pubsub_notification_chains_.front();
    require(!tracking->tracking_keys.empty() && tracking->tracking_keys.front().value == x &&
                tracking->tracking_pending.load() == 1,
            "F4 remote invalidation owns the FIFO ahead of the child PUBLISH");
    for (unsigned pass = 0; pass < 4; ++pass) {
        f.io.pubsub_drain_events(); multi_owner_pass_entry(f.io);
        require(f.io.pubsub_notification_chains_.front() == tracking && !reader.rob().strict_all_finished(),
                "F4 held tracking recipient prevents publication and EXEC acknowledgement");
    }
    settle();
    f.server.climon_set_tracking_io(target, false); f.server.climon_tracking_removed();
    f.server.pubsub_active_channel_removed();
} else if (klass == "fix-f4-prefix" || klass == "fix-f4-children") {
    f.server.set_notify_events(NOTIFY_KEYSPACE | NOTIFY_STRING);
    f.io.refresh_notify_config();
    for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) f.loops[tid].refresh_live_config();
    f.server.pubsub_active_channel_added();
    if (klass == "fix-f4-prefix") {
        input(reader, wire({"SET", x, "older"})); parse(reader); owners();
        require(reader.rob().strict_all_finished() && !reader.rob().quiesced(),
                "F4 older write is Done but policy-one retirement has not run");
        input(reader, wire({"MULTI"}) + wire({"PUBLISH", channel, "later"}) + wire({"EXEC"}));
        parse(reader);
        require(reader.rpos() < reader.rlen() && reader.rob().strict_all_finished(),
                "F4 EXEC waits for older notification retirement");
        retire(reader); settle();
    } else {
        input(reader, wire({"MULTI"}) + wire({"SET", x, "new"}) +
                      wire({"PUBLISH", channel, "later"}) + wire({"SET", y, "last"}) + wire({"EXEC"}));
        parse(reader); retire(reader); parse(reader); owners(); multi_owner_pass_entry(f.io);
        require(!f.io.pubsub_notification_chains_.empty(), "F4 committed EXEC has a delayed delivery chain");
        const auto& chain = f.io.pubsub_notification_chains_.front();
        // send moves the text out of the chain into its mailbox event. Inspect
        // the held real request, then leave it queued for the completion phase.
        bool first_is_keyspace = false;
        for (uint32_t tid : f.server.placement().ifid_threads()) {
            IoLoop& io = tid == f.io_id ? f.io : homes[tid];
            std::deque<PubSubEvent*> events;
            f.server.thread(tid).take_pubsub_events(events);
            for (auto* event : events) io.pubsub_local_events_.push_back(event);
            for (auto* event : io.pubsub_local_events_)
                if (event->kind == PubSubEventKind::NotificationRequest && event->notification == chain)
                    first_is_keyspace = event->channel == "__keyspace@0__:" + x && event->message == "set";
        }
        require(first_is_keyspace,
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
