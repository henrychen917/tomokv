// Fresh EXEC may keep the queued bytes and WATCH authority only. Exercise a
// full remote lane independently of the ACL check on the eventual replan.
static void exec_room(Server& s, bool revoke) {
    IoLoop loop;
    loop.srv_ = &s;
    loop.self_ = &s.thread(0);
    Client c(-1), admin(-1);
    const auto a = key_on(s, 1, "f1");
    Request grant({"ACL", "SETUSER", "limited", "on", "nopass", "~*", "+get"});
    acl_command_entry(loop, admin, grant.op);
    uint32_t id;
    require(grant.reply() == "+OK\r\n" && acl_find_user(Slice("limited"), id), "grant");
    c.set_acl_user_idx(id);
    c.set_authenticated(true);
    require(multi_io(s, c, {"MULTI"}) == "+OK\r\n" &&
            multi_io(s, c, {"GET", a}) == "+QUEUED\r\n", "queue GET");
    auto& session = *c.multi_session();
    const auto bytes = session.query_bytes;
    auto& op = *c.rob().acquire();
    require(op.push_arg(Slice("EXEC")), "EXEC");
    op.spec = command_lookup(op.arg(0));
    MultiExecState* state = nullptr;
    auto stage = [&] {
        require(multi_handle_io(s, c, op, 0, state) == MultiIoAction::Dispatch &&
                state && state->commands.size() == 1 && s.atomic_inflight() == 1, "stage");
    };
    stage();
    require(state->commands[0]->kind == MultiCommandKind::Local, "initial permission");
    auto& owner = s.thread(s.worker_of_shard(1));
    auto free = owner.task_free_slots(0);
    require(free, "lane starts empty");
    for (unsigned i = 0; i < free; ++i)
        require(owner.post_task_quiet(0, Task{nullptr, i, 1, nullptr}, loop.self_->sig()), "fill");
    bool touched[kMaxThreads]{}, full = false;
    uint32_t list[kMaxThreads], count = 0;
    session.next_queue_op_id = 1;
    require(!multi_dispatch_attempt<false>(s, *loop.self_, loop.scatter_pool_, c, op, state, 0,
                touched, list, count, [&] { c.rob().publish(); }, &full) && full && !count &&
                !c.rob().in_flight(), "refused unpublished EXEC");
    owner.drain_tasks_unmasked([](const Task& t) { require(!t.client, "no child posted"); });
    if (!revoke)
        require(!s.atomic_inflight() && !session.pending && session.active && bytes &&
                session.query_bytes == bytes && session.queue.size() == 1 &&
                session.queue[0].argv[1] == a && !session.next_queue_op_id,
                "refusal retained EXEC credit or lost syntax");
    else {
        Request deny({"ACL", "SETUSER", "limited", "-get"});
        acl_command_entry(loop, admin, deny.op);
        require(deny.reply() == "+OK\r\n", "revoke");
    }
    c.set_atomic_backpressure(false);
    stage();
    const auto& child = *state->commands[0];
    require(revoke ? (child.kind == MultiCommandKind::Prebuilt && child.key_args.empty() &&
                       std::string_view(child.op->reply.data(), child.op->reply.size()).starts_with("-NOPERM"))
                   : child.kind == MultiCommandKind::Local, "stale permission after refusal");
    require(multi_dispatch_attempt<false>(s, *loop.self_, loop.scatter_pool_, c, op, state, 0,
                touched, list, count, [&] { c.rob().publish(); }) &&
            !session.pending && !session.active && session.queue.empty() && !session.query_bytes,
            "commit did not consume queue");
    for (uint32_t i = 0; i < s.nthreads(); ++i)
        s.thread(i).drain_tasks_unmasked([&](const Task& t) { require(t.client == &c, "task"); });
    clear_unpublished_multi_record_refs(*state);
    op.detach_scatter_state();
    destroy_multi_state(state);
    require(!s.atomic_inflight(), "one retirement");
    if (revoke) {
        // This driver has no worker threads to consume remote permission
        // events. Exercise the regular release path on each destination.
        for (auto io : s.placement().ifid_threads()) {
            if (!io) continue;
            IoLoop peer;
            peer.srv_ = &s;
            peer.self_ = &s.thread(io);
            require(peer.pubsub_drain_events() == 1, "one remote ACL event");
            peer.self_->drain_clients([](Client*) {});
        }
    }
}

