// Broad conflicts through real parser, demotion, lane, owner and scatter paths.
template <bool Fused>
static void rl12_broad_cycle(const std::string& variant, bool r7, bool local, unsigned atomic,
                             const std::string& predecessor, uint32_t bytes) {
    const bool reverse_only = variant.starts_with("reverse-");
    const bool admission_only = variant.starts_with("admit-");
    const std::string name = reverse_only ? variant.substr(8) : admission_only ? variant.substr(6) : variant;
    Fixture<Fused> f(false, 8, 16, 1, 6, local, -1, atomic, variant.ends_with("-strict"));
    f.server.cfg_.enable_debug_command = DebugCommandMode::Yes;
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "broad default ACL");
    if (r7) {
        f.server.reorder_learn_storage_ = std::make_unique<r7::ReorderLearn>(f.server.nthreads());
        for (unsigned i = 0; i < command_registry_size(); ++i)
            if (const auto* spec = command_registry_at(i))
                f.server.reorder_learn_storage_->register_command(*spec);
    }
    if constexpr (Fused) {
        f.io.fused_executor_ = &f.loops[f.io_id];
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
            f.loops[tid].bind_fused_completion(nullptr, [](void*, Client*) {});
        if (local) {
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                auto& loop = f.loops[tid];
                auto& thread = f.server.thread(tid);
                loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
                auto& lane = loop.read_local_impl();
                lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
                lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(kInboxSlots);
                require(lane.deferred.init(&f.server, &thread), "broad QSBR sink");
                thread.bind_read_local_retire_sink(*lane.deferred.sink());
                for (Shard* shard : thread.shards())
                    shard->store().configure_read_local(true, *lane.deferred.sink());
                loop.bind_fused_completion(nullptr, [](void*, Client*) {});
            }
            f.server.thread(f.io_id).set_read_local_lane_active(true);
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
                f.server.thread(tid).publish_read_local_tick(f.server.read_local_epoch());
            if (r7) f.loops[f.io_id].bind_read_local_demotion(&f.io,
                [](void* p, Client* c, const uint64_t* ids, const ReadLocalFallbackReason* reasons,
                   uint32_t n, uint32_t& demoted) {
                    return static_cast<IoLoop*>(p)->r7_fused_demote_local_read_batch(c, ids, reasons, n, demoted);
                });
            else f.loops[f.io_id].bind_read_local_demotion(&f.io,
                [](void* p, Client* c, const uint64_t* ids, const ReadLocalFallbackReason* reasons,
                   uint32_t n, uint32_t& demoted) {
                    return static_cast<IoLoop*>(p)->fused_demote_local_read_batch(c, ids, reasons, n, demoted);
                });
        }
    }
    f.io.refresh_notify_config();
    multi_bind_retry_lane(f.server, f.io_id);
    std::vector<std::unique_ptr<Client>> clients;
    auto connect = [&](uint64_t id) -> Client& {
        clients.push_back(std::make_unique<Client>(-1));
        auto& c = *clients.back(); f.client(c); c.set_id(id);
        command_client_connected(&c, "127.0.0.1:28099", "127.0.0.1:28000", false, 1000);
        return c;
    };
    Client& reader = connect(21);
    Client& writer = connect(22);
    const auto x = f.key(f.server.thread(f.source).shards().front()->id());
    const auto y = f.key(f.server.thread(f.destination).shards().front()->id());
    require(x != y, "broad keys have different owners");
    auto& store = f.server.shard(f.server.router().shard_of(FlatStore::hash_key(slice(x)))).store();
    const auto hash = FlatStore::hash_key(slice(x));
    (void)store; (void)hash;
    const std::string value(bytes, 'v');
    const std::string hash_value(std::min(bytes, 3072u), 'h');
    command(f, writer, {Slice("SET"), slice(x), slice(value)});
    command(f, writer, {Slice("SET"), slice(y), slice(value)});
    auto wire = [](std::initializer_list<std::string> args) {
        std::string out = "*" + std::to_string(args.size()) + "\r\n";
        for (const auto& a : args) out += "$" + std::to_string(a.size()) + "\r\n" + a + "\r\n";
        return out;
    };
    auto input = [&](Client& c, const std::string& text) {
        require(c.rpos() == c.rlen(), "broad append follows parsed prefix");
        if (c.rob().quiesced()) c.reset_rbuf_at_quiescence();
        size_t available = 0;
        require(c.read_space_impl<false>(text.size(), available, true, 1u << 20, 0) &&
                    available >= text.size(), "broad input space");
        std::memcpy(c.rbuf() + c.rlen(), text.data(), text.size());
        c.commit_read(text.size());
    };
    auto parse = [&](Client& c) {
        if (c.atomic_backpressure()) script_window_resume(f.server, f.io.scatter_pool_, f.io_id, c);
        // Match the production retry tail when the SWAPDB coordinator becomes
        // the sole connection allowed to enter the database publication stage.
        if (c.flip_backpressure() &&
            (!f.server.flip_dispatch_paused() || multidb_dispatch_allowed(f.server, c)))
            c.set_flip_backpressure(false);
        constexpr uint32_t batch = Fused ? kGenthreadIfidBatchOps : 0;
        if constexpr (Fused) if (r7) return f.io.template r7_parse_entry<false, batch>(&c);
        return f.io.template parse_entry<false, batch>(&c);
    };
    std::unique_ptr<IoLoop[]> boundary_ios;
    if (name == "SWAPDB") {
        boundary_ios = std::make_unique<IoLoop[]>(f.server.nthreads());
        for (auto tid : f.server.placement().ifid_threads()) {
            boundary_ios[tid].srv_ = &f.server;
            boundary_ios[tid].self_ = &f.server.thread(tid);
            if constexpr (Fused) boundary_ios[tid].fused_executor_ = &f.loops[tid];
        }
    }
    auto boundary = [&] {
        if (!boundary_ios || !f.server.database_boundary_active()) return;
        if constexpr (Fused) if (local) {
            // All fixture readers have returned from their operation. Model the
            // production rotation boundary and owner reclaim pass before asking
            // a database transition to acknowledge owner quiescence.
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
                f.server.thread(tid).publish_read_local_tick(f.server.read_local_epoch());
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
                (void)f.loops[tid].read_local_impl().deferred.drain_ready();
        }
        for (auto tid : f.server.placement().ifid_threads())
            (void)(tid == f.io_id ? f.io : boundary_ios[tid]).database_control_pass();
#if TOMO_SPLIT_BUILD  // split executors' boundary acknowledgement (tomokv-split)
        if constexpr (!Fused)
            for (auto tid : f.server.placement().ex_threads())
                (void)f.loops[tid].flip_control_pass();
#endif
    };
    auto owners = [&] {
        // The production IO rotation publishes the completed read-cut floor
        // before redispatching FLUSH collapse. Drive that stage in this fixture.
        (void)f.io.scatter_pool_.refresh_snapshot_floor(f.server, f.io_id);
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
            if (op.has_scatter_state())
                xshard_retire(f.server, f.server.thread(f.io_id), f.io.ring_, c, op,
                              f.io.scatter_pool_, f.io_id, nullptr, nullptr, nullptr);
            if (op.has_multi_state()) multi_retire_entry(f.io, c, op);
            std::string out;
            // A large owner MGET stages a vector of borrowed reply segments.
            // Copy and release that real vector before the Op's remaining tail.
            while (c.has_pending_segments()) {
                bool borrowed = false;
                uint32_t count_bytes = 0;
                const auto count = c.build_segment_iov(borrowed, count_bytes);
                require(count && count_bytes, "borrowed MGET makes reply progress");
                for (uint32_t i = 0; i < count; ++i) {
                    const auto& v = c.send_msg()->msg_iov[i];
                    out.append(static_cast<const char*>(v.iov_base), v.iov_len);
                }
                c.consume_segments(count_bytes, [&](int32_t shard, const char* ptr) {
                    f.server.shard(shard).store().unborrow(ptr);
                });
            }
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
    };
    auto finish = [&](Client& c) {
        for (unsigned pass = 0; pass < 128 && (c.rpos() != c.rlen() || !c.rob().quiesced()); ++pass) {
            if (c.rpos() != c.rlen()) parse(c);
            lane(); owners(); multi_owner_pass_entry(f.io); f.io.pubsub_drain_events(); f.io.pubsub_pass_flush(); retire(c);
            boundary();
        }
        if (c.rpos() != c.rlen() || !c.rob().quiesced()) {
            std::fprintf(stderr, "broad progress: rpos=%u rlen=%u dispatch=%llu flush=%llu barrier=%d state=%u\n",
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
        require(c.rpos() == c.rlen() && c.rob().quiesced(), "broad schedule makes bounded progress");
    };

    auto cleanup = [&] {
        for (unsigned round = 0; round < 4; ++round)
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
                f.loops[tid].atomic_cleanup_cycle(256);
        f.io.scatter_pool_.reap_deferred(UINT32_MAX);
        for (auto& c : clients) {
            script_window_forget(f.server, f.io_id, *c);
            f.server.thread(f.io_id).release_wb_slot(c->wb_slot());
        }
        if constexpr (Fused) if (local) {
            for (uint32_t sid = 0; sid < f.server.nshards(); ++sid)
                f.server.shard(sid).store().hash_view_clear_all();
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                f.loops[tid].read_local_impl().deferred.drain_shutdown();
                for (Shard* shard : f.server.thread(tid).shards()) shard->store().configure_read_local(false, {});
            }
        }
        for (unsigned shard = 0; shard < f.server.nshards(); ++shard)
            f.server.shard(shard).store().atomic_shutdown_release_records();
        f.io.scatter_pool_.reap_deferred(); acl_shutdown(); command_bind_server(nullptr);
    };

#include "rl12pub_checks.inc"
#include "rl12_broad2_checks.inc"

    const std::string h = f.key(f.server.thread(f.source).shards().back()->id());
    require(h != x && h != y, "hash names a distinct foreign-owned key");
    command(f, writer, {Slice("HSET"), slice(h), Slice("f"), slice(hash_value)});
    for (unsigned i = 0; i < 3; ++i)
        command(f, writer, {Slice("HGET"), slice(h), Slice("f")});
    auto bulk = [](const std::string& v) { return "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n"; };
    input(reader, wire({"GET", x})); finish(reader); replies.clear();
    const uint64_t first = reader.rob().dispatch_id();
    const std::string older = predecessor == "write" ? wire({"SET", x, value})
        : predecessor == "hash" ? wire({"HGET", h, "f"})
        : predecessor == "mget" ? wire({"MGET", x, y})
        : wire({"GET", x});
    input(reader, older); parse(reader);
    require(reader.rob().dispatch_id() == first + 1 && reader.rpos() == reader.rlen(),
            "broad witness publishes exactly one older command");
    require(reader.rob().at(first).state.load() != OpState::Done,
            "NOT-ARMED: older command must still be unfinished");
    if constexpr (Fused) if (local && (predecessor == "read" || predecessor == "hash"))
        require(reader.rob().pending_read_local(first),
                "NOT-ARMED: older string/hash read must enter the production local lane");
    if constexpr (Fused) if (local && predecessor == "demoted") {
        require(reader.rob().pending_read_local(first), "demotion starts in the real local lane");
        const ReadLocalFallbackReason why = ReadLocalFallbackReason::ContextRoute;
        uint32_t demoted = 0;
        const bool moved = r7
            ? f.io.r7_fused_demote_local_read_batch(&reader, &first, &why, 1, demoted)
            : f.io.fused_demote_local_read_batch(&reader, &first, &why, 1, demoted);
        require(moved && demoted == 1 && !reader.rob().pending_read_local(first),
                "NOT-ARMED: production demotion publishes the older GET to its owner");
    }
    std::string broad = name == "KEYS" ? wire({name, "*"})
        : name == "SCAN" ? wire({name, "0", "COUNT", "1"})
        : name == "SWAPDB" ? wire({name, "0", "0"})
        : name == "DBSIZE-NOW" ? wire({"DBSIZE", "NOW"})
        : name == "INFO" ? wire({name, "keyspace"})
        : name == "CONFIG" ? wire({name, "GET", "maxmemory"})
        : name == "DEBUG" ? wire({name, "REHASH-STATE"})
        : name == "MEMORY" ? wire({name, "STATS"})
        : (name == "OBJECT" || name == "XINFO" || name == "XGROUP") ? wire({name, "HELP"})
        // Keep ARGV present with numkeys=0. A one-byte argument avoids the
        // unrelated pre-existing unaligned uint32_t load in Lua's murmur32;
        // the live matrix retains a long argument and the UBSAN finding is
        // recorded in REPORT-rl12broad, not suppressed in the sanitizer build.
        : (name == "EVAL" || name == "EVAL_RO") ? wire({name, "return 1", "0", "x"})
        : (name == "EVALSHA" || name == "EVALSHA_RO" || name == "FCALL" || name == "FCALL_RO")
            ? wire({name, "absent", "0", "argument-is-not-a-key"})
        : name == "ACL" ? wire({name, "WHOAMI"})
        : name == "AUTH" ? wire({name, "absent"})
        : name == "CLIENT" ? wire({name, "ID"})
        : name == "COMMAND" ? wire({name, "COUNT"})
        : name == "ECHO" ? wire({name, "hello"})
        : name == "FUNCTION" ? wire({name, "LIST"})
        : name == "HELLO" ? wire({name, "2"})
        : name == "LATENCY" ? wire({name, "LATEST"})
        : name == "SLOWLOG" ? wire({name, "LEN"})
        : name == "SCRIPT" ? wire({name, "EXISTS", "absent"})
        : name == "SELECT" ? wire({name, "0"})
        : name == "WAIT" ? wire({name, "0", "0"})
        : name == "WAITAOF" ? wire({name, "0", "0", "0"})
        : name == "SHUTDOWN" ? wire({name, "NOSAVE"})
        : (name == "REPLICAOF" || name == "SLAVEOF") ? wire({name, "NO", "ONE"})
        : name == "PUBSUB" ? wire({name, "NUMPAT"})
        : (name == "PUBLISH" || name == "SPUBLISH") ? wire({name, "channel", "message"})
        : (name == "SUBSCRIBE" || name == "PSUBSCRIBE" || name == "SSUBSCRIBE")
            ? wire({name, "channel"})
        : wire({name});
    const bool effect_free = name == "PING" || name == "ECHO" || name == "TIME" ||
                             name == "LOLWUT" || name == "COMMAND";
    if (effect_free) {
        const bool existing_mget_fence = reader.rob().local_mget_fence_pending();
        input(reader, broad); parse(reader);
        if (existing_mget_fence) {
            require(reader.rob().dispatch_id() == first + 1,
                    "existing local MGET fence still ends the parse pass");
            lane(); owners(); parse(reader);
        }
        require(reader.rob().dispatch_id() == first + 2 && reader.rpos() == reader.rlen(),
                "effect-free command does not wait for older effects");
        require((existing_mget_fence || reader.rob().at(first).state.load() != OpState::Done) &&
                    reader.rob().at(first + 1).state.load() == OpState::Done,
                "effect-free witness completes ahead of a real unfinished predecessor");
        require(existing_mget_fence || reader.rob().drain([](Op&) {}) == 0,
                "effect-free reply cannot retire ahead of its predecessor");
        finish(reader);
        require(replies.size() == 2 && !replies.back().empty() && replies.back()[0] != '-',
                "effect-free reply remains ordered and successful");
        std::printf("ARMED rl12broad %s %s %s rl%d at%u %s bytes=%u effect_free=1 replies=2\n",
                    variant.c_str(), r7 ? "r7" : "plain", Fused ? "1s" : "2s", local, atomic,
                    predecessor.c_str(), bytes);
        cleanup(); return;
    }
    const bool flush = name == "FLUSHDB" || name == "FLUSHALL";
    if (reverse_only) { lane(); owners(); retire(reader); }
    input(reader, broad + wire({"GET", y}) + wire({"HGET", h, "f"}) +
                  wire({"SET", y, "young"}) + wire({"MGET", y}));
    parse(reader);
    if (!reverse_only) {
    // DBSIZE used to reach Done here, even though the demoted GET was unfinished.
    if (reader.rob().dispatch_id() > first + 1)
        require(reader.rob().at(first + 1).state.load() != OpState::Done,
                "broad command cannot complete before the older conflicting command");
    require(reader.rob().dispatch_id() == first + 1,
            "broad admission waits for every older command before taking a snapshot or posting work");
    lane(); owners(); retire(reader);
    require(reader.rob().quiesced() && replies.size() == 1,
            "older command finishes while broad frame remains unconsumed");
    if (!admission_only)
    parse(reader);
    }
    if (admission_only) {
        // This exhaustive registry boundary check deliberately ends before
        // executing administrative/session commands (SAVE, SHUTDOWN, MULTI,
        // subscription entry, etc.). The seven database routes and every
        // asynchronous lowering family have complete forward/reverse witnesses.
        require(reader.rpos() != reader.rlen() && reader.rob().quiesced(),
                "all keyless registry commands retain their unconsumed frame");
        reader.advance_parse(reader.rlen() - reader.rpos());
        std::printf("ARMED rl12broad %s %s %s rl%d at%u %s bytes=%u older_unfinished=1 admission_only=1\n",
                    variant.c_str(), r7 ? "r7" : "plain", Fused ? "1s" : "2s", local, atomic,
                    predecessor.c_str(), bytes);
    } else {
    if (name == "SWAPDB") {
        require(reader.rob().quiesced() && f.server.database_boundary_active(),
                "SWAPDB starts its real boundary only after the older prefix retires");
        for (unsigned pass = 0; pass < 16 && reader.rob().dispatch_id() == first + 1; ++pass) {
            boundary(); parse(reader);
        }
        if (reader.rob().dispatch_id() == first + 1) {
            std::fprintf(stderr, "SWAPDB stage=%u atomic=%llu barriers=%d atomic_wait=%d flip_wait=%d\n",
                         unsigned(f.server.flip_stage()), (unsigned long long)f.server.atomic_inflight(),
                         reader.scatter_barrier(), reader.atomic_backpressure(), reader.flip_backpressure());
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                std::fprintf(stderr, "owner=%u quiesced=%d inbound=%d notify=%u", tid,
                             f.loops[tid].flip_quiesced(), f.server.thread(tid).ex_inbound_quiesced(),
                             f.loops[tid].notify_keyless_pending_);
                if constexpr (Fused) if (local)
                    std::fprintf(stderr, " lane=%u deferred_empty=%d publication=%llu",
                                 f.loops[tid].read_local_impl().lane_count,
                                 f.loops[tid].read_local_impl().deferred.empty(),
                                 (unsigned long long)f.server.thread(tid).read_local_publication());
                std::fputc('\n', stderr);
            }
        }
    }
    const std::string expected_old = predecessor == "write" ? "+OK\r\n"
        : predecessor == "hash" ? bulk(hash_value)
        : predecessor == "mget" ? "*2\r\n" + bulk(value) + bulk(value) : bulk(value);
    require(replies.front() == expected_old, "broad preserves older read/write result");
    require(reader.rob().dispatch_id() >= first + 2, "broad route actually publishes after the prefix");
    const bool unfinished = reader.rob().at(first + 1).state.load() != OpState::Done;
    if (reverse_only)
        require(unfinished, "NOT-ARMED: inverse witness must hold a real unfinished broad route");
    if (unfinished)
        require(reader.rob().dispatch_id() == first + 2 && reader.scatter_barrier(),
                "unfinished broad route prevents every younger read/write admission");
    finish(reader);
    require(replies.size() == 6, "broad pipeline produces every reply");
    if (replies[1].empty() || replies[1][0] == '-')
        std::fprintf(stderr, "broad %s reply: %s\n", name.c_str(), replies[1].c_str());
    require(!replies[1].empty() && replies[1][0] != '-', "broad command executes successfully");
    require(replies[2] == (flush ? "$-1\r\n" : bulk(value)), "younger GET sees broad effects");
    require(replies[3] == (flush ? "$-1\r\n" : bulk(hash_value)), "younger hash read sees broad effects");
    require(replies[4] == "+OK\r\n" && replies[5] == "*1\r\n" + bulk("young"),
            "younger write and MGET retain RYOW behind the broad boundary");
    for (uint32_t sid = 0; sid < f.server.nshards(); ++sid)
        require(f.server.shard(sid).store().outstanding_borrows() == 0,
                "broad fixture releases every ordinary and scatter reply borrow");
    std::printf("ARMED rl12broad %s %s %s rl%d at%u %s bytes=%u older_unfinished=1 broad_async=%d replies=6\n",
                variant.c_str(), r7 ? "r7" : "plain", Fused ? "1s" : "2s", local, atomic,
                predecessor.c_str(), bytes, unfinished);
    }
    cleanup();
}

