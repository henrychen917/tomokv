// Included in CoreConcurrencyTest after hot8hang11_checks.inc.
// hang12 (TomoKV 1.1.1 release candidate): the whole server stopped answering under the load test's
// T3 pressure program (GET/SET/MGET/MSET and EXEC units, read-local 1; also released 1.1 and v1.0).
//
// The plain-cut FIFO (stallfix) queues unconsumed FRAMES. A member is (connection, ROB dispatch id)
// and admission leaves it in place until that id is published, so a credit or allocation refusal
// after the grant cannot lose its turn. The fused read-local lane lowers an ALREADY-published local
// MGET to its owners through the same xshard_prepare. Refused by a full eight-cut window, that
// lowering joined the FIFO under the connection's NEXT frame id; at the head it was admitted, and
// the admission published nothing, so the member stayed at the head for as long as the connection
// sent nothing new. A client waiting for replies sends nothing new. Every later cut on that IO then
// waited behind it: the lane head's own lowering (and with it every local read queued on the
// thread, and every connection whose parsing a lane MGET fences), and every connection's fresh
// cross-shard read frame (parse backpressure). The stalled replies are the ones the idle client
// waits for, so the wait never ends.
//
// Production paths throughout: the fused parser admits each MGET to the local lane, the
// executor's drain lowers it through the bound demotion callback (ReadLocalDemotionPlan ->
// xshard_prepare -> the cut window), owners execute the posted tasks, the IO retires. Staging:
// eight registered cuts fill the window (as stallfix does) and each lane MGET carries a recorded
// fallback reason (preserve_local_read_fallback, the partial plan's own marker), so the drain must
// lower it. `frame` selects the waiter: a fresh cross-shard MGET frame of another connection
// (owner-routed because it has more than a batch of keys for every worker) or another lane MGET with a local GET
// queued behind it. `r7` binds the reordered parser's demotion entry instead of the plain one.
static void hang12_cycle(bool frame, bool r7) {
    const char* variant = frame ? "frame" : "lane";
    const char* entry = r7 ? "r7" : "plain";
    Fixture<true> f(false, 8, 16, 1, 6, true);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "hang12 default ACL");
    for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
        auto& loop = f.loops[tid];
        ThreadCtx& thread = f.server.thread(tid);
        loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
        auto& lane = loop.read_local_impl();
        lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
        lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(kInboxSlots);
        require(lane.deferred.init(&f.server, &thread), "hang12 lane reclamation queue");
        thread.bind_read_local_retire_sink(*lane.deferred.sink());
        for (Shard* shard : thread.shards())
            shard->store().configure_read_local(true, *lane.deferred.sink());
        loop.bind_fused_completion(nullptr, [](void*, Client*) {});
    }
    auto& reader = f.loops[f.io_id];
    f.io.fused_executor_ = &reader;
    f.io.refresh_notify_config();
    f.server.thread(f.io_id).set_read_local_lane_active(true);
    if (r7)
        reader.bind_read_local_demotion(
            &f.io, [](void* p, Client* c, const uint64_t* ids, const ReadLocalFallbackReason* why,
                      uint32_t n, uint32_t& demoted) {
                return static_cast<IoLoop*>(p)->r7_fused_demote_local_read_batch(c, ids, why, n,
                                                                                  demoted);
            });
    else
        reader.bind_read_local_demotion(
            &f.io, [](void* p, Client* c, const uint64_t* ids, const ReadLocalFallbackReason* why,
                      uint32_t n, uint32_t& demoted) {
                return static_cast<IoLoop*>(p)->fused_demote_local_read_batch(c, ids, why, n,
                                                                             demoted);
            });
    // Two keys on two shards of two owners other than the reader: every MGET is a cross-shard read
    // and carries a registered cut once it leaves the lane.
    const int32_t s1 = f.server.thread(0).shards().front()->id();
    const int32_t s2 = f.server.thread(1).shards().front()->id();
    const std::string k1 = f.key(s1), k2 = f.key(s2);
    std::vector<std::unique_ptr<Client>> clients;
    auto connect = [&](uint64_t id) -> Client& {
        clients.push_back(std::make_unique<Client>(-1));
        Client& c = *clients.back();
        f.client(c);
        c.set_id(id);
        command_client_connected(&c, "127.0.0.1:27499", "127.0.0.1:27400", false, 1000);
        return c;
    };
    auto wire = [](std::initializer_list<std::string> args) {
        std::string out = "*" + std::to_string(args.size()) + "\r\n";
        for (const auto& s : args) out += "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n";
        return out;
    };
    auto input = [&](Client& c, const std::string& text) {
        require(c.rpos() == c.rlen(), "hang12 input lands after the parsed prefix");
        if (c.rob().in_flight() == 0) c.reset_rbuf_at_quiescence();
        size_t available = 0;
        require(c.read_space_impl<false>(text.size(), available, true, 1u << 20, 0) != nullptr &&
                    available >= text.size(),
                "hang12 receive space");
        std::memcpy(c.rbuf() + c.rlen(), text.data(), text.size());
        c.commit_read(text.size());
    };
    auto parse = [&](Client& c) {
        if (c.rpos() == c.rlen()) return;
        c.set_atomic_backpressure(false);  // the IO's resume visit, unconditionally: a refusal
                                           // re-arms it on this very parse
        (void)f.io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
    };
    auto owners = [&] {
        for (int round = 0; round < 4; ++round)
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                f.loops[tid].drain_tasks(true);
                f.loops[tid].flush_xshard_commits();
            }
        (void)f.io.scatter_pool_.refresh_snapshot_floor(f.server, f.io_id);
    };
    auto retire = [&](Client& c) {
        std::vector<std::string> replies;
        c.rob().drain([&](Op& op) {
            if (op.has_scatter_state())
                xshard_retire(f.server, f.server.thread(f.io_id), f.io.ring_, c, op,
                              f.io.scatter_pool_, f.io_id, nullptr, nullptr, nullptr);
            std::string s;
            if (op.direct_len) s.assign(op.direct, op.direct_len);
            s.append(op.reply.data(), op.reply.size());
            if (op.reply_code_) {
                char b[64];
                s.append(b, format_reply_code(b, op.reply_code_, op.reply_ival_));
            }
            replies.push_back(s);
        });
        return replies;
    };
    // Values to read: written through the ordinary owner path, retired before the scenario.
    Client& setter = connect(20);
    for (const auto& key : {k1, k2}) {
        input(setter, wire({"SET", key, "v-" + key}));
        parse(setter);
        owners();
        require(retire(setter) == std::vector<std::string>{"+OK\r\n"}, "hang12 preload SET");
    }
    const std::string mget = wire({"MGET", k1, k2});
    const std::string both = "*2\r\n$" + std::to_string(k1.size() + 2) + "\r\nv-" + k1 + "\r\n$" +
                             std::to_string(k2.size() + 2) + "\r\nv-" + k2 + "\r\n";
    // An MGET with more than a batch of keys for every worker is an owner-routed frame on every parse
    // (READLOCAL.9): the same two keys again and again.
    const uint32_t pairs = f.server.nthreads() * kReadLocalDrainChunkOps / 2 + 1;
    std::string wide = "*" + std::to_string(2 * pairs + 1) + "\r\n$4\r\nMGET\r\n";
    std::string wide_reply = "*" + std::to_string(2 * pairs) + "\r\n";
    for (uint32_t i = 0; i < pairs; ++i) {
        for (const auto& key : {k1, k2}) wide += "$" + std::to_string(key.size()) + "\r\n" + key + "\r\n";
        wide_reply += both.substr(4);
    }
    auto local_mget = [&](Client& c) {
        input(c, mget);
        parse(c);
        const uint64_t id = c.rob().dispatch_id() - 1;
        require(c.rob().pending_read_local(id) && c.rob().local_mget_fence_pending(),
                "hang12 MGET waits in the local lane and fences its connection");
        reader.preserve_local_read_fallback(&c, id, ReadLocalFallbackReason::AtomicPending);
        return id;
    };

    // 1. A full window: active atomic work and eight registered cuts on the reader IO.
    uint64_t admission = 0;
    require(f.server.atomic_try_admit(f.io_id, admission, 1), "hang12 active atomic work");
    auto& pool = f.io.scatter_pool_;
    SnapshotCut cuts[8];
    for (auto& cut : cuts) {
        cut.snapshot = f.server.atomic_snapshot();
        require(pool.register_snapshot(f.server, &cut, f.io_id), "hang12 fill the eight-cut window");
    }
    auto& lane_state = f.server.multi_retry_lane(f.io_id);

    // 2. X's lane MGET must be lowered; the full window refuses the lowering.
    Client& x = connect(21);
    const uint64_t xid = local_mget(x);
    const uint64_t refusals = f.server.atomic_cut_window_refusals();
    reader.drain_local_reads();
    require(x.rob().pending_read_local(xid) && f.server.atomic_cut_window_refusals() > refusals,
            "hang12 a full cut window refuses the lane MGET's lowering");
    const bool joined = lane_state.cut_waiting;

    // 3. One cut retires; the next drain lowers X's MGET, its owners answer, the IO retires it.
    //    X then sends nothing: its client is waiting for other replies, as every client may.
    pool.unregister_snapshot(f.server, &cuts[0], f.io_id);
    reader.drain_local_reads();
    require(!x.rob().pending_read_local(xid), "hang12 a freed slot admits the lowering");
    for (unsigned pass = 0; pass < 8 && x.rob().at(xid).state != OpState::Done; ++pass) owners();
    require(x.rob().at(xid).state == OpState::Done && retire(x) == std::vector<std::string>{both},
            "hang12 the lowered MGET answers both values");
    require(x.rpos() == x.rlen() && x.rob().in_flight() == 0, "hang12 X is idle");
    const bool orphan = lane_state.cut_waiting;
    pool.unregister_snapshot(f.server, &cuts[1], f.io_id);  // room for the waiter, and to spare
    require(pool.can_register_snapshot(), "hang12 the window has room for the waiter");

    // 4. The waiter: another connection's cross-shard read on the same IO.
    Client& y = connect(22);
    Client& z = connect(23);
    uint64_t yid = 0, zid = 0;
    if (frame) {
        input(y, wide);
        parse(y);
        require(!y.rob().has_pending_read_local(), "hang12 Y's MGET is an owner-routed frame");
    } else {
        yid = local_mget(y);
        input(z, wire({"GET", k1}));
        parse(z);
        zid = z.rob().dispatch_id() - 1;
        require(z.rob().pending_read_local(zid), "hang12 a local GET queues behind Y's MGET");
    }
    std::printf("ARMED hang12 cycle %s %s: lowering refused by a full window (joined FIFO=%d), "
                "admitted after one retirement, X idle (FIFO member left=%d), waiter with room\n",
                variant, entry, joined, orphan);

    // 5. Liveness: with room in the window and nothing published ahead of it, the waiter must be
    //    answered. Before the fix X's member stays at the FIFO head; Y's frame stays refused (or
    //    Y's lowering refused and the lane, Z's GET included, stuck behind it) for every pass.
    std::vector<std::string> y_replies, z_replies;
    unsigned passes = 0;
    for (; passes < 64 && (y_replies.empty() || (!frame && z_replies.empty())); ++passes) {
        parse(y);
        reader.drain_local_reads();
        owners();
        for (auto& s : retire(y)) y_replies.push_back(s);
        if (!frame)
            for (auto& s : retire(z)) z_replies.push_back(s);
    }
    if (y_replies.empty() || (!frame && z_replies.empty()))
        std::fprintf(stderr,
                     "hang12 %s %s: after %u passes y_replies=%zu z_replies=%zu cut_waiting=%d "
                     "y_pending_local=%d y_backpressure=%d window_room=%d\n",
                     variant, entry, passes, y_replies.size(), z_replies.size(),
                     lane_state.cut_waiting, !frame && y.rob().pending_read_local(yid),
                     y.atomic_backpressure(), pool.can_register_snapshot());
    require(!y_replies.empty(),
            frame ? "hang12 a fresh read frame waited behind an idle connection's lowered MGET"
                  : "hang12 a lane MGET's lowering waited behind an idle connection's lowered MGET");
    require(y_replies == std::vector<std::string>{frame ? wide_reply : both}, "hang12 the waiter's reply");
    if (!frame) {
        require(z_replies == std::vector<std::string>{"$" + std::to_string(k1.size() + 2) +
                                                       "\r\nv-" + k1 + "\r\n"},
                "hang12 the local GET queued behind it is answered");
        (void)zid;
    }
    require(!lane_state.cut_waiting, "hang12 no FIFO member outlives its request");
    require(!joined && !orphan, "hang12 an already-published lowering never joins the frame FIFO");

    // Teardown: every cut and admission released, lanes drained, no FIFO membership left.
    for (unsigned i = 2; i < 8; ++i) pool.unregister_snapshot(f.server, &cuts[i], f.io_id);
    f.server.atomic_retire_group(f.io_id, admission);
    for (auto& c : clients) script_window_forget(f.server, f.io_id, *c);
    for (auto& c : clients) command_client_disconnected(c.get());
    f.leave_read_local();
    for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
        f.loops[tid].read_local_impl().deferred.drain_shutdown();
        for (Shard* shard : f.server.thread(tid).shards())
            shard->store().configure_read_local(false, {});
    }
    for (auto& c : clients) f.server.thread(f.io_id).release_wb_slot(c->wb_slot());
    pool.reap_deferred();
    // The ACL registry is process-global and keeps the first server it saw: shut it down with
    // this fixture, or the next row's fixture (another frame layout) is written through a stale
    // server pointer (found when the part-2 variants first ran after these in one ASAN process).
    acl_shutdown();
    command_bind_server(nullptr);
    std::printf("PASS hang12 %s %s: waiter answered after %u passes\n", variant, entry, passes);
}