// A real producer prefix across a ROB wrap, including two destinations.
// Observe the *unpublished* state at each decode, then spend the last
// fresh credit. The next frame must keep its bytes and its exact place.
static void point_run(Server& s) {
    Client c(-1);
    c.set_id(94);
    c.set_ifid_thread(0);
    IoLoop loop;
    loop.srv_ = &s;
    loop.self_ = &s.thread(0);
    c.set_wb_slot(loop.self_->assign_wb_slot(&c));
    auto& rob = c.rob();
    for (unsigned i = 0; i < kRobWindow - 2; ++i) {
        auto& op = *rob.acquire();
        op.state.store(OpState::Done);
        rob.publish();
    }
    rob.drain([](Op&) {});
    const auto begin = rob.dispatch_id();
    const auto a = key_on(s, 0, "one");
    unsigned other = 1;
    while (other < s.nshards() && s.worker_of_shard(other) == s.worker_of_shard(0)) ++other;
    require(other < s.nshards(), "second owner");
    const auto b = key_on(s, other, "two");
    auto& left = s.thread(s.worker_of_shard(0));
    auto& right = s.thread(s.worker_of_shard(other));
    auto frame = [](std::initializer_list<std::string> args) {
        std::string out = "*" + std::to_string(args.size()) + "\r\n";
        for (const auto& v : args) out += "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
        return out;
    };
    auto prefix = frame({"SET", a, "1"}) + frame({"GET", b}) + frame({"INCR", a});
    auto refused = frame({"GET", a});
    auto special = frame({"SET", b, "x", "NX"});
    auto wire = prefix + refused + special + "*2\r\n$3\r\nGET\r\n$2\r\na";
    std::memcpy(c.rbuf(), wire.data(), wire.size());
    c.commit_read(wire.size());
    auto& floor = loop.self_->task_line().holder;
    floor.set(left.id(), left.task_free_slots(0) - 2);
    unsigned inside = 0;
    decoding_point = [&] {
        if (inside >= 4) return;
        require(rob.dispatch_id() == begin && !left.task_line().depth(0) &&
                !right.task_line().depth(0), "a partial run escaped");
        ++inside;
    };
    auto parse = [&] { loop.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c); };
    parse();
    decoding_point = {};
    require(inside == 4 && rob.dispatch_id() == begin + 3 && c.capacity_wait() &&
            c.frame_size() == refused.size() && c.receive_credit().used == prefix.size() &&
            c.receive_pinned() && rob.at(begin + 1).has_read_cut() && rob.plain_hold().live(),
            "bounded prefix, exact refusal, credit and read pin");
    floor.set(left.id(), 0);
    loop.capacity_wait_forget(&c);
    parse();
    require(rob.dispatch_id() == begin + 5 && rob.at(begin + 4).argc() == 4 &&
            c.multibulk_pending() && c.receive_credit().used == prefix.size() + refused.size() + special.size(),
            "retry, option and partial suffix");
    auto check = [&](ThreadCtx& dst, std::initializer_list<unsigned> offsets) {
        auto it = offsets.begin();
        dst.drain_tasks_unmasked([&](const Task& task) {
            require(it != offsets.end() && task.client == &c && task.op_id == begin + *it++,
                    "per-owner issue order");
            auto& op = rob.at(task.op_id);
            require(s.worker_of_shard(op.shard) == dst.id(), "point route");
            op.state.store(OpState::Done);
        });
        require(it == offsets.end(), "missing point");
    };
    check(left, {0, 2, 3});
    check(right, {1, 4});
    require(rob.drain([](Op&) {}) == 5, "complete prefix");
    loop.scatter_pool_.plain_hold_retire(s, rob.plain_hold(), rob.flush_id(), true, 0);
    c.release_receive_blocks();
    require(!c.receive_pinned() && !rob.plain_hold().live(), "pin and cut released");
}