static void rl12_broad_all(const std::string& row) {
    bool ran = false;
    for (const char* route : {"DBSIZE", "DBSIZE-NOW", "KEYS", "SCAN", "RANDOMKEY", "FLUSHDB", "FLUSHALL",
                              "SWAPDB", "INFO", "CONFIG", "DEBUG", "MEMORY", "OBJECT", "XINFO", "XGROUP",
                              "EVAL", "PING", "reverse-SCAN", "reverse-KEYS",
                              "admit-ACL", "admit-ASKING", "admit-AUTH", "admit-BGREWRITEAOF",
                              "admit-BGSAVE", "admit-CLIENT", "admit-COMMAND", "admit-DISCARD",
                              "admit-ECHO", "admit-EXEC", "admit-FAILOVER", "admit-FLIP",
                              "admit-FUNCTION", "admit-HELLO", "admit-LASTSAVE", "admit-LATENCY",
                              "admit-LOLWUT", "admit-MONITOR", "admit-MULTI", "admit-PFSELFTEST",
                              "admit-PSUBSCRIBE", "admit-PUBLISH", "admit-PUBSUB", "admit-PUNSUBSCRIBE",
                              "admit-QUIT", "admit-READONLY", "admit-READWRITE", "admit-REPLICAOF",
                              "admit-RESET", "admit-ROLE", "admit-SAVE", "admit-SCRIPT", "admit-SELECT",
                              "admit-SHUTDOWN", "admit-SLAVEOF", "admit-SLOWLOG", "admit-SPUBLISH",
                              "admit-SSUBSCRIBE", "admit-SUBSCRIBE", "admit-SUNSUBSCRIBE", "admit-TIME",
                              "admit-UNSUBSCRIBE", "admit-UNWATCH", "admit-WAIT", "admit-WAITAOF",
                              "admit-EVALSHA", "admit-EVAL_RO", "admit-EVALSHA_RO", "admit-FCALL", "admit-FCALL_RO"})
        for (bool split : {false, true}) for (bool r7 : {false, true})
            for (bool local : {false, true}) for (unsigned atomic : {0u, 1u})
                for (const char* predecessor : {"read", "write", "demoted", "hash", "mget"})
                    for (uint32_t bytes : {100u, 4096u}) {
                        if ((split && (local || r7)) || (std::string(predecessor) == "demoted" && !local)) continue;
#if !TOMO_SPLIT_BUILD
                        // splitout: a 2s SWAPDB boundary needs the split executors' acknowledgement
                        // (ExLoop::flip_control_pass), which only tomokv-split's objects carry; these
                        // 16 schedules run on the split tree's unit (tests/rl12_units.py split-release).
                        if (split && std::string(route) == "SWAPDB") continue;
#endif
                        if (std::string(route).starts_with("admit-") &&
                            (bytes != 100 || (std::string(predecessor) != "read" && std::string(predecessor) != "write")))
                            continue;
                        const std::string id = std::string("rl12broad-") + route + "-" + (split ? "2s" : "1s") +
                            "-" + (r7 ? "r7" : "plain") + "-rl" + std::to_string(local) + "-at" +
                            std::to_string(atomic) + "-" + predecessor + "-" + std::to_string(bytes);
                        if (row != "rl12broad" && row != std::string("rl12broad-") + route && row != id) continue;
                        ran = true;
                        if (split) rl12_broad_cycle<false>(route, r7, local, atomic, predecessor, bytes);
                        else rl12_broad_cycle<true>(route, r7, local, atomic, predecessor, bytes);
                    }
    require(ran, "select rl12broad, rl12broad-<route>, or a full variant");
}

