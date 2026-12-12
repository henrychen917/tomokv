// Deterministic schedules on the production parser, executor, scatter and ROB.
// Each named variant emits exactly one ARMED line. No worker or listener starts.
// Hooks only interleave real store/publication operations at otherwise concurrent
// boundaries; no hook supplies the verdict or replaces a mechanism.
inline static std::function<void()> strict_order_interleave;
static void strict_order_after_cut() { strict_order_interleave(); }
static void strict_order_before_inline(Op&) { strict_order_interleave(); }

template <bool Fused>
static void strict_order_cycle(const std::string& klass, bool r7, bool local, bool enabled) {
    Fixture<Fused> f(false, 8, 16, 1, 6, local, -1, 1, enabled);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "strict default ACL");
    if (r7) {
        f.server.reorder_learn_storage_ = std::make_unique<r7::ReorderLearn>(f.server.nthreads());
        for (unsigned i = 0; i < command_registry_size(); ++i)
            if (const auto* spec = command_registry_at(i))
                f.server.reorder_learn_storage_->register_command(*spec);
    }
    if constexpr (Fused) {
        f.io.fused_executor_ = &f.loops[f.io_id];
        if (local) {
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                auto& loop = f.loops[tid];
                auto& thread = f.server.thread(tid);
                loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
                auto& lane = loop.read_local_impl();
                lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
                lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(kInboxSlots);
                require(lane.deferred.init(&f.server, &thread), "strict QSBR sink");
                thread.bind_read_local_retire_sink(*lane.deferred.sink());
                for (Shard* shard : thread.shards())
                    shard->store().configure_read_local(true, *lane.deferred.sink());
                loop.bind_fused_completion(nullptr, [](void*, Client*) {});
            }
            f.server.thread(f.io_id).set_read_local_lane_active(true);
            f.server.thread(f.io_id).publish_read_local_tick(f.server.read_local_epoch());
            f.loops[f.io_id].bind_read_local_demotion(&f.io,
                [](void* p, Client* c, const uint64_t* ids, const ReadLocalFallbackReason* reasons,
                   uint32_t n, uint32_t& demoted) {
                    return static_cast<IoLoop*>(p)->fused_demote_local_read_batch(c, ids, reasons, n, demoted);
                });
        }
    }
    f.io.refresh_notify_config();
    std::vector<std::unique_ptr<Client>> clients;
    auto connect = [&](uint64_t id) -> Client& {
        clients.push_back(std::make_unique<Client>(-1));
        auto& c = *clients.back(); f.client(c); c.set_id(id);
        command_client_connected(&c, "127.0.0.1:26099", "127.0.0.1:26000", false, 1000);
        return c;
    };
    Client& reader = connect(21);
    Client& writer = connect(22);
    const auto x = f.key(f.server.thread(f.source).shards().front()->id());
    const auto y = f.key(f.server.thread(f.destination).shards().front()->id());
    require(x != y, "strict keys have different owners");
    auto& store = f.server.shard(f.server.router().shard_of(FlatStore::hash_key(slice(x)))).store();
    const auto hash = FlatStore::hash_key(slice(x));
    command(f, writer, {Slice("SET"), slice(x), Slice("old")});
    command(f, writer, {Slice("SET"), slice(y), Slice("old")});
    auto wire = [](std::initializer_list<std::string> args) {
        std::string out = "*" + std::to_string(args.size()) + "\r\n";
        for (const auto& a : args) out += "$" + std::to_string(a.size()) + "\r\n" + a + "\r\n";
        return out;
    };
    auto input = [&](Client& c, const std::string& text) {
        require(c.rpos() == c.rlen(), "strict append follows parsed prefix");
        if (c.rob().quiesced()) c.reset_rbuf_at_quiescence();
        size_t available = 0;
        require(c.read_space_impl<false>(text.size(), available, true, 1u << 20, 0) &&
                    available >= text.size(), "strict input space");
        std::memcpy(c.rbuf() + c.rlen(), text.data(), text.size());
        c.commit_read(text.size());
    };
    auto parse = [&](Client& c) {
        constexpr uint32_t batch = Fused ? kGenthreadIfidBatchOps : 0;
        if constexpr (Fused) if (r7) return f.io.template r7_parse_entry<false, batch>(&c);
        return f.io.template parse_entry<false, batch>(&c);
    };
    auto owners = [&] {
        for (unsigned round = 0; round < 8; ++round)
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                auto& loop = f.loops[tid];
                loop.service_multi_retries();
                loop.service_atomic_deferred();
                loop.service_xshard_retries();
                if (loop.xshard_retries_.empty()) loop.service_ordered_deferred();
                if (loop.xshard_retries_.empty() && loop.ordered_deferred_.empty()) loop.drain_tasks(true);
                loop.flush_xshard_commits();
            }
    };
    auto lane = [&] {
        if constexpr (Fused) if (local) f.loops[f.io_id].drain_local_reads();
    };
    std::vector<std::string> replies;
    auto retire = [&](Client& c) {
        c.rob().drain([&](Op& op) {
            NotifyBatch* notifications = notify_take_batch(op);
            if (op.has_scatter_state())
                xshard_retire(f.server, f.server.thread(f.io_id), f.io.ring_, c, op,
                              f.io.scatter_pool_, f.io_id, nullptr, nullptr, nullptr);
            if (op.has_multi_state()) multi_retire_entry(f.io, c, op);
            if (notifications) notify_retire_batch_entry(f.io, notifications, c.id());
            std::string out;
            if (op.direct_len) out.assign(op.direct, op.direct_len);
            out.append(op.reply.data(), op.reply.size());
            if (op.reply_code_) {
                char b[64]; out.append(b, format_reply_code(b, op.reply_code_, op.reply_ival_));
            }
            if (op.zc_ptr) {
                out.append(op.zc_ptr, op.zc_len); out += "\r\n";
                f.server.shard(op.zc_shard).store().unborrow(op.zc_ptr); op.zc_ptr = nullptr;
            }
            replies.push_back(out);
        });
        if (c.rob().plain_hold().live())
            f.io.scatter_pool_.plain_hold_retire(f.server, c.rob().plain_hold(),
                                                c.rob().flush_id(), c.rob().quiesced(), f.io_id);
        if (c.rob().quiesced()) c.barrier_release_quiesced();
#if TOMO_STRICT_BUILD
        // Same step as flush_ready: a frame refused with atomic backpressure
        // (admission, cut window, or the strict key-scoped hold) is re-parsed
        // once the window admits it.
        if (c.atomic_backpressure()) script_window_resume(f.server, f.io.scatter_pool_, f.io_id, c);
#endif
    };
    auto finish = [&](Client& c) {
        for (unsigned pass = 0; pass < 128 && (c.rpos() != c.rlen() || !c.rob().quiesced()); ++pass) {
            if (c.rpos() != c.rlen()) parse(c);
            lane(); owners(); multi_owner_pass_entry(f.io); f.io.pubsub_drain_events(); f.io.pubsub_pass_flush(); retire(c);
        }
        if (c.rpos() != c.rlen() || !c.rob().quiesced()) {
            std::fprintf(stderr, "strict progress: rpos=%u rlen=%u dispatch=%llu flush=%llu barrier=%d state=%u\n",
                         c.rpos(), c.rlen(), (unsigned long long)c.rob().dispatch_id(),
                         (unsigned long long)c.rob().flush_id(), c.scatter_barrier(),
                         (unsigned)c.rob().at(c.rob().flush_id()).state.load());
            std::fprintf(stderr, "pubsub pending=%zu local=%zu events=%zu dirty=%zu cmd=%.*s id=%llu self=%u\n",
                         f.io.pubsub_pending_.size(), f.io.pubsub_local_.size(),
                         f.io.pubsub_local_events_.size(), f.io.pubsub_outbox_dirty_.size(),
                         c.rob().at(c.rob().flush_id()).cmd_name().n,
                         c.rob().at(c.rob().flush_id()).cmd_name().p,
                         (unsigned long long)c.id(), f.io.self_->id());
        }
        require(c.rpos() == c.rlen() && c.rob().quiesced(), "strict schedule makes bounded progress");
    };
    // Arm the existing RYOW bookkeeping before recording the schedule's frontiers.
    input(reader, wire({"GET", y})); finish(reader); replies.clear();
    const auto first = reader.rob().dispatch_id();
    bool fake_subscriber = false;
    std::printf("ARMED strictorder %s %s rl%d so%d\n", klass.c_str(),
                r7 ? "r7" : Fused ? "plain" : "split", local, enabled);
    std::fflush(stdout);