static void change_in_pass(Server& s, const std::string& name) {
    Client c(-1);
    c.set_id(42);
    IoLoop loop;
    loop.srv_ = &s;
    loop.self_ = &s.thread(0);
    c.set_ifid_thread(0);
    c.set_wb_slot(loop.self_->assign_wb_slot(&c));
    const auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b");
    const auto args = name == "scatter" ? std::vector<std::string>{"MSET", a, "1", b, "2"}
                                        : std::vector<std::string>{"SET", b, "2"};
    std::string wire = "*" + std::to_string(args.size()) + "\r\n";
    for (auto& v : args) wire += "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
    std::memcpy(c.rbuf(), wire.data(), wire.size());
    c.commit_read(wire.size());
    control_site = name == "scatter" ? "scatter" : "parser";
    change_controls = &s;
    auto parse = [&] { loop.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c); };
    parse();
    require(!change_controls && ack_version, "interleaved writer");
    if (name == "ack")
        require(!premature_ack && s.tracking_config_ready(ack_version), "tracking ACK missed IO");
    require(c.has_input() && !c.rob().in_flight() && !s.atomic_inflight() &&
            !s.atomic_apply_inflight() && s.atomic_read_floor() == UINT64_MAX,
            "stale pass committed or leaked setup");
    for (uint32_t i = 0; i < s.nthreads(); ++i)
        require(!s.thread(i).drain_tasks_unmasked([](const Task&) {}), "no early post");
    parse();
    auto& op = c.rob().at(0);
    require(!c.has_input() && c.rob().in_flight() == 1 &&
            (op.spec->flags & CmdFlags::NotifySelected), "fresh observing handler");
    unsigned posted = 0;
    for (uint32_t i = 0; i < s.nthreads(); ++i)
        posted += s.thread(i).drain_tasks_unmasked([&](const Task& t) {
            require(t.client == &c, "one frame");
        });
    require(posted == (name == "scatter" ? 2u : 1u), "one publication");
    if (name == "scatter") {
        xshard_abandon_unpublished(op.scatter_state(), loop.scatter_pool_, 0);
        op.detach_scatter_state();
    }
    s.climon_tracking_removed();
}

static void writer(Server& s, const std::string& name) {
    auto before = s.dispatch_version();
    if (name == "generation") {
        s.set_script_time_limit(s.script_time_limit(0) + 1);
        require(s.dispatch_version() > before, "script limit missed");
        before = s.dispatch_version();
        s.set_atomic_enabled(false);
        require(s.dispatch_version() > before && !s.atomic_enabled(), "atomic missed");
    } else if (name == "route") {
        s.set_worker_of_shard(0, s.worker_of_shard(0));
        require(s.dispatch_version() > before, "route publication missed");
    } else {
        s.acl_kill_broadcast_started(1);
        require(s.acl_active() && s.dispatch_version() > before, "broadcast did not arm");
        s.set_acl_policy(false, true);
        before = s.dispatch_version();
        s.acl_kill_broadcast_finished();
        require(s.acl_active() && s.dispatch_version() > before, "lost policy on finish");
        s.set_acl_policy(false, false);
        require(!s.acl_active(), "broadcast leaked");
    }
}

// Compare the resumed frame with an independently parsed frame on the same
// IO after a control publication. Capture actual owner appends, not estimates
// from command metadata. No owner has run when the two cuts are compared.
static void feed(IoLoop& loop, Client& c, uint64_t id, const std::vector<std::string>& args) {
    c.set_id(id);
    c.set_ifid_thread(loop.self_->id());
    c.set_wb_slot(loop.self_->assign_wb_slot(&c));
    std::string wire = "*" + std::to_string(args.size()) + "\r\n";
    for (auto& arg : args) wire += "$" + std::to_string(arg.size()) + "\r\n" + arg + "\r\n";
    require(wire.size() <= c.rcap(), "frame fits receive buffer");
    std::memcpy(c.rbuf(), wire.data(), wire.size());
    c.commit_read(wire.size());
}

