// Included in CoreConcurrencyTest after rlorder_checks.inc.
// rlxshard (paper correctness review, TomoKV 1.1.2): the forced cross-shard read-local schedule.
//
// The reviewer's request: queue two GETs on one connection, commit a concurrent CROSS-SHARD atomic
// MSET, force different cleanup timing on the two shards, exercise an older local GET followed by
// a younger GET that falls back to the owner (EX), including the case where the first read starts
// without a history hold, and verify that the connection never observes the group's new value
// and then its predecessor.
//
// Sibling of the rlorder row (tests/rlorder_checks.inc), built the same way: the production fused
// parser (plain parse_and_dispatch or the reordered r7_parse_and_dispatch), the executor's local
// lane with the matching demotion entry, owner task execution, ROB retirement. What it adds: keys
// x and y on two shards with two owners (neither the reader's IO thread), and ONE atomic MSET
// {x, y} from another client, driven through the production cross-shard path one phase per step:
//   IF / IS  the MSET's part on the first-read / second-read key's shard, executed on its owner
//            (ExLoop::execute of the xshard_prepare task: the record is installed, epoch 0,
//            the key enters its shard's foreign-read filter)
//   D        the group decision: flush_xshard_commits on the last installer (ticket drawn,
//            atomic_snapshot advances), then the writer's reply retires on the IO
//   CF / CS  the post-commit cleanup of the group's record on that shard (atomic_cleanup_cycle on
//            its owner, the owner pass's own floor/cutoff handshake)
// and the reader's steps, each one deterministic call:
//   P        parse "GET F; GET S" in one pass;  P1 / P2: GET F and GET S in two parse passes
//   L1 / L2  one lane quantum each: ExLoop::drain_local_reads_bounded(1), the drain's own chunk
//            boundary (a local attempt that fails is demoted to its owner there)
//   OS / OF  owner execution of the reader ops that went to an owner: OS the second read's owner
//            (the younger read runs first, the adversarial order), OF the first read's owner and
//            any other; ROB retirement follows the schedule
// No timing, no sleeps, no hook: nothing under src/ is changed or instrumented for this row.
//
// The younger GET leaves the lane by a condition production produces: the group's pending record
// on S (AtomicPending at parse or at its lane attempt), the order fence (the older GET was
// demoted), or, when S has no record at its lane attempt, the foreign-read scope an owner holds
// over S while it applies a multi-key write to it (FlatStore::foreign_read_scope_open, the scope
// xshard_plain_prepare opens): the attempt misses and is demoted. So in every read-local variant
// the second read is served by its owner.
//
// The history hold: the plain read hold (Rob::plain_hold, ScatterArenaPool::plain_hold_begin,
// published through publish_snapshot_floor as atomic_read_floor, which every owner's cleanup and
// promotion respects). The parser begins it only for a read parsed while the connection has an
// op in flight, so the FIRST read of an idle connection starts with no hold:
//   u1  GET F; GET S in one pass: GET F starts unheld, GET S begins the hold in the same pass
//   u2  GET F in one pass (no hold anywhere), GET S in a later pass (it begins the hold)
//   h1  an older GET c (served, unretired) is in flight: GET F begins the hold; one pass
//   h2  the same with GET F and GET S in two passes
// The second candidate, the read-local QSBR publication (ThreadCtx::publish_read_local_tick /
// _parked), holds the predecessor's BYTES, not its visibility:
//   pin a separate idle participant holds a capture throughout the schedule. Nothing
//       retired by collapse can be reclaimed, and the IO can still enter D-W5 scopes.
//   rot the reader is parked between its rotations and publishes a fresh tick before each lane
//       quantum; after every step every owner queue reclaims what grace allows
//
// Writer schedules (S = the second-read key): see rlxshard_schedule(). Cleanup timing per shard:
// early = immediately after the decision, late = after both reads were executed.
// Assertion per variant: replies are the old or the new committed value, and never first new
// then second old. The full row also fails as VACUOUS unless, for every arm, key order and cleanup
// timing, some variant returned the new value to the first read while the second was served by
// its owner.
struct RlxshardOutcome {
    std::string name, arm, order, timing;
    int first = -1, second = -1;
    bool first_lane = false, second_owner = false, violation = false;
};
static inline std::vector<RlxshardOutcome> rlxshard_outcomes_;