#if TOMO_STRICT_BUILD
    if (klass == "strict3mget-corr-local") {
        require(local && enabled && Fused, "local CoRR fixture armed");
        multi_bind_retry_lane(f.server, f.io_id);
        require(store.atomic_script_pin(hash, slice(x)), "local CoRR retained version ARMED");
        // MKOPT: the lean reader retries its own scatter wave (no EXEC retry counter).
        const auto lean_retries = order::test_strict_lean_retries.load();
        input(reader, wire({"MGET", x, y}) + wire({"GET", x})); parse(reader);
        require(reader.rob().dispatch_id() == first + 1 && reader.rpos() < reader.rlen(),
                "local younger GET held at its original position");
        // MKOPT: the lean reader validates when its last fragment completes. x's owner reads
        // first, the write lands, then y's owner completes the wave: round 2 sees x's mark move.
        f.loops[f.source].drain_tasks(true);
        require(command(f, writer, {Slice("SET"), slice(x), Slice("new")}) == "+OK\r\n",
                "local CoRR intervening write");
        f.loops[f.destination].drain_tasks(true);
        for (unsigned pass = 0; pass < 128 && reader.rob().at(first).state.load() != OpState::Done; ++pass) {
            owners(); multi_owner_pass_entry(f.io);
        }
        require(reader.rob().at(first).state.load() == OpState::Done &&
                order::test_strict_lean_retries.load() > lean_retries, "MGET retry actually fired ARMED");
        retire(reader);
        require(replies.size() == 1 && replies[0] == "*2\r\n$3\r\nnew\r\n$3\r\nold\r\n",
                "retried MGET returned the newer x");
        store.atomic_script_unpin(hash, slice(x));
        for (unsigned pass = 0; pass < 128 && store.atomic_has_record(hash, slice(x)); ++pass)
            f.loops[f.source].atomic_cleanup_cycle(256);
        require(!store.atomic_has_record(hash, slice(x)), "younger GET can use read-local ARMED");
        const auto hits = f.server.thread(f.io_id).read_local_stats().hits;
        finish(reader);
        require(replies.size() == 2 && replies[1] == "$3\r\nnew\r\n" &&
                f.server.thread(f.io_id).read_local_stats().hits > hits,
                "younger actual read-local GET never goes backwards");
    } else