// hang12 part 2 (audit F3): the room-only branch of cut_window_admits and the frame FIFO head it
// passes. A FRAME F (connection F's owner-routed cross-shard MGET) is refused by a full window and
// waits at the FIFO head, unparsed. One cut retires. G's lane MGET (already published, recorded
// fallback) must then be lowered with that room, ahead of F, without joining the FIFO; F keeps its
// place and is admitted once G's cut retires. `gate` also fills the lane to its parse gate
// (read_local_parse_slice, half of the admit cap) with H1/H2's local GETs behind G, so F's re-parse
// cannot run until the lane drains, and the lane cannot drain until G's lowering is admitted. A
// build in which a lowering waited for an EMPTY FIFO would have G wait for F, F for the parse gate,
// the gate for G: no progress (the "head-gate" variant fails on it; "head-room" fails at once).
// Production order per pass: the IO's resume visit (script_window_resume) and parse, then the
// executor's lane drain, then the owners.
static void hang12_head(bool gate, bool r7) {
    const char* variant = gate ? "gate" : "room";
    const char* entry = r7 ? "r7" : "plain";
    Fixture<true> f(false, 8, 16, 1, 6, true);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "hang12 head default ACL");
    for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
        auto& loop = f.loops[tid];
        ThreadCtx& thread = f.server.thread(tid);
        loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
        auto& lane = loop.read_local_impl();
        lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
        lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(kInboxSlots);
        require(lane.deferred.init(&f.server, &thread), "hang12 head lane reclamation queue");
        thread.bind_read_local_retire_sink(*lane.deferred.sink());
        for (Shard* shard : thread.shards())
            shard->store().configure_read_local(true, *lane.deferred.sink());
        loop.bind_fused_completion(nullptr, [](void*, Client*) {});
    }
    auto& reader = f.loops[f.io_id];
    f.io.fused_executor_ = &reader;
    f.io.refresh_notify_config();
    f.server.thread(f.io_id).set_read_local_lane_active(true);
    if (r7)
        reader.bind_read_local_demotion(
            &f.io, [](void* p, Client* c, const uint64_t* ids, const ReadLocalFallbackReason* why,
                      uint32_t n, uint32_t& demoted) {
                return static_cast<IoLoop*>(p)->r7_fused_demote_local_read_batch(c, ids, why, n,
                                                                                  demoted);
            });
    else
        reader.bind_read_local_demotion(
            &f.io, [](void* p, Client* c, const uint64_t* ids, const ReadLocalFallbackReason* why,
                      uint32_t n, uint32_t& demoted) {
                return static_cast<IoLoop*>(p)->fused_demote_local_read_batch(c, ids, why, n,
                                                                             demoted);
            });
    // A small admit cap puts the parse gate (half of it) within reach of three lane entries. The
    // fused pass adopts the debug cap at a rotation boundary; this test drives no rotation.
    constexpr uint32_t kCap = 8;
    if (gate) {
        f.server.set_debug_read_local_lane_cap(kCap);
        reader.read_local_impl().lane_admit_cap = static_cast<uint16_t>(kCap);
    }
    const int32_t s1 = f.server.thread(0).shards().front()->id();
    const int32_t s2 = f.server.thread(1).shards().front()->id();
    const std::string k1 = f.key(s1), k2 = f.key(s2);
    std::vector<std::unique_ptr<Client>> clients;
    auto connect = [&](uint64_t id) -> Client& {
        clients.push_back(std::make_unique<Client>(-1));
        Client& c = *clients.back();
        f.client(c);
        c.set_id(id);
        command_client_connected(&c, "127.0.0.1:27499", "127.0.0.1:27400", false, 1000);
        return c;
    };
    auto wire = [](std::initializer_list<std::string> args) {
        std::string out = "*" + std::to_string(args.size()) + "\r\n";
        for (const auto& s : args) out += "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n";
        return out;
    };
    auto input = [&](Client& c, const std::string& text) {
        require(c.rpos() == c.rlen(), "hang12 head input lands after the parsed prefix");
        if (c.rob().in_flight() == 0) c.reset_rbuf_at_quiescence();
        size_t available = 0;
        require(c.read_space_impl<false>(text.size(), available, true, 1u << 20, 0) != nullptr &&
                    available >= text.size(),
                "hang12 head receive space");
        std::memcpy(c.rbuf() + c.rlen(), text.data(), text.size());
        c.commit_read(text.size());
    };
    auto& pool = f.io.scatter_pool_;
    // The IO's per-connection visit: the resume rule first (only it clears a refused frame's
    // backpressure), then the parse, which starts with the lane parse gate.
    auto visit = [&](Client& c) {
        if (c.atomic_backpressure()) script_window_resume(f.server, pool, f.io_id, c);
        if (!c.parse_backpressure() && c.has_input())
            (void)f.io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
    };
    auto owners = [&] {
        for (int round = 0; round < 4; ++round)
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                f.loops[tid].drain_tasks(true);
                f.loops[tid].flush_xshard_commits();
            }
        (void)pool.refresh_snapshot_floor(f.server, f.io_id);
    };
    auto retire = [&](Client& c) {
        std::vector<std::string> replies;
        c.rob().drain([&](Op& op) {
            if (op.has_scatter_state())
                xshard_retire(f.server, f.server.thread(f.io_id), f.io.ring_, c, op, pool, f.io_id,
                              nullptr, nullptr, nullptr);
            std::string s;
            if (op.direct_len) s.assign(op.direct, op.direct_len);
            s.append(op.reply.data(), op.reply.size());
            if (op.reply_code_) {
                char b[64];
                s.append(b, format_reply_code(b, op.reply_code_, op.reply_ival_));
            }
            replies.push_back(s);
        });
        return replies;
    };
    Client& setter = connect(30);
    for (const auto& key : {k1, k2}) {
        input(setter, wire({"SET", key, "v-" + key}));
        visit(setter);
        owners();
        require(retire(setter) == std::vector<std::string>{"+OK\r\n"}, "hang12 head preload SET");
    }
    const std::string mget = wire({"MGET", k1, k2});
    const std::string both = "*2\r\n$" + std::to_string(k1.size() + 2) + "\r\nv-" + k1 + "\r\n$" +
                             std::to_string(k2.size() + 2) + "\r\nv-" + k2 + "\r\n";
    // An MGET with more than a batch of keys for every worker is an owner-routed frame on every parse
    // (READLOCAL.9): the same two keys again and again.
    const uint32_t pairs = f.server.nthreads() * kReadLocalDrainChunkOps / 2 + 1;
    std::string wide = "*" + std::to_string(2 * pairs + 1) + "\r\n$4\r\nMGET\r\n";
    std::string wide_reply = "*" + std::to_string(2 * pairs) + "\r\n";
    for (uint32_t i = 0; i < pairs; ++i) {
        for (const auto& key : {k1, k2}) wide += "$" + std::to_string(key.size()) + "\r\n" + key + "\r\n";
        wide_reply += both.substr(4);
    }
    auto value = [](const std::string& key) {
        return "$" + std::to_string(key.size() + 2) + "\r\nv-" + key + "\r\n";
    };

    // 1. A full window: active atomic work and eight registered cuts on the reader IO.
    uint64_t admission = 0;
    require(f.server.atomic_try_admit(f.io_id, admission, 1), "hang12 head active atomic work");
    SnapshotCut cuts[8];
    for (auto& cut : cuts) {
        cut.snapshot = f.server.atomic_snapshot();
        require(pool.register_snapshot(f.server, &cut, f.io_id), "hang12 head fill the window");
    }
    auto& lane_state = f.server.multi_retry_lane(f.io_id);

    // 2. F's owner-routed frame is refused and waits, unparsed, at the FIFO head.
    Client& fc = connect(31);
    input(fc, wide);
    visit(fc);
    require(fc.atomic_backpressure() && lane_state.cut_waiting && fc.rob().in_flight() == 0 &&
                fc.has_frame() && fc.has_input(),
            "hang12 head a refused frame waits in the FIFO, unparsed");

    // 3. G's lane MGET (already published) with a recorded fallback; `gate` queues H1/H2's local
    //    GETs behind it until the lane reaches its parse gate.
    Client& g = connect(32);
    input(g, mget);
    visit(g);
    const uint64_t gid = g.rob().dispatch_id() - 1;
    require(g.rob().pending_read_local(gid) && g.rob().local_mget_fence_pending(),
            "hang12 head G's MGET waits in the local lane");
    reader.preserve_local_read_fallback(&g, gid, ReadLocalFallbackReason::AtomicPending);
    Client& h1 = connect(33);
    Client& h2 = connect(34);
    if (gate) {
        input(h1, wire({"GET", k1}));
        visit(h1);
        input(h2, wire({"GET", k2}));
        visit(h2);
        require(h1.rob().pending_read_local(h1.rob().dispatch_id() - 1) &&
                    h2.rob().pending_read_local(h2.rob().dispatch_id() - 1),
                "hang12 head two local GETs queue behind G's MGET");
        const auto& lane = reader.read_local_impl();
        const uint32_t mark = std::max<uint32_t>(
            1, lane.lane_admit_cap / 2);  // historical half-lane arming mark
        require(lane.lane_count >= mark || lane.lane_demotion_demand >= mark,
                "hang12 head the lane reaches its parse gate");
    }

    // 4. One cut retires: room for exactly one more.
    pool.unregister_snapshot(f.server, &cuts[0], f.io_id);
    require(pool.can_register_snapshot(), "hang12 head one slot is free");
    std::printf("ARMED hang12 head %s %s: frame queued at the FIFO head (backpressure=%d), lane "
                "MGET with a fallback behind it%s, one slot free\n",
                variant, entry, fc.atomic_backpressure(),
                gate ? ", lane at its parse gate" : "");

    if (!gate) {
        // 5. The executor's drain lowers G with that room; F keeps its place.
        reader.drain_local_reads();
        if (g.rob().pending_read_local(gid))
            std::fprintf(stderr, "hang12 head room %s: G not lowered: cut_waiting=%d room=%d\n",
                         entry, lane_state.cut_waiting, pool.can_register_snapshot());
        require(!g.rob().pending_read_local(gid),
                "hang12 head an already-published lowering takes free room without queueing "
                "behind the frame FIFO");
        require(lane_state.cut_waiting && fc.atomic_backpressure() && !pool.can_register_snapshot(),
                "hang12 head the frame keeps its FIFO place while G holds the slot");
        for (unsigned pass = 0; pass < 8 && g.rob().at(gid).state != OpState::Done; ++pass) owners();
        require(retire(g) == std::vector<std::string>{both}, "hang12 head G's lowered MGET");
        require(pool.can_register_snapshot(), "hang12 head G's cut retired with its scatter");
    }

    // 6. Liveness, in production order: F, G (and H1/H2) are all answered within 64 passes.
    std::vector<std::string> f_replies, g_replies, h1_replies, h2_replies;
    if (!gate) g_replies.push_back(both);
    unsigned passes = 0;
    auto done = [&] {
        return !f_replies.empty() && !g_replies.empty() &&
               (!gate || (!h1_replies.empty() && !h2_replies.empty()));
    };
    for (; passes < 64 && !done(); ++passes) {
        visit(fc);
        reader.drain_local_reads();
        owners();
        for (auto& s : retire(fc)) f_replies.push_back(s);
        for (auto& s : retire(g)) g_replies.push_back(s);
        for (auto& s : retire(h1)) h1_replies.push_back(s);
        for (auto& s : retire(h2)) h2_replies.push_back(s);
    }
    if (!done())
        std::fprintf(stderr,
                     "hang12 head %s %s: after %u passes f=%zu g=%zu h1=%zu h2=%zu cut_waiting=%d "
                     "f_backpressure=%d g_pending_local=%d room=%d\n",
                     variant, entry, passes, f_replies.size(), g_replies.size(), h1_replies.size(),
                     h2_replies.size(), lane_state.cut_waiting, fc.atomic_backpressure(),
                     g.rob().pending_read_local(gid), pool.can_register_snapshot());
    require(done(), gate ? "hang12 head the frame head, the lane parse gate and the lowering wait "
                           "for each other"
                         : "hang12 head the queued frame is admitted after the lowering's cut");
    require(f_replies == std::vector<std::string>{wide_reply} && g_replies == std::vector<std::string>{both},
            "hang12 head F's and G's replies");
    if (gate)
        require(h1_replies == std::vector<std::string>{value(k1)} &&
                    h2_replies == std::vector<std::string>{value(k2)},
                "hang12 head the local GETs behind G");
    script_window_resume(f.server, pool, f.io_id, fc);  // the next head lookup prunes F's member
    require(!lane_state.cut_waiting, "hang12 head no FIFO member outlives its request");

    // Teardown.
    for (unsigned i = 1; i < 8; ++i) pool.unregister_snapshot(f.server, &cuts[i], f.io_id);
    f.server.atomic_retire_group(f.io_id, admission);
    if (gate) {
        f.server.set_debug_read_local_lane_cap(0);
        reader.read_local_impl().lane_admit_cap = static_cast<uint16_t>(kInboxSlots);
    }
    for (auto& c : clients) script_window_forget(f.server, f.io_id, *c);
    for (auto& c : clients) command_client_disconnected(c.get());
    f.leave_read_local();
    for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
        f.loops[tid].read_local_impl().deferred.drain_shutdown();
        for (Shard* shard : f.server.thread(tid).shards())
            shard->store().configure_read_local(false, {});
    }
    for (auto& c : clients) f.server.thread(f.io_id).release_wb_slot(c->wb_slot());
    pool.reap_deferred();
    acl_shutdown();  // process-global registry: see hang12_cycle's teardown
    command_bind_server(nullptr);
    std::printf("PASS hang12 head %s %s: frame, lowering%s answered after %u passes\n", variant,
                entry, gate ? " and local GETs" : "", passes);
}