static void rl12_broad2_all(const std::string& row) {
    bool ran = false;
    for (const char* variant : {"pipeline-PING", "pipeline-PUBLISH", "pipeline-EXEC", "pipeline-ECHO",
                               "pipeline-TIME", "pipeline-LOLWUT", "pipeline-COMMAND", "window", "atomic-visible",
                               "wake-read", "wake-write", "wake-demoted", "wake-hash", "wake-mget"})
        for (bool split : {false, true}) for (bool r7 : {false, true})
            for (bool local : {false, true}) for (unsigned atomic : {0u, 1u}) {
                if ((split && (local || r7)) || (std::string(variant) == "wake-demoted" && !local)) continue;
                const std::string id = std::string("rl12broad2-") + variant + "-" + (split ? "2s" : "1s") +
                    "-" + (r7 ? "r7" : "plain") + "-rl" + std::to_string(local) + "-at" + std::to_string(atomic);
                if (row != "rl12broad2" && row != std::string("rl12broad2-") + variant && row != id) continue;
                ran = true;
                if (split) rl12_broad_cycle<false>(variant, r7, local, atomic, "read", 100);
                else rl12_broad_cycle<true>(variant, r7, local, atomic, "read", 100);
            }
    require(ran, "select rl12broad2, rl12broad2-<variant>, or a full variant");
}

static void rl12pub_all(const std::string& row) {
    bool ran = false;
    for (const char* variant : {"pub-pipeline", "pub-prefix", "pub-busy-script", "pub-busy-function",
                               "pub-busy-shutdown", "pub-busy-ordinary-script", "pub-busy-remote-script",
                               "pub-busy-script-strict", "pub-busy-function-strict", "pub-busy-shutdown-strict",
                               "pub-busy-ordinary-script-strict", "pub-busy-remote-script-strict"})
        for (bool split : {false, true}) for (bool r7 : {false, true})
            for (bool local : {false, true}) for (unsigned atomic : {0u, 1u}) {
                if (split && (local || r7)) continue;
                const std::string id = std::string("rl12pub-") + variant + "-" + (split ? "2s" : "1s") +
                    "-" + (r7 ? "r7" : "plain") + "-rl" + std::to_string(local) + "-at" + std::to_string(atomic);
                if (row != "rl12pub" && row != std::string("rl12pub-") + variant && row != id) continue;
                ran = true;
                if (split) rl12_broad_cycle<false>(variant, r7, local, atomic, "read", 100);
                else rl12_broad_cycle<true>(variant, r7, local, atomic, "read", 100);
            }
    require(ran, "select rl12pub or an exact publication witness");
}