static std::vector<std::string> rlxshard_schedule(const std::string& sched, bool two_pass,
                                                  bool clean_f_early, bool clean_s_early) {
    std::vector<std::string> parse =
        two_pass ? std::vector<std::string>{"P1", "P2"} : std::vector<std::string>{"P"};
    std::vector<std::string> steps;
    auto add = [&](std::initializer_list<std::string> tokens) {
        for (const auto& t : tokens) {
            if (t == "P")
                steps.insert(steps.end(), parse.begin(), parse.end());
            else
                steps.push_back(t);
        }
    };
    if (sched == "pre")  // the group commits before the reader parses
        add({"IF", "IS", "D", "P", "L1", "L2", "O"});
    else if (sched == "mid1")  // after the parse (the reader's cut excludes it), before both reads
        add({"P", "IF", "IS", "D", "L1", "L2", "O"});
    else if (sched == "pass")  // u2/h2 only: between the two parse passes
        add({"P1", "IF", "IS", "D", "P2", "L1", "L2", "O"});
    else if (sched == "mid2")  // between the first read and the second read's lane attempt
        add({"P", "L1", "IF", "IS", "D", "L2", "O"});
    else if (sched == "mid3")  // after the second read left the lane, before its owner runs it
        add({"P", "L1", "L2", "IF", "IS", "D", "O"});
    else if (sched == "post")  // after both reads
        add({"P", "L1", "L2", "O", "IF", "IS", "D"});
    else if (sched == "split")  // both records installed before the reads, decided between them
        add({"P", "IF", "IS", "L1", "L2", "D", "O"});
    else if (sched == "spark")  // S's record pending at parse; F installed and decided after it
        add({"IS", "P", "IF", "D", "L1", "L2", "O"});
    else if (sched == "spark2")  // S's record pending at parse; F installed, decided between reads
        add({"IS", "P", "L1", "IF", "D", "L2", "O"});
    else if (sched == "fpark")  // F's record pending at parse
        add({"IF", "P", "IS", "D", "L1", "L2", "O"});
    // The decision between the two owner reads. F's owner installs last, so the group's commit
    // waits on F's owner, not on S's: an owner flushes its queued commits before its next batch
    // (slowlog armed, the default), so S's owner could not run GET S between its own install and
    // the decision.
    else if (sched == "oswap")  // records pending at the reads; decided between the owner reads
        add({"P", "IS", "IF", "L1", "L2", "OS", "D", "OF"});
    else if (sched == "oswap0")  // the whole group between the two owner reads
        add({"P", "L1", "L2", "OS", "IS", "IF", "D", "OF"});
    else
        require(false, "rlxshard unknown schedule");
    std::vector<std::string> split_owner;
    for (const auto& t : steps) {
        if (t == "O") {
            split_owner.push_back("OS");
            split_owner.push_back("OF");
        } else {
            split_owner.push_back(t);
        }
    }
    steps.swap(split_owner);
    std::vector<std::string> out;
    for (const auto& t : steps) {
        out.push_back(t);
        if (t == "D") {
            if (clean_f_early) out.push_back("CF");
            if (clean_s_early) out.push_back("CS");
        }
        if (t == "OF") {
            if (!clean_f_early) out.push_back("CF");
            if (!clean_s_early) out.push_back("CS");
        }
    }
    // A post-read decision: the "early" cleanup then runs after the reads as well, right after D.
    return out;
}

