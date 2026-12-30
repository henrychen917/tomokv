static std::string wave14_command(Fixture<true>& f, Client& client,
                                  std::initializer_list<Slice> args) {
    Op* op = client.rob().acquire<false>();
    require(op, "wave14 ROB acquisition");
    for (auto arg : args) require(op->push_arg(arg), "wave14 command arg");
    op->spec = command_lookup(op->arg(0));
    require(op->spec, "wave14 command registered");
    op->db = client.session().db_index;
    op->state.store(OpState::Issued, std::memory_order_release);
    MultiExecState* state = nullptr;
    const auto action = multi_handle_io(f.server, client, *op, client.ifid_thread(), state);
    require(action == MultiIoAction::Dispatch || action == MultiIoAction::LocalDone,
            "wave14 transaction command handled");
    const auto id = client.rob().dispatch_id();
    if (state) {
        op->attach_multi_state(state);
        client.atomic_group_started();
        multi_dispatch_started(client, state);
    } else
        op->state.store(OpState::Done, std::memory_order_release);
    client.rob().publish();
    if (state)
        for (unsigned n = 0, count = multi_dispatch_count(state); n < count; ++n) {
            const int32_t sid = multi_dispatch_shard(state, n);
            require(f.loops[f.server.worker_of_shard(sid)].execute(
                        multi_make_task(&client, id, sid, state)),
                    "wave14 owner accepted fragment");
        }
    drain_owner_sessions(f);
    std::string reply;
    require(client.rob().drain([&](Op& done) {
        if (state) multi_retire(client, done, f.io.multi_deferred_);
        reply.assign(done.reply.data(), done.reply.size());
    }) == 1,
            "wave14 exactly one reply retired");
    drain_owner_sessions(f);
    require(client.rob().quiesced(), "wave14 ROB empty after reply");
    f.server.thread(client.ifid_thread()).ready().clear(client.wb_slot());
    return reply;
}

// Stop the real owner fragments between placement and the execution barrier.
static void wave14_placed_exec(unsigned databases, unsigned atomic) {
    Fixture<true> f(false, 8, 16, databases, 0, false, -1, atomic);
    f.io.fused_executor_ = &f.loops[f.io_id];
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "wave14 default ACL");
    Client client(-1);
    f.client(client);
    f.io.self_->add_client(&client);
    f.server.client_accepted();
    const auto left = f.key(f.sid());
    const auto right = f.key(f.server.thread(f.destination).shards().front()->id());
    require(wave14_command(f, client, {Slice("MULTI")}) == "+OK\r\n", "wave14 MULTI");
    require(wave14_command(f, client, {Slice("INCR"), slice(left)}) == "+QUEUED\r\n",
            "wave14 first child");
    require(wave14_command(f, client, {Slice("INCR"), slice(right)}) == "+QUEUED\r\n",
            "wave14 second child");
    const auto id = client.rob().dispatch_id();
    Op* op = client.rob().acquire<false>();
    require(op, "wave14 EXEC slot");
    require(op->push_arg(Slice("EXEC")), "wave14 EXEC argv");
    op->spec = command_lookup(op->arg(0));
    op->state.store(OpState::Issued);
    MultiExecState* state = nullptr;
    require(
        multi_handle_io(f.server, client, *op, f.io_id, state) == MultiIoAction::Dispatch && state,
        "wave14 EXEC prepared");
    op->attach_multi_state(state);
    client.atomic_group_started();
    multi_dispatch_started(client, state);
    client.rob().publish();
    require(multi_dispatch_count(state) == 2, "wave14 publication names both shards");
    const auto lead = multi_dispatch_shard(state, 0);
    const auto other = multi_dispatch_shard(state, 1);
    require(f.server.worker_of_shard(lead) != f.server.worker_of_shard(other),
            "wave14 two physical owners");
    const auto executed = f.server.txn_counter(TxnCounter::Executed);
    for (const auto sid : {other, lead})
        require(f.loops[f.server.worker_of_shard(sid)].execute(
                    multi_make_task(&client, id, sid, state)),
                "wave14 real owner arrival/placement");
    auto& shard = f.server.shard(lead);
    const auto& key = lead == f.sid() ? left : right;
    require(shard.has_watches() && !shard.watch_group_write_ready(slice(key)) &&
                shard.watch_write_ready(slice(key)),
            "wave14 live placed claim, still unstarted (D-F3)");
    require(f.server.txn_counter(TxnCounter::Executed) == executed && !client.rob().quiesced() &&
                f.server.atomic_work_active(),
            "wave14 EXEC has not crossed its execution barrier");
    for (auto sid : {lead, other})
        require(!f.loops[f.server.worker_of_shard(sid)].owner_quiesced(),
                "wave14 active unit holds both owners");
    drain_owner_sessions(f);
    std::string reply;
    require(client.rob().drain([&](Op& done) {
        multi_retire(client, done, f.io.multi_deferred_);
        reply.assign(done.reply.data(), done.reply.size());
    }) == 1 && reply == "*2\r\n:1\r\n:1\r\n",
            "wave14 same EXEC completes once after placement");
    drain_owner_sessions(f);
    require(!f.server.atomic_work_active() && client.rob().quiesced(),
            "wave14 all admission and records retire");
    f.io.self_->remove_client(&client);
    f.io.self_->release_wb_slot(client.wb_slot());
    f.server.client_released();
    acl_shutdown();
    command_bind_server(nullptr);
    std::printf("ARMED wave14 placed-unstarted EXEC db%u atomic%u: ROB and owner drain hold\n",
                databases, atomic);
}