#endif
    if (klass.starts_with("fix-")) {
#include "rl12strictfix_checks.inc"
    } else if (klass == "busy") {
        input(reader, wire({"STRLEN", x})); parse(reader);
        require(!reader.rob().strict_all_finished(), "busy witness has unfinished owner work");
        f.io.script_busy_active_ = true; f.io.script_busy_client_ = &writer;
        input(reader, wire({"HELLO", "2"})); const auto pos = reader.rpos();
        // Exercise the direct script-service ingress, not the ordinary parser.
        const auto result = f.io.script_busy_parse_entry(&reader);
        require(reader.rpos() == pos, "busy service preserves the broad command fence in both modes");
        if (enabled) require(result == IoLoop::DispatchResult::NeedInput, "busy owner waiter does not spin");
        owners();
        require(!reader.rob().quiesced(), "busy completion resumes before reply retirement");
        f.io.script_busy_parse_entry(&reader);
        require(reader.rpos() == reader.rlen(), "busy owner completion wakes the retained frame");
        f.io.script_busy_active_ = false; f.io.script_busy_client_ = nullptr; f.io.script_busy_first_.clear();
        finish(reader);
    } else if (klass == "busy-watermark") {
        const uint64_t ticket = f.server.atomic_commit_reserve();
        require(f.server.atomic_snapshot() < ticket, "busy commit window really open");
        f.io.script_busy_active_ = true; f.io.script_busy_client_ = &writer;
        input(reader, wire({"PING"})); const auto pos = reader.rpos();
        parse(reader);
        require((reader.rpos() == pos) == enabled, "watermark blocks exactly strict frames");
        if (enabled) {
            require(f.io.script_busy_parse_entry(&reader) == IoLoop::DispatchResult::Progress &&
                    reader.rpos() == pos, "direct busy service also waits for watermark");
        }

#if TOMO_STRICT_BUILD
        f.server.atomic_commit_publish(ticket);
#else
        f.server.atomic_commit_publish();
#endif
 f.io.script_busy_parse_entry(&reader);
        require(reader.rpos() == reader.rlen(), "busy watermark completion admits frame");
        f.io.script_busy_active_ = false; f.io.script_busy_client_ = nullptr; f.io.script_busy_first_.clear();
        finish(reader);
    } else if (klass == "watermark") {
        const uint64_t ticket = f.server.atomic_commit_reserve();
        require(f.server.atomic_snapshot() < ticket, "strict commit window really open");
        input(reader, wire({"STRLEN", y}));
        const auto pos = reader.rpos();
        const auto result = parse(reader);
        require((reader.rpos() == pos) == enabled, "watermark blocks exactly strict frames");
        if (enabled) require(result == IoLoop::DispatchResult::Progress, "watermark has no wake source");

#if TOMO_STRICT_BUILD
        f.server.atomic_commit_publish(ticket);
#else
        f.server.atomic_commit_publish();
#endif

        finish(reader);
    } else if (klass == "ack-visible") {
        input(reader, wire({"SET", x, "new"})); parse(reader);
        // The frame passed W before a different owner opened a commit bracket.
        const uint64_t ticket = f.server.atomic_commit_reserve();
        require(f.server.atomic_snapshot() < ticket, "ack witness has a live commit bracket");
        owners();
        require(reader.rob().at(first).state.load(std::memory_order_acquire) == OpState::Done,
                "ack witness has an executed write, not an unfinished command");
        if (enabled) {
            require(f.io.strict_retire_limit(reader) == first,
                    "strict write acknowledgement waits for visibility");
            // Model the completion notification through the production serving FIFO.
            // The state fixture's fused completion callback intentionally does nothing.
            while (!f.io.pending_serve_.empty()) {
                f.io.pending_serve_.front()->set_serve_pending(false);
                f.io.pending_serve_.pop_front();
            }
            f.io.enqueue_serve(&reader);
            const auto work = r7 ? f.io.template strict_serve<false, false, Fused, true>()
                                 : f.io.template strict_serve<false, false, Fused>();
            require(work && reader.rob().flush_id() == first && reader.serve_pending() &&
                        f.io.pending_serve_.size() == 1,
                    "held ack retains its FIFO lifetime pin and retries without retiring");
        }

#if TOMO_STRICT_BUILD
        f.server.atomic_commit_publish(ticket);
#else
        f.server.atomic_commit_publish();
#endif

        require(f.server.atomic_snapshot() >= ticket, "ack witness closes its real commit bracket");
        if (enabled)
            require(f.io.strict_retire_limit(reader) == reader.rob().dispatch_id(),
                    "visible write becomes eligible without a second owner completion");
        finish(reader);
    } else if (klass == "aofwait") {
        auto* op = reader.rob().acquire<false>(); require(op, "strict AOF slot");
        op->state.store(OpState::AofWait, std::memory_order_release); reader.rob().publish();
        require(reader.rob().strict_all_finished(), "AofWait is effect-complete");
        input(reader, wire({"STRLEN", y})); parse(reader);
        require(reader.rpos() == reader.rlen(), "AofWait admits younger command before fsync");
        op->state.store(OpState::Done, std::memory_order_release); finish(reader);
    } else if (klass == "no-cut") {
        // Advance the real watermark after the pass sampled its old cut. A later
        // owner read must be unstamped, even if an earlier inline read finished.
        unsigned fired = 0;
        const auto z = f.key(f.server.thread(f.source).shards().back()->id());
        require(z != x && z != y, "versioned group has two keys distinct from plain witness");
        command(f, writer, {Slice("SET"), slice(z), Slice("old")});
        // A second connection holds the same old pass cut in the broken-cut
        // build. Without an existing hold bucket, plain_hold_begin confirms a
        // new bucket against the current watermark and masks this regression.
        // Both frames use the real selected parser; the held owner read stays
        // unretired until after the reader's verdict.
        Client& cut_reader = connect(23);
        input(cut_reader, wire({"GET", x}) + wire({"GETRANGE", y, "0", "-1"}));
        parse(cut_reader);
        require(!cut_reader.rob().quiesced(), "cut witness retains the other connection's read");
        ScatterDispatch dispatch;
        Op& group = prepare(writer, {Slice("MSET"), slice(y), Slice("new"), slice(z), Slice("new")}, f.server);
        const uint64_t group_id = writer.rob().dispatch_id();
        require(xshard_prepare(f.server, group, f.io.scatter_pool_, f.io_id, writer.id(), dispatch,
                               false, &writer) == ScatterPrepare::Ready && dispatch.atomic_write,
                "strict cut witness prepared a real atomic group");
        group.attach_scatter_state(dispatch.state); writer.atomic_group_started(); writer.rob().publish();
        strict_order_interleave = [&] {
            ++fired;
            const auto before = f.server.atomic_snapshot();
            for (uint32_t i = 0; i < dispatch.nshards; ++i) {
                const int32_t sid = xshard_dispatch_shard(dispatch, i);
                require(f.loops[f.server.worker_of_shard(sid)].execute(
                            Task{&writer, group_id, sid, dispatch.state}), "strict group install");
            }
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) f.loops[tid].flush_xshard_commits();
            require(f.server.atomic_snapshot() > before && writer.rob().strict_all_finished(),
                    "strict group committed after the parser sampled its cut");
            retire(writer); replies.clear();
            command(f, writer, {Slice("SET"), slice(x), Slice("new")});
            require(f.server.shard(f.server.router().shard_of(FlatStore::hash_key(slice(y))))
                        .store().atomic_has_record(FlatStore::hash_key(slice(y)), slice(y)),
                    "owner read names a retained versioned record");
        };
        IoLoop::test_strict_after_cut_ = strict_order_after_cut;
        input(reader, (local ? wire({"GET", x}) : std::string()) + wire({"GETRANGE", y, "0", "-1"}));
        parse(reader); IoLoop::test_strict_after_cut_ = nullptr;
        if (!enabled) strict_order_interleave();
        require(fired == 1, "strict stale pass-cut window opened once");
        const auto id = reader.rob().dispatch_id() - 1;
        const bool pinned = reader.rob().at(id).has_read_cut();
        const bool held = reader.rob().plain_hold().live();
        finish(reader);
        if (enabled) {
            require(replies == std::vector<std::string>(local ? 2 : 1, "$3\r\nnew\r\n"),
                    "inline plain new is followed by versioned new, never the predecessor");
            require(!held, "strict read creates no plain hold");
        }
        require(pinned == !enabled, "strict owner read has no pinned cut");
        finish(cut_reader);
    } else if (klass.starts_with("inline-")) {
        require(local && Fused, "inline class only runs with local reads");
        unsigned fired = 0;
        std::unique_ptr<FlatStore::ReadLocalTableGuard> table;
        const bool mget = klass == "inline-mget";
        const bool expired = klass == "inline-expired";
        const bool stale_clock = klass == "inline-clock";
        if (expired) command(f, writer, {Slice("SET"), slice(x), Slice("old"), Slice("PXAT"), Slice("1001")});
        if (stale_clock) {
            const std::string deadline = std::to_string(FusedExLoop::realtime_ms() - 5);
            command(f, writer, {Slice("SET"), slice(x), Slice("old"), Slice("PXAT"), slice(deadline)});
            f.loops[f.io_id].cached_now_ms_ = 0;
        }
        strict_order_interleave = [&] {
            ++fired;
            IoLoop::test_strict_before_inline_ = nullptr;
            if (klass == "inline-churn") table = std::make_unique<FlatStore::ReadLocalTableGuard>(store);
            else if (expired) f.loops[f.io_id].cached_now_ms_ = 2000;
            else if (!stale_clock) store.foreign_read_scope_open(hash);
        };
        IoLoop::test_strict_before_inline_ = strict_order_before_inline;
        input(reader, (mget ? wire({"MGET", x, y}) : wire({"GET", x})) + wire({"STRLEN", y}));
        parse(reader); IoLoop::test_strict_before_inline_ = nullptr;
        if (enabled) {
            require(fired == 1, "strict inline execution window opened");
            require(reader.rob().dispatch_id() == first + 1 && reader.rpos() < reader.rlen(),
                    "failed inline read fences younger frame");
            require(!reader.rob().has_pending_read_local(), "failed strict read never enters lane");
            require(reader.rob().at(first).has_scatter_state() == mget, "MGET fallback uses scatter");
            require(f.server.strict_order_counters(f.io_id)->values[4].load() == 1,
                    "inline fallback counter observed the failed capture");
            if (stale_clock)
                require(f.server.thread(f.io_id).read_local_stats().fallback_expired == 1,
                        "strict parse wake refreshes the local expiry clock");
        }
        if (fired && !expired && !stale_clock && klass != "inline-churn") store.foreign_read_scope_close(hash);
        table.reset(); f.loops[f.io_id].cached_now_ms_ = 1000;
        if (stale_clock && enabled)
            f.loops[f.server.worker_of_shard(f.server.router().shard_of(hash))].cached_now_ms_ = FusedExLoop::realtime_ms();
        finish(reader);
    } else if (klass == "publish-chain") {
        // An already completed write has not retired. P must wait for its event
        // to enter the FIFO even though S already passes. No subscriber shortcut
        // can turn this admission assertion into a timing-dependent observation.
        std::string channel;
        for (unsigned i = 0; i < 10000; ++i) {
            channel = "strict-chain-home-" + std::to_string(i);
            if (f.io.pubsub_home_for(channel) == f.io_id) break;
        }
        require(f.io.pubsub_home_for(channel) == f.io_id, "chain homes on fixture IO");
        // Force real request/continuation allocation even though the selected
        // home has no recipients. ASAN/TSAN then cover the strict callback's
        // client pin, count reply and release, not only P's admission guard.
        f.server.pubsub_active_channel_added();
        f.server.pubsub_active_channel_added(true);
        for (bool notify : {true, false}) {
            if (!notify) {
                // Another connection arms tracking through the real registry
                // publication; this reader itself need not be tracked for P.
                f.server.climon_tracking_added();
                require(f.server.climon_armed() & Server::kClimonTracking, "P tracking-only window armed");
            }
            f.io.notify_config_armed_ = notify;
            for (const char* publish : {"PUBLISH", "SPUBLISH"}) {
                input(reader, wire({"STRLEN", x})); parse(reader); owners();
                require(reader.rob().strict_all_finished() && !reader.rob().quiesced(), "P Done-but-unretired window");
                input(reader, wire({publish, channel, "signal"}));
                const auto pos = reader.rpos(); parse(reader);
                if (enabled)
                    require(reader.rpos() == pos, "strict P waits for notification retirement");
                else
                    require(reader.rpos() == reader.rlen(),
                            "relaxed PUBLISH admits after effects before notification retirement");
                retire(reader);
                if (enabled) {
                    parse(reader);
                    require(f.io.pubsub_notification_chains_.size() == 1 &&
                                f.io.pubsub_local_.at(reader.id()).pending == 1 &&
                                !reader.rob().strict_all_finished(),
                            "strict publish owns a live asynchronous chain and client pin");
                }
                finish(reader);
                require(replies.back() == ":0\r\n" && f.io.pubsub_notification_chains_.empty() &&
                            !f.io.pubsub_local_.contains(reader.id()),
                        "publish continuation replies with count and releases its client pin");
            }
            if (!notify) f.server.climon_tracking_removed();
        }
        f.server.pubsub_active_channel_removed();
        f.server.pubsub_active_channel_removed(true);
    } else {
        std::string head = wire({"STRLEN", x});
        std::string tail = wire({"GETRANGE", y, "0", "-1"});
        if (klass == "owner-owner") { head = wire({"GET", x}); tail = wire({"GET", y}); }
        if (klass == "publish-after-owner") tail = wire({"PUBLISH", "strict-channel", "signal"});
        if (klass == "write-write") { head = wire({"SET", x, "new"}); tail = wire({"SET", y, "new"}); }
        if (klass == "scatter-point") head = wire({"MSET", x, "new", y, "new"});
        if (klass == "point-scatter") tail = wire({"MSET", x, "new", y, "new"});
        if (klass == "local-after-owner") tail = wire({"GET", y});
        if (klass == "exec") { head = wire({"SET", x, "new"}); tail = wire({"MULTI"}) + wire({"GET", y}) + wire({"EXEC"}); }
        if (klass == "publish") {
            std::string channel;
            for (unsigned i = 0; i < 10000; ++i) {
                channel = "strict-home-" + std::to_string(i);
                if (f.io.pubsub_home_for(channel) == f.io_id) break;
            }
            require(f.io.pubsub_home_for(channel) == f.io_id, "publish homes on fixture IO");
            f.server.pubsub_active_channel_added(); fake_subscriber = true;
            head = wire({"PUBLISH", channel, "signal"});
        }
        const bool force_owner = local && klass == "owner-owner";
        auto& ystore = f.server.shard(f.server.router().shard_of(FlatStore::hash_key(slice(y)))).store();
        if (force_owner) { store.foreign_read_scope_open(hash); ystore.foreign_read_scope_open(FlatStore::hash_key(slice(y))); }
        input(reader, head + tail); parse(reader);
        if (force_owner) { store.foreign_read_scope_close(hash); ystore.foreign_read_scope_close(FlatStore::hash_key(slice(y))); }
        if (enabled) {
            require(reader.rob().dispatch_id() == first + 1 && reader.rpos() == head.size(),
                    "strict frame fence leaves every younger frame unconsumed");
            const auto pos = reader.rpos();
            // Also covers the script-busy bypass: no younger command may reach it.
            f.io.script_busy_active_ = klass == "wake";
            require(parse(reader) == IoLoop::DispatchResult::NeedInput && reader.rpos() == pos,
                    "unfinished entry returns NeedInput without touching frame");
            f.io.script_busy_active_ = false;
            require(!reader.rob().has_pending_read_local(), "strict parser has no local lane entry");
            if (klass == "wake") {
                f.io.active_.erase(&reader);
                owners();
                f.io.template collect_retire_work<false, false>(true);
                require(f.io.active_.size() > 0, "owner completion reactivates strict waiter");
            }
            if (klass == "local-after-owner" && local) {
                owners(); parse(reader);
                require(reader.rpos() == reader.rlen() && reader.rob().strict_all_finished(),
                        "admitted strict local read completes synchronously");
                require(!reader.rob().has_pending_read_local() && !reader.rob().local_mget_fence_pending(),
                        "inline completion uses neither pending bit nor MGET fence");
            }
        } else if (klass == "publish" || klass == "publish-after-owner") {
            require(reader.rob().dispatch_id() == first + 1 && reader.rpos() == head.size(),
                    "relaxed broad PUBLISH conflicts with the whole connection");
        } else if (klass != "exec") {
            require(reader.rpos() == reader.rlen(), "zero knob preserves parallel admission");
        }
        finish(reader);
    }
    if constexpr (Fused) if (enabled && local) {
        require(f.loops[f.io_id].read_local_impl().lane_count == 0, "strict lane remained empty");
        if constexpr(!kStrictBuild)
            require(f.server.strict_order_counters(f.io_id)->values[3].load() > 0, "strict inline hits armed");
        else require(f.server.thread(f.io_id).read_local_stats().hits > 0,
                     "IOP restores the default read-local lane");
    }
    if (fake_subscriber) f.server.pubsub_active_channel_removed();
    IoLoop::test_strict_after_cut_ = nullptr; IoLoop::test_strict_before_inline_ = nullptr;
    strict_order_interleave = {};
    for (unsigned round = 0; round < 4; ++round)
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
            f.loops[tid].atomic_cleanup_cycle(256);
    f.io.scatter_pool_.reap_deferred(UINT32_MAX);
    for (auto& c : clients) {
        script_window_forget(f.server, f.io_id, *c);
        f.server.thread(f.io_id).release_wb_slot(c->wb_slot());
    }
    if constexpr (Fused) if (local)
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
            f.loops[tid].read_local_impl().deferred.drain_shutdown();
            for (Shard* shard : f.server.thread(tid).shards()) shard->store().configure_read_local(false, {});
        }
    for (unsigned shard = 0; shard < f.server.nshards(); ++shard)
        f.server.shard(shard).store().atomic_shutdown_release_records();
    f.io.scatter_pool_.reap_deferred(); acl_shutdown(); command_bind_server(nullptr);
}

