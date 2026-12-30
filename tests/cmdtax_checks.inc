// Included inside CoreConcurrencyTest; bounded production calls, no worker or listener.
static void cmdtax_counter() {
    const uint64_t before = slowlog_batches_timed();
    std::vector<std::thread> workers;
    for (uint32_t tid = 0; tid < 4; ++tid)
        workers.emplace_back([tid] {
            for (uint32_t n = 0; n <= tid; ++n) slowlog_note_batch_timed(tid);
        });
    for (auto& worker : workers) worker.join();
    require(slowlog_batches_timed() == before + 10, "cmdtax all worker counts summed");
    Fixture<true> f(false);
    command_bind_server(&f.server);
    Op info;
    info.push_arg(Slice("INFO"));
    info.push_arg(Slice("stats"));
    command_lookup(Slice("INFO"))->handler(f.server.shard(0), info);
    const std::string reply(info.reply.data(), info.reply.size());
    require(reply.find("slowlog_batches_timed:" + std::to_string(before + 10) + "\r\n") !=
            std::string::npos, "cmdtax INFO sums worker counts");
    command_bind_server(nullptr);
}

template <bool Fused>
static void cmdtax_limits() {
    Fixture<Fused> f(false);
    Client client(-1);
    f.client(client);
    Ring ring;  // unopened; prepare never submits
    LoopSignals signals;
    uint32_t now = 100;
    unsigned checks = 0;
    struct Context { IoLoop* io; unsigned* checks; } context{&f.io, &checks};
    f.io.cached_now_s_ = now;
    f.io.wb_.bind(&ring, nullptr, [](void*, int32_t, const char*) { std::abort(); },
        nullptr, [](void*, Client&, Op&) { std::abort(); },
        f.server.client_obuf_armed_ptr(), &context, [](void* ptr, Client& c) {
            auto& ctx = *static_cast<Context*>(ptr);
            ++*ctx.checks;
            return ctx.io->client_obuf_check(&c, true);
        }, &now, &signals);
    client.append_oob("12345678", 8);
    bool allowed;
    f.io.wb_.prepare(client, allowed);
    f.io.wb_.prepare(client, allowed);
    require(checks == 0 && client.obuf_bytes() == 0 &&
            f.io.wb_.stats().limit_bypasses == 2, "cmdtax unlimited normal bypasses tracking and callback");
    f.io.wb_.prepare_suppressing(client, allowed, false);
    require(checks == 0 && client.obuf_bytes() == 0 &&
            f.io.wb_.stats().limit_bypasses == 3, "cmdtax suppressed unlimited normal bypasses callback");
    client.set_subscriber_mode(true);
    f.io.wb_.prepare(client, allowed);
    require(checks == 1 && client.obuf_bytes() == 8, "cmdtax subscriber checked and tracked");
    client.set_subscriber_mode(false);
    f.io.wb_.prepare(client, allowed);
    require(client.obuf_bytes() == 0, "cmdtax leaving subscriber stops tracking");
    // Keep a real unfinished ROB head so close_client must defer reclamation of this stack client.
    prepare(client, {Slice("GET"), Slice("pending")}, f.server);
    client.rob().publish();
    ClientOutputBufferLimits limits;
    limits.normal.hard_bytes = 4;
    const std::string rest(output_limit::kUncounted, 'x');  // the first 16 KB are free, as in Redis
    client.append_oob(rest.data(), rest.size());
    f.server.set_client_output_buffer_limits(limits);
    f.io.wb_.prepare(client, allowed);
    require(checks == 2 && !allowed && client.closing(), "cmdtax live normal limit refreshed and closes");
}

template <bool Fused>
static void cmdtax_slowlog() {
    Fixture<Fused> f(false);
    Client client(-1);
    f.client(client);
    auto& loop = f.loops[f.source];
    const std::string key = f.key(f.sid());
    Config config;
    config.slowlog_log_slower_than = 0;
    slowlog_configure(config);
    loop.slowlog_arm_ = SlowlogArm{0, 0};
    const uint64_t entries = slowlog_entries_recorded(), escalations = slowlog_escalations();
    auto batch = [&](uint32_t count) {
        Task tasks[2];
        for (uint32_t i = 0; i < count; ++i) {
            prepare(client, {Slice("SET"), slice(key), Slice("value")}, f.server);
            tasks[i] = Task{&client, client.rob().dispatch_id(), -1, nullptr};
            client.rob().publish();
        }
        Server::ClientWorkScope work(f.server, f.source);
        ExLoop::template exec_batch_timed<false>(&loop, tasks, count);
        require(client.rob().drain([](Op&) {}) == count, "cmdtax timed batch completed");
    };
    batch(1);
    require(slowlog_entries_recorded() == entries + 1, "cmdtax slow singleton recorded");
    batch(2);
    require(slowlog_entries_recorded() == entries + 1 && slowlog_escalations() == escalations + 1 &&
            loop.slowlog_state_.escalate_batches == kSlowlogEscalateBatches,
            "cmdtax slow multi batch escalates without retrospective entries");
    batch(2);
    require(slowlog_entries_recorded() == entries + 3 &&
            loop.slowlog_state_.escalate_batches == kSlowlogEscalateBatches - 1,
            "cmdtax escalated recurrence records exact entries");
}

static void cmdtax_local_off() {
    Fixture<true> f(false);
    Client client(-1);
    f.client(client);
    f.io.client_query_buffer_limit_ = 1024 * 1024;
    f.io.proto_max_bulk_len_ = 512ull * 1024 * 1024;
    // With two keys EXISTS takes the ordinary parser; with one it goes in a run of plain commands.
    const std::string wire = "*3\r\n$6\r\nEXISTS\r\n$3\r\nkey\r\n$3\r\nkey\r\n";
    std::memcpy(client.rbuf(), wire.data(), wire.size());
    client.commit_read(wire.size());
    require(f.io.template parse_and_dispatch<false, kGenthreadIfidBatchOps>(&client) ==
            IoLoop::DispatchResult::Progress, "cmdtax fused parser progresses with local reads off");
    require(f.io.read_local_plan_constructions_ == 0, "cmdtax local off constructs no plan");
}