static void compare_fresh(Server& s, const char* label, const std::function<void()>& change,
                          unsigned wanted_plans = 2) {
    Client parked(-1), fresh(-1);
    IoLoop loop;
    loop.srv_ = &s;
    loop.self_ = &s.thread(0);
    std::vector<std::string> args{"MGET", key_on(s, 0, "a"), key_on(s, 1, "b")};
    // A db0 pair can collapse to one physical shard in db1. Require a
    // real cross-shard cut on BOTH sides before parking the first frame.
    auto remapped = [&](const auto& key) {
        return s.router().shard_of(FlatStore::hash_key(Slice(key.data(), key.size(), 1)));
    };
    if (s.cfg().databases > 1 && remapped(args[1]) == remapped(args[2])) {
        std::printf("initial pair collapses to shard %d in db1\n", remapped(args[1]));
        for (unsigned i = 0; i < s.nshards() && remapped(args[1]) == remapped(args[2]); ++i)
            args[2] = key_on(s, 1, ("other" + std::to_string(i)).c_str());
        require(remapped(args[1]) != remapped(args[2]), "two distinct db1 shards");
    }
    feed(loop, parked, 1, args);
    auto& owner = s.thread(s.worker_of_shard(1));
    const auto room = owner.task_free_slots(0);
    require(room, "refusal lane starts empty");
    for (unsigned i = 0; i < room; ++i)
        require(owner.post_task_quiet(0, Task{nullptr, i, 1, nullptr}, loop.self_->sig()), "fill");
    auto parse = [&](Client& c) { loop.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c); };
    const auto old = s.atomic_snapshot();
    plans = 0;
    parse(parked);
    require(parked.has_parked_head() && parked.has_input() && !parked.rob().in_flight() &&
            plans == 1 && s.atomic_read_floor() == UINT64_MAX, "armed real parked head");
    require(parked.capacity_wait(), "refused head enrolled");
    require(owner.drain_tasks_unmasked([](const Task& task) {
                require(!task.client, "nothing published");
            }) == room, "released refusal lane");
    change();
    const auto committed = s.atomic_commit();
    require(committed > old && s.atomic_snapshot() == committed, "watermark advanced during park");
    feed(loop, fresh, 2, args);
    auto publish = [&](Client& c) {
        if (&c == &parked) {
            require(loop.capacity_wait_retry([&](Client* head) {
                require(head == &c, "only the parked frame may resume");
                parse(*head);
            }) == 1 && !c.capacity_wait(), "ordered retry consumed parked frame");
        } else parse(c);
        auto& op = c.rob().at(0);
        require(c.rpos() == c.rlen() && c.rob().in_flight() == 1, "published both keys");
        require(op.scatter_state() && op.argc() == args.size(), "two-shard scatter");
        require(op.scatter_state()->snapshot == committed, "fresh registered cut after park");
        std::vector<std::pair<uint32_t, int32_t>> routes;
        for (uint32_t t = 0; t < s.nthreads(); ++t)
            s.thread(t).drain_tasks_unmasked([&](const Task& task) {
                require(task.client == &c && task.op_id == 0 &&
                        task.scatter == op.scatter_state(), "same request");
                routes.emplace_back(t, task.shard);
            });
        require(routes.size() == 2, "both physical appends");
        return routes;
    };
    // The comparison keeps both two-key heads live at once.
    s.window_climb().limit = 2 * (args.size() - 1);
    auto resumed = publish(parked);
    require(plans == wanted_plans, "generation change did not revoke old plan");
    require(resumed == publish(fresh) && plans == wanted_plans + 1, "different owner or shard decisions");
    const auto& window = loop.self_->atomic_admission_state();
    require(window.keys == 2 * (args.size() - 1) && window.reads == 2 && !window.active,
            "fresh and resumed reads each took a receipt");
    auto& a = parked.rob().at(0);
    auto& b = fresh.rob().at(0);
    require(a.spec == b.spec && a.db == b.db && a.physical_db == b.physical_db,
            "different handler or namespace");
    for (uint32_t i = 0; i < args.size(); ++i)
        require(a.arg(i).sv() == args[i] && b.arg(i).sv() == args[i] &&
                a.arg(i).ns == b.arg(i).ns, "resumed key differs from fresh parse");
    for (Client* c : {&parked, &fresh}) {
        auto& op = c->rob().at(0);
        xshard_abandon_unpublished(op.scatter_state(), loop.scatter_pool_, 0);
        op.detach_scatter_state();
        loop.self_->release_wb_slot(c->wb_slot());
    }
    require(s.atomic_read_floor() == UINT64_MAX && !s.atomic_inflight() &&
            !window.keys && !window.reads, "final cut and both receipts released");
    std::printf("%s fresh and resumed matched, cut %llu -> %llu\n", label,
                (unsigned long long)old, (unsigned long long)committed);
}

static void controls_differ(Server& s) {
    compare_fresh(s, "tracking on", [&] { s.climon_tracking_added(); });
    compare_fresh(s, "tracking off", [&] { s.climon_tracking_removed(); });
    compare_fresh(s, "atomic", [&] { s.set_atomic_enabled(false); });
    compare_fresh(s, "PAUSE WRITE", [&] { s.climon_set_pause(UINT64_MAX, Server::kPauseWrite); });
    compare_fresh(s, "UNPAUSE", [&] { s.climon_clear_pause(); });
    compare_fresh(s, "bulk limit", [&] { s.set_proto_max_bulk_len(s.cfg().proto_max_bulk_len / 2); });
    compare_fresh(s, "script limit", [&] { s.set_script_time_limit(s.script_time_limit(0) + 1); });
    const auto original = s.worker_of_shard(1);
    compare_fresh(s, "route", [&] { s.set_worker_of_shard(1, s.worker_of_shard(2)); });
    s.set_worker_of_shard(1, original);
    compare_fresh(s, "SWAPDB", [&] { require(s.databases().swap(0, 1), "map swap"); });
}