static void rlxshard_cycle(bool mirrored, const std::string& arm, const std::string& sched,
                           bool clean_x_early, bool clean_y_early, const std::string& hold,
                           bool rotating) {
    const bool read_local = arm != "rl0";
    const bool r7 = arm == "r7";
    const bool two_pass = hold == "u2" || hold == "h2";
    const bool held = hold == "h1" || hold == "h2";
    const std::string order = mirrored ? "yx" : "xy";
    const std::string timing =
        std::string("x") + (clean_x_early ? "e" : "l") + "y" + (clean_y_early ? "e" : "l");
    const std::string variant = "rlxshard-" + order + "-" + arm + "-" + sched + "-" + timing +
                                "-" + hold + "-" + (rotating ? "rot" : "pin");
    Fixture<true> f(false, 8, 16, 1, 6, read_local);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "rlxshard default ACL");
    require(f.server.reorder_learning(), "shared owner cost table from Server::init");
    auto& reader = f.loops[f.io_id];
    ThreadCtx& reader_thread = f.server.thread(f.io_id);
    std::optional<ReadLocalScope> pin;
    if (read_local) {
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
            auto& loop = f.loops[tid];
            ThreadCtx& thread = f.server.thread(tid);
            loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
            auto& lane = loop.read_local_impl();
            lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
            lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(kInboxSlots);
            require(lane.deferred.init(&f.server, &thread), "rlxshard lane reclamation queue");
            thread.bind_read_local_retire_sink(*lane.deferred.sink());
            for (Shard* shard : thread.shards())
                shard->store().configure_read_local(true, *lane.deferred.sink());
            loop.bind_fused_completion(nullptr, [](void*, Client*) {});
        }
        f.io.fused_executor_ = &reader;
        f.io.refresh_notify_config();
        reader_thread.set_read_local_lane_active(true);
        // Worker 6 owns none of the three keys and is distinct from IO 7.
        if (!rotating) pin.emplace(f.server.thread(6), f.server);
        if (r7)
            reader.bind_read_local_demotion(
                &f.io, [](void* p, Client* c, const uint64_t* ids,
                          const ReadLocalFallbackReason* why, uint32_t n, uint32_t& demoted) {
                    return static_cast<IoLoop*>(p)->r7_fused_demote_local_read_batch(c, ids, why,
                                                                                      n, demoted);
                });
        else
            reader.bind_read_local_demotion(
                &f.io, [](void* p, Client* c, const uint64_t* ids,
                          const ReadLocalFallbackReason* why, uint32_t n, uint32_t& demoted) {
                    return static_cast<IoLoop*>(p)->fused_demote_local_read_batch(c, ids, why, n,
                                                                                 demoted);
                });
    } else {
        f.io.refresh_notify_config();
    }
    require(f.server.read_local_enabled() == read_local, "rlxshard requested read-local arm");
    require(f.server.atomic_tracking_active() || f.server.cfg().atomic == 1,
            "rlxshard atomic 1 fixture");

    // x, y, c on three shards with three different owners, none of them the reader's IO (7).
    auto key_on = [&](uint32_t owner, const char* tag) {
        const int32_t sid = f.server.thread(owner).shards().front()->id();
        for (uint32_t i = 0; i < 200000; i++) {
            std::string name = std::string("rlxshard-") + tag + "-" + std::to_string(i);
            if (f.server.router().shard_of(FlatStore::hash_key(slice(name))) == sid) return name;
        }
        require(false, "rlxshard key synthesis");
        return std::string();
    };
    const uint32_t owner_x = 0, owner_y = 1, owner_c = 2;
    require(f.io_id != owner_x && f.io_id != owner_y && f.io_id != owner_c,
            "rlxshard owners are not the reader's IO");
    const std::string x = key_on(owner_x, "x"), y = key_on(owner_y, "y"),
                      c_key = key_on(owner_c, "c");
    const int32_t shard_x = f.server.router().shard_of(FlatStore::hash_key(slice(x)));
    const int32_t shard_y = f.server.router().shard_of(FlatStore::hash_key(slice(y)));
    require(shard_x != shard_y && f.server.worker_of_shard(shard_x) == owner_x &&
                f.server.worker_of_shard(shard_y) == owner_y,
            "rlxshard x and y on different shards with different owners");
    // Program-order roles: F is read first, S second.
    const std::string& kf = mirrored ? y : x;
    const std::string& ks = mirrored ? x : y;
    const int32_t shard_f = mirrored ? shard_y : shard_x, shard_s = mirrored ? shard_x : shard_y;
    const uint32_t owner_f = mirrored ? owner_y : owner_x, owner_s = mirrored ? owner_x : owner_y;
    const bool clean_f_early = mirrored ? clean_y_early : clean_x_early;
    const bool clean_s_early = mirrored ? clean_x_early : clean_y_early;

    std::vector<std::unique_ptr<Client>> clients;
    // The catalog outlives this server; the next one uses the same connection numbers.
    struct Leave {
        std::vector<std::unique_ptr<Client>>& all;
        ~Leave() { for (auto& c : all) command_client_disconnected(c.get()); }
    } leave{clients};
    auto connect = [&](uint64_t id) -> Client& {
        clients.push_back(std::make_unique<Client>(-1));
        Client& c = *clients.back();
        f.client(c);
        c.set_id(id);
        command_client_connected(&c, "127.0.0.1:28299", "127.0.0.1:28200", false, 1000);
        return c;
    };
    auto wire = [](std::initializer_list<std::string> args) {
        std::string out = "*" + std::to_string(args.size()) + "\r\n";
        for (const auto& s : args) out += "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n";
        return out;
    };
    auto input = [&](Client& c, const std::string& text) {
        require(c.rpos() == c.rlen(), "rlxshard input lands after the parsed prefix");
        if (c.rob().in_flight() == 0) c.reset_rbuf_at_quiescence();
        size_t available = 0;
        require(c.read_space_impl<false>(text.size(), available, true, 1u << 20, 0) != nullptr &&
                    available >= text.size(),
                "rlxshard receive space");
        std::memcpy(c.rbuf() + c.rlen(), text.data(), text.size());
        c.commit_read(text.size());
    };
    auto parse = [&](Client& c) {
        for (unsigned pass = 0; pass < 8 && c.has_input(); ++pass) {
            if (r7)
                (void)f.io.r7_parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
            else
                (void)f.io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
        }
        require(c.rpos() == c.rlen(), "rlxshard the whole input parses");
    };
    // Before the schedule's D the group's commit stays queued on its last installer: an owner
    // pass that runs reader tasks then is the installer's own pass (drain, then flush at D).
    bool decided = false;
    auto owner_pass = [&](uint32_t tid) {
        f.loops[tid].drain_tasks(true);
        if (decided) f.loops[tid].flush_xshard_commits();
    };
    auto all_owners = [&] {
        for (int round = 0; round < 4; ++round)
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) owner_pass(tid);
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
        // What the IO's write-back does after retirement: release the connection's read hold.
        if (c.rob().plain_hold().live())
            f.io.scatter_pool_.plain_hold_retire(f.server, c.rob().plain_hold(),
                                                 c.rob().flush_id(), c.rob().quiesced(), f.io_id);
        return replies;
    };
    auto value = [&](const char* tag, const std::string& key) {
        std::string v = std::string(tag) + ":" + key + ":";
        if (v.size() < 100) v.append(100 - v.size(), 'p');
        return v;
    };
    auto bulk = [](const std::string& v) {
        return "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
    };
    auto decode = [&](const std::string& reply, const std::string& key) {
        if (reply == bulk(value("old", key))) return 0;
        if (reply == bulk(value("new", key))) return 1;
        return -1;
    };
    // Every IO capture ends before owner reclamation. Only the independent pin can delay grace.
    uint64_t reclaimed = 0;
    auto reclaim = [&] {
        if (!read_local) return;
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
            reclaimed += f.loops[tid].read_local_impl().deferred.drain_ready();
    };
    auto rotation_begin = [&] {
        if (read_local) reader_thread.require_read_local_quiescent();
    };
    auto rotation_end = [&] {
        if (read_local) reader_thread.require_read_local_quiescent();
        if (read_local && rotating) reader_thread.publish_read_local_parked(f.server.read_local_epoch());
    };

    // The writer: another connection. Its SETs execute on the owner directly; its MSET goes
    // through xshard_prepare and one owner task per shard.
    Client& writer = connect(30);
    auto set = [&](const std::string& key, const std::string& v) {
        const std::string reply = command(f, writer, {Slice("SET"), slice(key), slice(v)});
        require(reply == "+OK\r\n" || reply.empty(), "rlxshard writer SET");
    };
    for (const auto& key : {x, y, c_key}) set(key, value("old", key));

    Client& r = connect(21);
    // Warm-up, as rlorder: the connection's first read arms its read-local tracking.
    rotation_begin();
    input(r, wire({"GET", c_key}));
    parse(r);
    for (unsigned pass = 0; pass < 16 && r.rob().in_flight(); ++pass) {
        if (read_local) reader.drain_local_reads();
        all_owners();
    }
    rotation_end();
    require(retire(r) == std::vector<std::string>{bulk(value("old", c_key))}, "rlxshard warm-up");
    require(!r.rob().plain_hold().live() && f.server.atomic_read_floor() == UINT64_MAX,
            "rlxshard no hold and no floor before the schedule");
    if (held) {
        // An older GET c, served and not yet retired (its reply waits for the write-back).
        rotation_begin();
        input(r, wire({"GET", c_key}));
        parse(r);
        for (unsigned pass = 0; pass < 16 && r.rob().at(r.rob().flush_id()).state.load() !=
                                                 OpState::Done;
             ++pass) {
            if (read_local) reader.drain_local_reads();
            all_owners();
        }
        rotation_end();
        require(r.rob().in_flight() == 1 &&
                    r.rob().at(r.rob().flush_id()).state.load() == OpState::Done,
                "rlxshard the older GET c is served and in flight");
    }
    const uint64_t c_replies = held ? 1 : 0;
    const ReadLocalStats before = read_local ? reader_thread.read_local_stats() : ReadLocalStats{};

    // The MSET's prepared group (prepared up front: preparation reserves the IO-side group and
    // draws nothing; the parts below are the phases the schedule places).
    // Op arguments borrow their bytes (normally the receive buffer): keep them alive.
    const std::string new_x = value("new", x), new_y = value("new", y);
    Op& mset = prepare(writer, {Slice("MSET"), slice(x), slice(new_x), slice(y), slice(new_y)},
                       f.server);
    const uint64_t mset_id = writer.rob().dispatch_id();
    ScatterDispatch dispatch;
    require(xshard_prepare(f.server, mset, f.io.scatter_pool_, f.io_id, writer.id(), dispatch,
                           false, &writer) == ScatterPrepare::Ready &&
                dispatch.nshards == 2 && dispatch.atomic_write,
            "rlxshard an atomic MSET group over two shards");
    mset.attach_scatter_state(dispatch.state);
    writer.atomic_group_started();
    writer.rob().publish();
    Task part_f{}, part_s{};
    for (uint32_t i = 0; i < dispatch.nshards; ++i) {
        const int32_t sid = xshard_dispatch_shard(dispatch, i);
        const Task t{&writer, mset_id, sid, dispatch.state};
        if (sid == shard_f)
            part_f = t;
        else if (sid == shard_s)
            part_s = t;
    }
    require(part_f.client && part_s.client, "rlxshard one part per shard");

    uint64_t id_f = 0, id_s = 0;
    bool hold_at_first_parse = false, hold_at_second_parse = false;
    uint64_t cut_f = 0, cut_s = 0, group_ticket = 0;
    std::string trace, cleanup_f = "none", cleanup_s = "none";
    auto record = [&](FlatStore& store, uint64_t hash, const std::string& key) {
        return store.atomic_has_record(hash, slice(key));
    };
    FlatStore& store_f = f.server.shard(shard_f).store();
    FlatStore& store_s = f.server.shard(shard_s).store();
    const uint64_t hash_f = FlatStore::hash_key(slice(kf)), hash_s = FlatStore::hash_key(slice(ks));
    std::string forced = "-";
    auto lane_step = [&] {
        if (!read_local) return;
        rotation_begin();
        // The younger GET is the next lane entry and S has no record: the owner of S is applying
        // a multi-key write to it (foreign-read scope), so the local attempt misses.
        const bool s_next = r.rob().pending_read_local(id_s) && !r.rob().pending_read_local(id_f);
        const bool scope = s_next && !record(store_s, hash_s, ks);
        if (s_next) forced = scope ? "scope" : "record";
        if (scope) store_s.foreign_read_scope_open(hash_s);
        reader.drain_local_reads_bounded(1);
        if (scope) store_s.foreign_read_scope_close(hash_s);
        rotation_end();
    };
    auto cleanup = [&](uint32_t owner, FlatStore& store, uint64_t hash, const std::string& key,
                       std::string& outcome) {
        const bool had = record(store, hash, key);
        f.loops[owner].atomic_cleanup_cycle(256);
        const bool has = record(store, hash, key);
        outcome = !had ? "none" : has ? "held" : "done";
    };
    bool first_lane = false, second_lane = false;
    for (const std::string& step : rlxshard_schedule(sched, two_pass, clean_f_early, clean_s_early)) {
        if (!trace.empty()) trace += ' ';
        trace += step;
        if (step == "P" || step == "P1") {
            id_f = r.rob().dispatch_id();
            id_s = id_f + 1;
            rotation_begin();
            input(r, step == "P" ? wire({"GET", kf}) + wire({"GET", ks}) : wire({"GET", kf}));
            parse(r);
            rotation_end();
            hold_at_first_parse = r.rob().plain_hold().live();
            if (step == "P") hold_at_second_parse = hold_at_first_parse;
        } else if (step == "P2") {
            id_s = r.rob().dispatch_id();
            require(id_s == id_f + 1, "rlxshard GET S follows GET F");
            rotation_begin();
            input(r, wire({"GET", ks}));
            parse(r);
            rotation_end();
            hold_at_second_parse = r.rob().plain_hold().live();
        } else if (step == "L1" || step == "L2") {
            const bool f_was_done = r.rob().at(id_f).state.load() == OpState::Done;
            const bool s_was_done = r.rob().at(id_s).state.load() == OpState::Done;
            lane_step();
            if (!f_was_done && r.rob().at(id_f).state.load() == OpState::Done) first_lane = true;
            if (!s_was_done && r.rob().at(id_s).state.load() == OpState::Done) second_lane = true;
        } else if (step == "OS") {
            // The younger read's owner runs first: the order an owner on another CPU can take.
            for (unsigned round = 0; round < 4; ++round) owner_pass(owner_s);
            require(r.rob().at(id_s).state.load() == OpState::Done,
                    "rlxshard the second read executed (lane or its owner)");
        } else if (step == "OF") {
            for (unsigned round = 0; round < 8; ++round) {
                owner_pass(owner_f);
                for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
                    if (tid != owner_f) owner_pass(tid);
                if (read_local) {
                    rotation_begin();
                    reader.drain_local_reads();
                    rotation_end();
                }
            }
            require(r.rob().at(id_f).state.load() == OpState::Done &&
                        r.rob().at(id_s).state.load() == OpState::Done,
                    "rlxshard both reads executed");
        } else if (step == "IF" || step == "IS") {
            const Task& part = step == "IF" ? part_f : part_s;
            const uint32_t owner = step == "IF" ? owner_f : owner_s;
            require(f.loops[owner].execute(part), "rlxshard MSET part executed on its owner");
            FlatStore& store = step == "IF" ? store_f : store_s;
            require(record(store, step == "IF" ? hash_f : hash_s, step == "IF" ? kf : ks),
                    "rlxshard the part installed a pending record");
        } else if (step == "D") {
            const uint64_t snapshot = f.server.atomic_snapshot();
            f.loops[owner_f].flush_xshard_commits();
            f.loops[owner_s].flush_xshard_commits();
            require(mset.state.load() == OpState::Done && f.server.atomic_snapshot() > snapshot,
                    "rlxshard the group is decided (ticket published)");
            group_ticket = f.server.atomic_snapshot();
            decided = true;
            rotation_begin();
            require(retire(writer) == std::vector<std::string>{"+OK\r\n"},
                    "rlxshard MSET acknowledged");
            rotation_end();
        } else if (step == "CF") {
            cleanup(owner_f, store_f, hash_f, kf, cleanup_f);
        } else if (step == "CS") {
            cleanup(owner_s, store_s, hash_s, ks, cleanup_s);
        } else {
            require(false, "rlxshard unknown step");
        }
        reclaim();
    }
    require(decided, "rlxshard the group was decided");
    {
        const Op& op_f = r.rob().at(id_f);
        const Op& op_s = r.rob().at(id_s);
        const uint64_t now = f.server.atomic_snapshot();
        cut_f = op_f.has_read_cut() ? op_f.read_cut(now) : UINT64_MAX;
        cut_s = op_s.has_read_cut() ? op_s.read_cut(now) : UINT64_MAX;
    }
    const ReadLocalStats after = read_local ? reader_thread.read_local_stats() : ReadLocalStats{};
    rotation_begin();
    const std::vector<std::string> replies = retire(r);
    rotation_end();
    require(replies.size() == c_replies + 2, "rlxshard every reply retired");
    const int first = decode(replies[c_replies], kf);
    const int second = decode(replies[c_replies + 1], ks);
    const bool second_owner = !second_lane;
    const bool violation = first == 1 && second == 0;
    auto word = [](int v) { return v < 0 ? "?" : v ? "new" : "old"; };
    // The order-fence counter exists from the read-order fix on; the pre-fix source has none.
    auto order_fence = [](const auto& stats) -> uint64_t {
        if constexpr (requires { stats.fallback_order_fence; })
            return stats.fallback_order_fence;
        else
            return 0;
    };
    std::printf("ARMED rlxshard %s: first %s=%s via %s, second %s=%s via %s (forced %s); "
                "hold at GET F parse %s, at GET S parse %s; cuts %llu/%llu, ticket %llu; "
                "cleanup F %s, S %s; fallbacks atomic %llu fence %llu; reclaimed %llu; steps %s\n",
                variant.c_str(), kf.c_str(), word(first), first_lane ? "lane" : "owner",
                ks.c_str(), word(second), second_lane ? "lane" : "owner", forced.c_str(),
                hold_at_first_parse ? "live" : "none", hold_at_second_parse ? "live" : "none",
                static_cast<unsigned long long>(cut_f), static_cast<unsigned long long>(cut_s),
                static_cast<unsigned long long>(group_ticket), cleanup_f.c_str(),
                cleanup_s.c_str(),
                static_cast<unsigned long long>(after.fallback_atomic_pending -
                                                before.fallback_atomic_pending),
                static_cast<unsigned long long>(order_fence(after) - order_fence(before)),
                static_cast<unsigned long long>(reclaimed), trace.c_str());
    require(first >= 0 && second >= 0, "rlxshard replies carry the old or the new value");
    if (violation)
        std::printf("VIOLATION rlxshard %s: the second read returned the OLD %s after the first "
                    "read returned the NEW %s (one atomic MSET wrote both)\n",
                    variant.c_str(), ks.c_str(), kf.c_str());
    rlxshard_outcomes_.push_back(
        {variant, arm, order, timing, first, second, first_lane, second_owner, violation});

    if (pin) {
        f.server.thread(6).require_read_local_capture();
        require(!reclaimed, "rlxshard the pinned capture prevents every early free");
        pin.reset();
    }
    if (read_local) f.leave_read_local();
    // Settle: every record collapses once no hold remains, every retired object is reclaimed.
    require(!r.rob().plain_hold().live() && f.server.atomic_read_floor() == UINT64_MAX,
            "rlxshard the hold ends at retirement");
    for (unsigned round = 0; round < 4; ++round)
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
            f.loops[tid].atomic_cleanup_cycle(256);
    require(!store_f.atomic_has_records() && !store_s.atomic_has_records(),
            "rlxshard every record collapses after the reads retired");
    f.io.scatter_pool_.reap_deferred(UINT32_MAX);
    for (auto& c : clients) script_window_forget(f.server, f.io_id, *c);
    if (read_local)
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
            f.loops[tid].read_local_impl().deferred.drain_shutdown();
            for (Shard* shard : f.server.thread(tid).shards())
                shard->store().configure_read_local(false, {});
        }
    for (unsigned shard = 0; shard < f.server.nshards(); ++shard)
        f.server.shard(shard).store().atomic_shutdown_release_records();
    for (auto& c : clients) f.server.thread(f.io_id).release_wb_slot(c->wb_slot());
    f.io.scatter_pool_.reap_deferred();
    acl_shutdown();
    command_bind_server(nullptr);
    std::printf("PASS rlxshard %s\n", variant.c_str());
    std::fflush(stdout);  // a later fatal require() must not swallow this variant's record
}