template <bool Fused>
static void cmdtax_soft_limit() {
    Fixture<Fused> f(false);
    Client client(-1);
    f.client(client);
    client.set_subscriber_mode(true);
    prepare(client, {Slice("GET"), Slice("pending")}, f.server);
    client.rob().publish();
    // Pending WB frames count even before they become Client buffers. The first 16 KB are free.
    const std::string pending(output_limit::kUncounted + 8, 'x');
    f.io.wb_.defer_oob(client, pending.data(), pending.size());
    ClientOutputBufferLimits limits;
    limits.pubsub = ClientBufferLimit{0, 8, 2};
    f.server.set_client_output_buffer_limits(limits);
    f.io.cached_now_s_ = 100;
    require(!f.io.client_obuf_check(&client, false) && client.obuf_soft_since_s() == 100,
            "cmdtax subscriber deferred bytes start soft clock");
    f.io.cached_now_s_ = 102;
    require(!f.io.client_obuf_check(&client, false), "cmdtax soft limit strict seconds boundary");
    f.io.cached_now_s_ = 103;
    require(f.io.client_obuf_check(&client, false) && client.closing(),
            "cmdtax subscriber soft limit closes after boundary");
}

static void cmdtax_names() {
    Op op;
    require(op.cmd_name().n == 0, "cmdtax empty command name");
    require(op.push_arg(Slice("gEt")), "cmdtax append command name");
    require(op.cmd_name().eq_icase("get"), "cmdtax inline command name");
    for (unsigned i = 0; i < 32; ++i)
        require(op.push_arg(Slice("argument")), "cmdtax grow heap arguments");
    require(op.cmd_name().eq_icase("get"), "cmdtax heap command name");
}

// EXEC retirement may run a connection-local CONFIG handler. Model that cold hook, keeping
// the normal server setter/check/close path and real WB retirement around it.
template <bool Fused>
static void cmdtax_retire_limit() {
    Fixture<Fused> f(false);
    Client client(-1);
    f.client(client);
    Ring ring;
    LoopSignals signals;
    uint32_t now = 100;
    struct Context { Fixture<Fused>* f; } context{&f};
    f.io.wb_.bind(&ring, nullptr, [](void*, int32_t, const char*) { std::abort(); },
        &context, [](void* ptr, Client&, Op& op) {
            auto& f = *static_cast<Context*>(ptr)->f;
            ClientOutputBufferLimits limits;
            limits.normal.hard_bytes = 4;
            f.server.set_client_output_buffer_limits(limits);
            op.detach_notify_state();
        }, f.server.client_obuf_armed_ptr(), &context, [](void* ptr, Client& c) {
            return static_cast<Context*>(ptr)->f->io.client_obuf_check(&c, true);
        }, &now, &signals);
    Op& done = prepare(client, {Slice("GET"), Slice("done")}, f.server);
    done.attach_notify_state(reinterpret_cast<void*>(1));
    const std::string reply(output_limit::kUncounted + 8, 'x');  // the first 16 KB are free
    done.sink().append(reply.data(), reply.size());
    done.state.store(OpState::Done, std::memory_order_release);
    client.rob().publish();
    prepare(client, {Slice("GET"), Slice("unfinished")}, f.server);
    client.rob().publish();  // quiescence fence retains our stack Client on close
    bool allowed;
    f.io.wb_.prepare(client, allowed);
    require(!allowed && client.closing(), "cmdtax retirement limit refresh closes before send");
}

inline static Server* cmdtax_scope_server = nullptr;
inline static uint32_t cmdtax_scope_tid = 0;
static void cmdtax_scope_done(Client*) {
    require(cmdtax_scope_server->client_work_epoch(cmdtax_scope_tid) & 1,
            "cmdtax R7 timed batch owns client scope");
}
static void cmdtax_r7_scope() {
    Fixture<true> f(false);
    Client client(-1);
    f.client(client);
    auto& loop = f.loops[f.source];
    Config config;
    config.slowlog_log_slower_than = 0;
    slowlog_configure(config);
    loop.slowlog_arm_ = SlowlogArm{0, 0};
    loop.slowlog_armed_ = true;
    const std::string key = f.key(f.sid());
    Task tasks[2];
    for (unsigned i = 0; i < 2; ++i) {
        prepare(client, {Slice("SET"), slice(key), Slice("value")}, f.server);
        tasks[i] = Task{&client, client.rob().dispatch_id(), -1, nullptr};
        client.rob().publish();
    }
    loop.slowlog_state_.escalate_batches = 1;
    cmdtax_scope_server = &f.server;
    cmdtax_scope_tid = f.source;
    FusedExLoop::test_after_done_ = cmdtax_scope_done;
    const uint64_t before = f.server.client_work_epoch(f.source);
    require(!(before & 1), "cmdtax fixture begins outside scope");
    // One continuous batch epoch must span both per-operation timing/capture scopes. The service of
    // held reads runs outside of a pass, so its entry takes the scope.
    loop.learn_exec_batch_prefetched<false>(tasks, 2);
    FusedExLoop::test_after_done_ = nullptr;
    loop.slowlog_armed_ = false;
    require(f.server.client_work_epoch(f.source) == before + 2,
            "cmdtax R7 timed batch owns client scope");
    require(client.rob().drain([](Op&) {}) == 2, "cmdtax R7 scope batch retires");
}