// Every Admin and ConfigRoute registry entry crosses the same selection
// boundary. Randomize the order reproducibly. Stop at the pre-hook seal so
// commands such as SHUTDOWN never run in this fixture.
static void admin_selection(Server& s) {
    std::vector<const CommandSpec*> rows;
    for (unsigned i = 0; i < command_registry_size(); ++i) {
        const auto* spec = command_registry_at(i);
        if (spec->flags & (CmdFlags::Admin | CmdFlags::ConfigRoute)) rows.push_back(spec);
    }
    std::mt19937 sequence(command_registry_size());
    std::shuffle(rows.begin(), rows.end(), sequence);
    unsigned admin = 0, config = 0;
    for (auto* spec : rows) {
        admin += bool(spec->flags & CmdFlags::Admin);
        config += bool(spec->flags & CmdFlags::ConfigRoute);
        std::vector<std::string> args(spec->min_arity, std::to_string(sequence()));
        args[0] = spec->name;
        IoLoop loop;
        loop.srv_ = &s;
        loop.self_ = &s.thread(0);
        Client interrupted(-1), fresh(-1);
        feed(loop, interrupted, 1, args);
        feed(loop, fresh, 2, args);
        seal_site = "hooks";
        auto visit = [&](Client& c) {
            seal_hits = 0;
            loop.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
            require(c.has_input() && !c.rob().in_flight() && !c.scatter_barrier(),
                    "administrative command escaped pre-hook seal");
        };
        control_site = "parser";
        change_controls = &s;
        visit(interrupted);
        require(!change_controls && !seal_hits && !premature_ack, "stale selection reached hooks");
        for (auto* c : {&interrupted, &fresh}) {
            visit(*c);
            const auto& op = c->rob().at(0);
            require(seal_hits == 1 && op.spec == command_notify_variant(spec) &&
                    op.argc() == args.size(), "missing selection or wrong variant");
            for (unsigned i = 0; i < args.size(); ++i)
                require(op.arg(i).sv() == args[i], "changed child bytes");
            loop.self_->release_wb_slot(c->wb_slot());
        }
        s.climon_tracking_removed();
        seal_site = {};
    }
    require(admin && config, "both flag families enumerated");
    std::printf("randomized %zu registry rows, Admin=%u ConfigRoute=%u\n",
                rows.size(), admin, config);
}

static void registry(Server& s, const std::string& name) {
    auto apply = [&](std::vector<std::string> args, bool invalidates = true) {
        const auto label = args[0] + " " + args[1];
        compare_fresh(s, label.c_str(), [&] {
            const uint64_t before = s.dispatch_version();
            Request r(std::move(args));
            r.op.spec->handler(s.shard(0), r.op);
            auto reply = r.reply();
            if (reply.empty() || reply[0] == '-') std::fprintf(stderr, "%s\n", reply.c_str());
            require(!reply.empty() && reply[0] != '-', "successful registry mutation");
            require((s.dispatch_version() > before) == invalidates, "registry mutation missed");
        }, invalidates ? 2 : 1);
    };
    // A new script makes no earlier decision wrong: that a script is missing is never remembered.
    if (name == "load_script") apply({"SCRIPT", "LOAD", "return 1"}, false);
    else if (name == "flush_script") apply({"SCRIPT", "FLUSH"});
    else {
        const std::string code = "#!lua name=f1\nredis.register_function('f1', function() return 1 end)";
        apply({"FUNCTION", "LOAD", code});
        apply({"FUNCTION", "LOAD", "REPLACE", code});
        Request dump({"FUNCTION", "DUMP"});
        dump.op.spec->handler(s.shard(0), dump.op);
        const auto bytes = dump.reply();
        require(bytes.starts_with("$") && bytes.ends_with("\r\n"), "function dump");
        apply({"FUNCTION", "DELETE", "f1"});
        const auto start = bytes.find("\r\n") + 2;
        apply({"FUNCTION", "RESTORE", bytes.substr(start, bytes.size() - start - 2), "FLUSH"});
        apply({"FUNCTION", "FLUSH"});
    }
}