// Every variant of the row, in a fixed order. u1/h1 use the one-pass schedules, u2/h2 add "pass".
template <typename Fn>
static void rlxshard_for_each(Fn&& fn) {
    for (bool mirrored : {false, true})
        for (const char* arm : {"plain", "r7", "rl0"})
            for (const char* hold : {"u1", "u2", "h1", "h2"})
                for (const char* sched : {"pre", "mid1", "pass", "mid2", "mid3", "post", "split",
                                          "spark", "spark2", "fpark", "oswap", "oswap0"})
                    for (bool cx : {true, false})
                        for (bool cy : {true, false})
                            for (bool rotating : {false, true}) {
                                const std::string h = hold, s = sched, a = arm;
                                if (s == "pass" && (h == "u1" || h == "h1")) continue;
                                if (a == "rl0" && rotating) continue;
                                fn(mirrored, a, s, cx, cy, h, rotating);
                            }
}

static std::string rlxshard_name(bool mirrored, const std::string& arm, const std::string& sched,
                                 bool cx, bool cy, const std::string& hold, bool rotating) {
    return "rlxshard-" + std::string(mirrored ? "yx" : "xy") + "-" + arm + "-" + sched + "-x" +
           (cx ? "e" : "l") + "y" + (cy ? "e" : "l") + "-" + hold + "-" + (rotating ? "rot" : "pin");
}