static void strict_order_all(const std::string& row) {
    static_assert(offsetof(IoLoop, strict_order_) == offsetof(IoLoop, save_config_armed_) + 1);
    static_assert(offsetof(IoLoop, proto_max_bulk_len_) == offsetof(IoLoop, notify_config_version_) + 16);
    bool ran = false;
    for (const char* name : {"owner-owner", "write-write", "scatter-point", "point-scatter",
                             "local-after-owner", "inline-atomic", "inline-churn", "inline-expired", "inline-clock", "inline-mget",
                             "exec", "publish", "publish-after-owner", "publish-chain", "no-cut", "watermark", "ack-visible", "aofwait", "wake", "busy", "busy-watermark"})
        for (const char* arm : {"plain", "r7", "split"})
            for (bool local : {false, true})
                for (bool enabled : {false, true}) {
                    const std::string klass = name;
                    const bool split = std::string(arm) == "split";
#if TOMO_STRICT_BUILD
                    if (split) continue;
#endif
                    if ((split && local) || (klass.starts_with("inline-") && !local)) continue;
                    const std::string id = "strictorder-" + klass + "-" + arm + "-rl" +
                                          std::to_string(local) + "-so" + std::to_string(enabled);
                    if (row != "strictorder" && row != "strictorder-" + klass && row != id) continue;
                    ran = true;
                    if (split) strict_order_cycle<false>(klass, false, false, enabled);
                    else strict_order_cycle<true>(klass, std::string(arm) == "r7", local, enabled);
                }
    require(ran, "select strictorder, strictorder-<class> or a full variant");
}

static void rl12strictfix_all(const std::string& row) {
    bool ran = false;
    for (const char* name : {"f2-wb0", "f2-wb1", "f2-wb2", "f3", "f3-default", "f4-prefix", "f4-children", "f4-tracking",
                             "f5", "f6-shutdown", "f6-latency"})
        for (const char* arm : {"plain", "r7", "split"})
            for (bool local : {false, true}) {
                const bool split = std::string(arm) == "split";
#if TOMO_STRICT_BUILD
                if (split) continue;
#endif
                if (split && local) continue;
                const std::string id = std::string("rl12strictfix-") + name + "-" + arm + "-rl" + std::to_string(local);
                if (row != "rl12strictfix" && row != std::string("rl12strictfix-") + name && row != id) continue;
                ran = true;
                if (split) strict_order_cycle<false>(std::string("fix-") + name, false, false, std::string(name) != "f3-default");
                else strict_order_cycle<true>(std::string("fix-") + name, std::string(arm) == "r7", local, std::string(name) != "f3-default");
            }
    require(ran, "select rl12strictfix or a named witness");
}