static void swap_readers(Server& s) {
    // A writer may lap every storage slot while the oldest IO is stopped.
    // An IO entering after the swap must see the new tuple immediately.
    std::atomic<bool> start{}, finish{};
    std::thread reader([&] {
        Server::DispatchPass pass(s, 0);
        const auto initial = pass.controls();
        require(pass.current() && !initial.armed, "initial pass");
        start.store(true, std::memory_order_release);
        while (!finish.load(std::memory_order_acquire)) {
            require(pass.controls().live.version == initial.live.version &&
                    !pass.controls().armed && !pass.controls().pause_end &&
                    pass.controls().security == initial.security &&
                    pass.controls().script_limit == initial.script_limit, "reused live descriptor");
            std::this_thread::yield();
        }
        require(!pass.current(), "old pass accepted after swap");
    });
    while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
    for (uint32_t i = 0; i < kMaxThreads + 2; ++i) {
        s.climon_tracking_added();
        s.set_script_time_limit(i);
        {
            Server::DispatchPass after(s, 1);
            require(after.current() && after.controls().live.version == s.dispatch_version() &&
                    after.controls().live.tracking_armed && after.controls().script_limit == i &&
                    after.controls().armed == Server::kClimonTracking &&
                    !s.dispatch_drained(s.dispatch_version()), "new pass or premature grace");
        }
        s.climon_tracking_removed();
    }
    finish.store(true, std::memory_order_release);
    reader.join();
    require(s.dispatch_drained(s.dispatch_version()), "reader grace completed");
}

static void seal(Server& s, std::string_view site) {
    Client c(-1);
    c.set_id(91);
    IoLoop loop;
    loop.srv_ = &s;
    loop.self_ = &s.thread(0);
    c.set_ifid_thread(0);
    c.set_wb_slot(loop.self_->assign_wb_slot(&c));
    const auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b");
    const bool busy = site == "busy_commit";
    const auto args = site == "scatter_commit" ? std::vector<std::string>{"MSET", a, "1", b, "2"}
                    : site == "registration" ? std::vector<std::string>{"BLPOP", a, b, "0"}
                    : site == "exec_commit" ? std::vector<std::string>{"EXEC"}
                                               : std::vector<std::string>{"SET", b, "2"};
    if (site == "exec_commit") {
        require(multi_io(s, c, {"MULTI"}) == "+OK\r\n" &&
                multi_io(s, c, {"SET", a, "1"}) == "+QUEUED\r\n", "queue");
        // The setup helper consumes no public slots. Hand off its queue
        // at this parser's next real ROB id, with no missing frame.
        c.multi_session()->next_queue_op_id = c.rob().dispatch_id();
    }
    std::string wire = "*" + std::to_string(args.size()) + "\r\n";
    for (auto& v : args) wire += "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
    std::memcpy(c.rbuf(), wire.data(), wire.size());
    c.commit_read(wire.size());
    loop.script_busy_active_ = busy;
    seal_site = site;
    loop.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
    require(seal_hits && c.has_input() && !c.rob().in_flight() && !s.atomic_inflight() &&
            !s.atomic_apply_inflight() && !c.scatter_barrier() &&
            s.atomic_read_floor() == UINT64_MAX, "sealed admission or unarmed schedule");
    for (uint32_t i = 0; i < s.nthreads(); ++i)
        require(!s.thread(i).drain_tasks_unmasked([](const Task&) {}), "sealed post");
    seal_site = {};
    loop.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
    require(!c.has_input() && c.rob().in_flight() == 1, "one commit after seal");
    auto& op = c.rob().at(0);
    for (uint32_t i = 0; i < s.nthreads(); ++i)
        s.thread(i).drain_tasks_unmasked([&](const Task& t) { require(t.client == &c, "post"); });
    if (site == "scatter_commit") {
        xshard_abandon_unpublished(op.scatter_state(), loop.scatter_pool_, 0);
        op.detach_scatter_state();
    } else if (site == "exec_commit") {
        auto* state = static_cast<MultiExecState*>(op.multi_state());
        clear_unpublished_multi_record_refs(*state);
        op.detach_scatter_state();
        destroy_multi_state(state);
    } else if (site == "registration") {
        auto* state = op.blocking_state();
        state->active_tasks.store(0);
        blocking_destroy_unpublished(state);
        op.detach_blocking_state();
    } else if (busy) {
        require(std::string_view(op.reply.data(), op.reply.size()).starts_with("-BUSY"), "BUSY reply");
    }
}