// The whole row's verdict: no violation, and the dangerous window was open for every arm, key
// order and cleanup timing (a first read that returned the NEW value while the second read was
// served by its owner).
static void rlxshard_verdict(bool full) {
    unsigned violations = 0, vacuous = 0;
    for (const auto& o : rlxshard_outcomes_) violations += o.violation;
    if (full) {
        for (const char* arm : {"plain", "r7", "rl0"})
            for (const char* order : {"xy", "yx"})
                for (const char* timing : {"xeye", "xeyl", "xlye", "xlyl"}) {
                    unsigned oo = 0, on = 0, nn = 0, no = 0, window = 0, lane_window = 0;
                    for (const auto& o : rlxshard_outcomes_) {
                        if (o.arm != arm || o.order != order || o.timing != timing) continue;
                        oo += o.first == 0 && o.second == 0;
                        on += o.first == 0 && o.second == 1;
                        nn += o.first == 1 && o.second == 1;
                        no += o.first == 1 && o.second == 0;
                        window += o.first == 1 && o.second_owner;
                        lane_window += o.first == 1 && o.first_lane && o.second_owner;
                    }
                    std::printf("TALLY rlxshard %s %s %s: old/old %u old/new %u new/new %u "
                                "new/old %u; first new + second by owner %u (first via lane %u)\n",
                                arm, order, timing, oo, on, nn, no, window, lane_window);
                    if (!window) {
                        std::printf("VACUOUS rlxshard %s %s %s: no variant opened the window\n",
                                    arm, order, timing);
                        ++vacuous;
                    }
                }
    }
    std::printf("rlxshard verdict: %zu variants, %u violations, %u vacuous timings\n",
                rlxshard_outcomes_.size(), violations, vacuous);
    std::fflush(stdout);  // require() leaves through _Exit: the tally must reach the log first
    require(violations == 0,
            "rlxshard a younger read observed the predecessor after an older read of the same "
            "connection observed the group's new value");
    require(vacuous == 0,
            "rlxshard vacuous: a timing never returned the new value to the first read while the "
            "second read was served by its owner");
}