// Arm notifications only after a real owner registration. Use a producer
// without an active NotifyExecutionScope, as in a deferred owner cycle.
static void pop_events(Server& s) {
    Client c(-1);
    c.set_id(111);
    c.set_ifid_thread(0);
    c.set_wb_slot(0);
    Ring ring;
    const auto key = key_on(s, 1, "wake");
    Op& op = *c.rob().acquire();
    for (auto arg : {Slice("BLPOP"), slice(key), Slice("0")})
        require(op.push_arg(arg), "BLPOP argv");
    op.spec = command_lookup(op.arg(0));
    require(!s.save_schedule_armed() && !s.climon_armed() &&
            !(op.spec->flags & CmdFlags::NotifySelected), "clean before BLPOP");
    BlockingDispatch d;
    require(blocking_prepare(s, c, op, 0, d) == BlockingPrepare::Ready &&
            d.nshards == 1 && !d.state->deadline_ms, "untimed direct pop");
    auto& shard = s.shard(1);
    auto& owner = s.thread(s.worker_of_shard(1));
    c.set_blocked(true);
    c.barrier_acquire(BarrierOwner::Blocking);
    op.attach_blocking_state(d.state);
    op.state.store(OpState::Issued);
    c.rob().publish();
    blocking_start(d.state, 1);
    blocking_bind_executor(&s, &owner, &ring);
    auto execute = [&](const Task& t) {
        require(blocking_execute_iofused(s, owner, ring, t, shard, op), "owner turn");
    };
    execute(Task{&c, 0, 1, reinterpret_cast<ScatterState*>(d.state)});
    require(owner.drain_tasks_unmasked(execute) == 1 && shard.has_blocking_waiters() &&
            d.state->phase == BlockingPhase::Parked && !shard.notify_carrier(), "park witnessed");
    s.pubsub_active_channel_added();
    notify_subscription("__key*", true, true);
    s.set_notify_events(NOTIFY_LIST | NOTIFY_GENERIC | NOTIFY_KEYEVENT);
    s.climon_tracking_added();
    auto snapshot = s.live_config_snapshot(owner.id());
    require(snapshot.tracking_armed && !snapshot.save_armed, "observer armed after park");
    shard.set_notify_mask(snapshot.notify_events | NOTIFY_TRACKING);
    Request push({"RPUSH", key, "only"});
    push.op.hash = FlatStore::hash_key(push.op.arg(1));
    push.op.shard = 1;
    push.op.spec->handler(shard, push.op);
    blocking_bind_executor(nullptr, nullptr, nullptr);
    require(push.reply() == ":1\r\n" && !push.op.has_notify_state() &&
            op.state.load() == OpState::Done && !shard.has_blocking_waiters(), "direct pop completed");
    auto* batch = notify_take_batch(op);
    require(batch && batch->tracking_stamp && batch->total == 2,
            "tracking stamp and both events");
    for (unsigned i = 0; i < 2; ++i) {
        const auto& record = batch->at(i);
        require(record.event == (i ? NotifyEventId::Del : NotifyEventId::Lpop) &&
                record.key.sv() == key && (record.routes & NOTIFY_TRACKING) &&
                (record.routes & NOTIFY_KEYEVENT), "ordered wake event and invalidation");
    }
    notify_discard_batch(batch);
    blocking_retire(s, c, op, s.thread(0));
    s.pubsub_active_channel_removed();
    shard.set_notify_mask(0);
    s.climon_tracking_removed();
    require(!c.blocked() && !c.scatter_barrier() && local(s, {"LLEN", key}) == ":0\r\n",
            "pop consumed one value and released the barrier");
    std::puts("BLPOP parked clean, armed tracking, observed lpop and del");
}

static void namespaces(Server& s) {
    unsigned above_gap = 0;
    for (uint32_t i = 0; i < command_registry_size(); ++i) {
        const auto* clean = command_registry_at(i);
        above_gap += clean->id > kReservedCommandId;
        for (bool tls : {false, true}) {
            const auto* base = tls ? command_tls_variant(clean) : clean;
            const auto* observed = command_notify_variant(clean);
            if (tls) observed = command_tls_variant(observed);
            for (const auto* queued : {base, observed})
                require(multi_child_spec(queued, false, tls) == base &&
                        multi_child_spec(queued, true, tls) == observed,
                        "EXEC selected a different command or variant");
        }
    }
    require(above_gap, "sparse id range exercised");
    std::printf("checked %u registry rows, %u beyond reserved ordinal\n",
                command_registry_size(), above_gap);
    Client c(-1);
    const auto key = key_on(s, 0, "map");
    require(multi_io(s, c, {"MULTI"}) == "+OK\r\n" &&
            multi_io(s, c, {"GET", key}) == "+QUEUED\r\n" &&
            multi_io(s, c, {"SELECT", "1"}) == "+QUEUED\r\n" &&
            multi_io(s, c, {"GET", key}) == "+QUEUED\r\n", "logical DB queue");
    const auto before = DispatchEpoch::capture(s, c, 0);
    require(s.databases().swap(0, 1), "swap before EXEC");
    const auto after = DispatchEpoch::capture(s, c, 0);
    require(after.map > before.map && after.controls > before.controls, "map version published");
    Request r({"EXEC"});
    MultiExecState* state = nullptr;
    require(multi_handle_io(s, c, r.op, 0, state) == MultiIoAction::Dispatch && state &&
            state->commands.size() == 3, "prepare remapped EXEC");
    for (auto i : {0, 2}) {
        const auto& child = *state->commands[i];
        std::printf("GET %d logical=%u physical=%u ns=%u\n",
                    i, child.op->db, child.op->physical_db, child.op->arg(1).ns);
        require(child.key_args.size() == 1 && child.key_args.front() == 1 &&
                child.op->arg(1).sv() == key && child.op->arg(1).ns == unsigned(i == 0),
                "EXEC logical database translated with new map");
    }
    std::puts("SWAPDB before EXEC, physical namespaces 1 then 0");
}

// A GET that meets a seal must not enter the local lane, set a pending
// ROB bit or fall back to an owner. Lift it and drain one real local read.
static void local_seal(Server& s) {
    Client c(-1);
    IoLoop loop;
    ExLoop ex;
    loop.srv_ = ex.srv_ = &s;
    loop.self_ = ex.self_ = &s.thread(0);
    ex.read_local_.impl = std::make_unique<ReadLocalExImpl>();
    auto& lane = ex.read_local_impl();
    const auto slots = ex.self_->task_capacity(ex.self_->id());
    lane.lane_mask = slots - 1;
    lane.lane_admit_cap = slots;
    lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(slots);
    lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(slots);
    require(lane.deferred.init(&s, ex.self_), "local deferred queue");
    // Mirror fused activation and D-W5 tenure entry before the first capture.
    ex.self_->bind_read_local_retire_sink(*lane.deferred.sink());
    for (auto* sh : ex.self_->shards()) sh->store().configure_read_local(true, *lane.deferred.sink());
    ex.self_->publish_read_local_quiescent(s.read_local_epoch());
    ex.self_->set_read_local_lane_active(true);
    s.bind_owner_notify_pending(0, &ex.notify_keyless_pending_);
    ex.refresh_live_config();
    ex.bind_fused_completion(nullptr, [](void*, Client*) {});
    loop.fused_executor_ = &ex;
    loop.refresh_notify_config();
    ex.note_rl_drain_turn();
    feed(loop, c, 1, {"GET", key_on(s, ex.self_->shards().front()->id(), "local")});
    c.rob().set_read_local_arm_stats(loop.self_->read_local_arm_stats_or_null());
    seal_site = "local_read";
    loop.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
    require(seal_hits == 1 && c.has_input() && !c.rob().in_flight() && !lane.lane_count &&
            !c.rob().has_pending_read_local(), "sealed local exposure");
    seal_site = {};
    loop.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
    require(c.rpos() == c.rlen() && c.rob().in_flight() == 1 && lane.lane_count == 1 &&
            c.rob().has_pending_read_local(), "local admission after seal");
    require(ex.drain_local_reads_bounded(1) == 1 && !lane.lane_count &&
            !c.rob().has_pending_read_local() && c.rob().at(0).state.load() == OpState::Done,
            "one local completion");
    for (uint32_t t = 0; t < s.nthreads(); ++t)
        require(!s.thread(t).drain_tasks_unmasked([](const Task&) {}), "no owner fallback");
    ex.self_->require_read_local_quiescent();
    ex.self_->set_read_local_lane_active(false);
    ex.self_->publish_read_local_parked(s.read_local_epoch());
    lane.deferred.drain_shutdown();
    for (auto* sh : ex.self_->shards()) sh->store().configure_read_local(false, {});
}
