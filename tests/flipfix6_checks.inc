// Real session preparation, owner fragments, retirement and FLIP control paths.
// No sockets or DEBUG hook: S2 is the actual state before dispatch publication.
static void flipfix6_owner_drain(Fixture<false>& f) {
    for (unsigned pass = 0; pass < 1000; ++pass) {
        bool pending = false;
        for (auto tid : f.server.placement().ex_threads()) {
            f.loops[tid].service_multi_retries();
            f.loops[tid].atomic_cleanup_cycle(256);
            pending |= !f.loops[tid].multi_retries_.empty();
        }
        multi_owner_reap_entry(f.io);
        if (!pending && f.io.multi_deferred_.empty()) return;
    }
    require(false, "flipfix6 owner work did not drain");
}

static std::string flipfix6_command(Fixture<false>& f, Client& client,
                                    std::initializer_list<Slice> args) {
    Op* op = client.rob().acquire<false>();
    require(op, "flipfix6 ROB acquisition");
    for (auto arg : args) require(op->push_arg(arg), "flipfix6 command arg");
    op->spec = command_lookup(op->arg(0));
    require(op->spec, "flipfix6 command registered");
    op->db = client.session().db_index;
    op->state.store(OpState::Issued, std::memory_order_release);
    MultiExecState* state = nullptr;
    const auto action = multi_handle_io(f.server, client, *op, client.ifid_thread(), state);
    require(action == MultiIoAction::Dispatch || action == MultiIoAction::LocalDone,
            "flipfix6 transaction command handled");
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
                    "flipfix6 owner accepted fragment");
        }
    flipfix6_owner_drain(f);
    std::string reply;
    require(client.rob().drain([&](Op& done) {
        if (state) multi_retire(client, done, f.io.multi_deferred_);
        reply.assign(done.reply.data(), done.reply.size());
    }) == 1,
            "flipfix6 exactly one reply retired");
    flipfix6_owner_drain(f);
    require(client.rob().quiesced(), "flipfix6 ROB empty after reply");
    f.server.thread(client.ifid_thread()).ready().clear(client.wb_slot());
    return reply;
}

// snapstall12 (80794837c9): an EXEC's snapshot apply window opens at PUBLICATION, no longer at
// admission. The admission credit (atomic_inflight) is taken at admission and ends at reply
// retirement; the apply window (atomic_apply_inflight) covers published owner work only. Name both
// observed counts before failing.
static void flipfix6_credits(Fixture<false>& f, uint64_t admission, uint64_t apply,
                             const char* what) {
    const uint64_t got_admission = f.server.atomic_inflight();
    const uint64_t got_apply = f.server.atomic_apply_inflight();
    if (got_admission == admission && got_apply == apply) return;
    std::fprintf(stderr, "flipfix6 credits: admission=%llu (want %llu) apply=%llu (want %llu)\n",
                 static_cast<unsigned long long>(got_admission),
                 static_cast<unsigned long long>(admission),
                 static_cast<unsigned long long>(got_apply),
                 static_cast<unsigned long long>(apply));
    require(false, what);
}

// Resume a prepared S2 state through the production IO multi hook (flipfix6_command imitates
// publication and so cannot see the window). multi_dispatch_entry finds session->pending and
// publishes it with multi_dispatch_attempt, which opens the state's apply window right before its
// first owner task becomes visible. Owners then run in production order (ex_loop.h); the IO retires
// the reply with multi_retire_entry and, as its serve pass does at quiescence, releases the EXEC
// barrier that multi_dispatch_entry armed.
static std::string flipfix6_publish(Fixture<false>& f, Client& client, MultiExecState* pending,
                                    std::initializer_list<Slice> args, uint64_t admission) {
    Op* op = client.rob().acquire<false>();
    require(op, "S2 resume ROB acquisition");
    for (auto arg : args) require(op->push_arg(arg), "S2 resume arg");
    op->spec = command_lookup(op->arg(0));
    require(op->spec, "S2 resume command registered");
    op->db = client.session().db_index;
    op->state.store(OpState::Issued, std::memory_order_release);
    const auto id = client.rob().dispatch_id();
    require(multi_dispatch_entry(f.io, client, *op, 0) && !client.atomic_backpressure() &&
                client.rob().dispatch_id() == id + 1 && op->multi_state() == pending &&
                !client.flip_session_pending(),
            "S2 resume publishes the same prepared state");
    flipfix6_credits(f, admission, 1, "S2 publication opens one apply window");
    for (unsigned pass = 0;
         pass < 1000 && op->state.load(std::memory_order_acquire) != OpState::Done; ++pass) {
        for (auto tid : f.server.placement().ex_threads()) {
            auto& loop = f.loops[tid];
            loop.service_multi_retries();
            loop.service_atomic_deferred();
            loop.service_xshard_retries();
            if (loop.xshard_retries_.empty()) loop.service_ordered_deferred();
            if (loop.xshard_retries_.empty() && loop.ordered_deferred_.empty())
                loop.drain_tasks(true);
            loop.flush_xshard_commits();
        }
        multi_owner_pass_entry(f.io);
    }
    require(op->state.load(std::memory_order_acquire) == OpState::Done,
            "S2 resumed owner work completes");
    std::string reply;
    require(client.rob().drain([&](Op& done) {
        multi_retire_entry(f.io, client, done);
        reply.assign(done.reply.data(), done.reply.size());
    }) == 1,
            "S2 resume retires exactly one reply");
    flipfix6_owner_drain(f);
    require(client.rob().quiesced(), "S2 resume ROB empty after reply");
    client.barrier_release_quiesced();
    client.set_in_active(false);
    f.io.active_.erase(&client);
    f.server.thread(client.ifid_thread()).ready().clear(client.wb_slot());
    return reply;
}

static void flipfix6_pins(Client& client, unsigned aliases) {
    require(client.flip_migration_protocol_idle(), "FLIP accepts exactly the session pins");
    require(!client.migration_protocol_idle(), "LB still declines an allocated session");
    require(client.safe_to_release() == (aliases == 0), "destruction still needs zero pins");
    client.watch_ref();
    require(!client.flip_migration_protocol_idle(), "FLIP rejects an excess transient pin");
    client.watch_unref();
    // State-only fixture: no registry reader runs while its pins are checked.
    for (unsigned n = 0; n < aliases; ++n) client.watch_unref();
    require(client.safe_to_release(), "physical alias count is exact, not just nonzero");
    if (aliases) require(!client.flip_migration_protocol_idle(), "FLIP rejects missing pins");
    for (unsigned n = 0; n < aliases; ++n) client.watch_ref();
    require(client.flip_migration_protocol_idle(), "exact alias count restored");
}

static void flipfix6_watch(unsigned databases) {
    Fixture f(false, 8, 16, databases);
    command_bind_server(&f.server);
    std::string acl_error;
    require(acl_initialize(f.server, f.server.cfg(), acl_error), "flipfix6 default ACL");
    Client client(-1);
    f.client(client);
    const auto key = f.key(f.sid());
    auto call = [&](std::initializer_list<Slice> args) {
        return flipfix6_command(f, client, args);
    };
    auto watch = [&] {
        require(call({Slice("WATCH"), slice(key)}) == "+OK\r\n", "WATCH completed");
        flipfix6_pins(client, databases);
        require(call({Slice("WATCH"), slice(key), slice(key)}) == "+OK\r\n", "repeated WATCH");
        flipfix6_pins(client, databases);
    };
    watch();
    require(call({Slice("UNWATCH")}) == "+OK\r\n", "UNWATCH completed");
    flipfix6_pins(client, 0);
    watch();
    require(call({Slice("MULTI")}) == "+OK\r\n", "MULTI completed");
    require(call({Slice("DISCARD")}) == "+OK\r\n", "DISCARD completed");
    flipfix6_pins(client, 0);
    for (const unsigned outcome : {0u, 1u, 2u, 3u, 4u}) {
        watch();
        // Same stable Client now belongs to a different IO. Registry invalidation
        // must still reach it; all new preparation uses this destination's identity.
        client.set_ifid_thread(1);
        if (outcome == 1) f.server.shard(f.sid()).watch_write_committed(slice(key));
        if (outcome >= 3)
            require(f.server.shard(f.sid()).watch_flush(outcome == 3 ? -1 : 0),
                    "wave13 touchAllWatchedKeys on moved Client");
        const bool dirty = outcome == 1 || outcome >= 3;
        require(client.watch_dirty() == dirty, "foreign write/FLUSH finds moved Client");
        flipfix6_pins(client, databases);
        require(call({Slice("MULTI")}) == "+OK\r\n", "MULTI after handover");
        require(call({Slice("INCR"), slice(key)}) == "+QUEUED\r\n", "queued write");
        if (outcome == 2) multi_mark_queue_error(client);
        const auto reply = call({Slice("EXEC")});
        require(outcome == 0 ? reply == "*1\r\n:1\r\n"
                : dirty      ? reply == "*-1\r\n"
                             : reply.starts_with("-EXECABORT "),
                "EXEC success/nil/EXECABORT after move");
        flipfix6_pins(client, 0);
        client.set_ifid_thread(f.io_id);
    }
    watch();
    // RESET and a close both use multi_close_entry; exercise that real cleanup.
    multi_close_entry(f.io, client);
    for (unsigned pass = 0; pass < 1000 && !f.io.pending_multi_cleanups_.empty(); ++pass) {
        multi_owner_pass_entry(f.io);
        for (auto tid : f.server.placement().ex_threads()) f.loops[tid].drain_tasks(true);
    }
    flipfix6_owner_drain(f);
    require(f.io.pending_multi_cleanups_.empty(), "RESET/close WATCH cleanup published");
    flipfix6_pins(client, 0);
    acl_shutdown();
    command_bind_server(nullptr);
    std::printf(
        "ARMED flipfix6 pins db%u: WATCH repeat UNWATCH DISCARD EXEC success/nil/abort RESET/close\n",
        databases);
}

static void flipfix6_s2(unsigned databases, unsigned atomic, bool converting, bool watch_pending,
                        bool flush_child = false) {
    Fixture f(false, 8, 16, databases, 6, false, -1, atomic);
    command_bind_server(&f.server);
    std::string acl_error;
    require(acl_initialize(f.server, f.server.cfg(), acl_error), "S2 default ACL");
    std::string error;
    require(f.server.flip_begin(5, 3, 0, error), "S2 FLIP admitted");
    unsigned source = 1;
    for (unsigned tid = 1; tid < 6; ++tid)
        if ((f.server.flip_candidate_target(tid) == Role::Ex) == converting) {
            source = tid;
            break;
        }
    require((f.server.flip_candidate_target(source) == Role::Ex) == converting, "S2 source role");
    f.io.self_ = &f.server.thread(source);
    Client client(-1);
    client.set_id(42);
    client.set_ifid_thread(source);
    client.set_wb_slot(f.io.self_->assign_wb_slot(&client));
    f.io.self_->add_client(&client);
    f.server.client_accepted();
    const auto left = f.key(f.sid());
    const auto right = f.key(f.server.thread(f.destination).shards().front()->id());
    auto prepare = [&](std::initializer_list<Slice> args, MultiIoAction want) {
        Op op;
        op.reset();
        for (auto arg : args) require(op.push_arg(arg), "S2 arg");
        op.spec = command_lookup(op.arg(0));
        require(op.spec, "S2 spec");
        MultiExecState* state = nullptr;
        require(multi_handle_io(f.server, client, op, source, state) == want, "S2 prepare");
        return state;
    };
    MultiExecState* pending;
    if (watch_pending)
        pending = prepare({Slice("WATCH"), slice(left)}, MultiIoAction::Dispatch);
    else {
        if (flush_child)
            require(flipfix6_command(f, client, {Slice("WATCH"), slice(left)}) == "+OK\r\n",
                    "wave13 WATCH arms cleanup for rejected FLUSH child");
        prepare({Slice("MULTI")}, MultiIoAction::LocalDone);
        prepare({Slice("INCR"), slice(left)}, MultiIoAction::LocalDone);
        prepare({Slice("INCR"), slice(right)}, MultiIoAction::LocalDone);
        if (flush_child) prepare({Slice("FLUSHALL")}, MultiIoAction::LocalDone);
        pending = prepare({Slice("EXEC")}, MultiIoAction::Dispatch);
    }
    const unsigned credits = watch_pending ? 0 : 1;
    require(pending && client.flip_session_pending() && f.io.flip_io_drained(),
            "S2 armed before publication");
    // Prepared but unpublished: the original admission credit (EXEC 1, WATCH 0) and no apply
    // window (snapstall12: the window opens at publication).
    flipfix6_credits(f, credits, 0, "S2 original admission/apply credits");
    f.io.flip_stage_snapshot_ = FlipStage::IoDrain;
    f.io.flip_control_pass<false>();
    require(!f.server.flip_acked(source, FlipStage::IoDrain) && f.server.flip_failed(error),
            "S2 refuses at IoDrain, before executor barrier");
    require(error == "ERR FLIP refused: prepared but unpublished MULTI/WATCH state" &&
                f.server.flip_refused_s2() == 1 && f.server.flip_refused_close() == 0,
            "precise S2 refusal");
    f.io.flip_control_pass<false>();
    require(f.server.flip_refused_s2() == 1, "one S2 counter increment per episode");
    for (auto tid : f.server.placement().ex_threads())
        require(f.loops[tid].flip_quiesced() == watch_pending &&
                    f.server.thread(tid).ex_inbound_quiesced(),
                "executor fence unchanged; no S2 work published");
    auto* same = watch_pending ? prepare({Slice("WATCH"), slice(left)}, MultiIoAction::Dispatch)
                               : prepare({Slice("EXEC")}, MultiIoAction::Dispatch);
    require(same == pending && client.ifid_thread() == source,
            "refusal left pending and original admission untouched");
    flipfix6_credits(f, credits, 0, "refusal left pending and original admission untouched");
    f.server.flip_refuse_active();
    // The same state resumes through the production publication: its apply window opens there
    // (checked inside flipfix6_publish) and both credits end by retirement (checked below).
    if (watch_pending) {
        require(flipfix6_publish(f, client, pending, {Slice("WATCH"), slice(left)}, credits) ==
                    "+OK\r\n",
                "same WATCH S2 resumes and replies exactly once after rollback");
        flipfix6_pins(client, databases);
        require(flipfix6_command(f, client, {Slice("UNWATCH")}) == "+OK\r\n",
                "resumed S2 cleans all aliases");
    } else
        require(
            flipfix6_publish(f, client, pending, {Slice("EXEC")}, credits) ==
                (flush_child ? "-EXECABORT Transaction discarded because of previous errors.\r\n"
                             : "*2\r\n:1\r\n:1\r\n"),
            "same EXEC S2 resumes and replies exactly once after rollback");
    require(!client.flip_session_pending() && f.server.atomic_inflight() == 0 &&
                f.server.atomic_apply_inflight() == 0,
            "S2 retires all original credits");
    f.io.self_->remove_client(&client);
    f.io.self_->release_wb_slot(client.wb_slot());
    f.server.client_released();
    acl_shutdown();
    command_bind_server(nullptr);
    std::printf("ARMED %s S2 db%u atomic%u %s %s: refused at IoDrain, same state resumed\n",
                flush_child ? "wave13 FLUSH-queue-error" : "flipfix6", databases, atomic,
                converting ? "converting" : "surviving", watch_pending ? "WATCH" : "EXEC");
}

static void flipfix6_close_fence(unsigned databases, bool converting) {
    for (const auto stage :
         {FlipStage::IoDrain, FlipStage::IoPrepare, FlipStage::ExDrain, FlipStage::ClientPrepare,
          FlipStage::ClientCommit, FlipStage::ClientInstall, FlipStage::RoleReady,
          FlipStage::ExInstall, FlipStage::Rollback}) {
        Fixture f(false, 8, 16, databases);
        std::string error;
        require(f.server.flip_begin(5, 3, 0, error), "close-fence FLIP admitted");
        unsigned source = 1;
        for (unsigned tid = 1; tid < 6; ++tid)
            if ((f.server.flip_candidate_target(tid) == Role::Ex) == converting) {
                source = tid;
                break;
            }
        require((f.server.flip_candidate_target(source) == Role::Ex) == converting,
                "close source role");
        f.io.self_ = &f.server.thread(source);
        Client client(-1);
        client.set_id(43);
        client.set_ifid_thread(source);
        client.set_wb_slot(f.io.self_->assign_wb_slot(&client));
        f.io.self_->add_client(&client);
        f.server.client_accepted();
        const auto key = f.key(f.sid());
        require(flipfix6_command(f, client, {Slice("WATCH"), slice(key)}) == "+OK\r\n",
                "close-fence WATCH installed");
        flipfix6_pins(client, databases);
        require(f.io.flip_io_drained(), "durable WATCH passed IoDrain");
        f.io.flip_close_pin_ = true;
        if (stage >= FlipStage::ExDrain) {
            f.server.flip_set_stage(FlipStage::ExDrain);
            for (auto tid : f.server.placement().ex_threads()) {
                f.loops[tid].flip_control_pass();
                require(f.server.flip_acked(tid, FlipStage::ExDrain), "owner at frozen safe point");
            }
        }
        f.server.flip_set_stage(stage);
        f.io.close_client(&client);
        require(client.closing() && !client.dead() && f.io.pending_multi_cleanups_.empty(),
                "pinned WATCH close cannot prepare cleanup");
        const bool reversible = stage < FlipStage::ClientCommit;
        require(f.server.flip_refused_close() == unsigned(reversible) &&
                    f.server.flip_failed(error) == reversible,
                "close refusal belongs to reversible episode");
        if (reversible)
            require(error == "ERR FLIP refused: a pinned connection closed",
                    "precise close reason");
        f.io.close_client(&client);
        multi_owner_pass_entry(f.io);
        require(f.server.flip_refused_close() == unsigned(reversible), "close counted once");
        for (auto tid : f.server.placement().ex_threads())
            require(f.server.thread(tid).ex_inbound_quiesced(),
                    "no new producer after owner safe point");
        flipfix6_pins(client, databases);
        // A source's next control pass must not release the pin/drop a closing
        // entry before rollback, even when it was converting to EX.
        f.io.flip_stage_snapshot_ = stage;
        if (reversible) f.io.flip_control_pass<false>();
        require(f.io.flip_close_pin_, "close pin remains through refusal");
        f.server.flip_refuse_active();
        require(!f.io.closing_client_ready(&client),
                "active close retry still waits for WATCH pins");
        require(!f.io.flip_close_pin_ && f.io.pending_multi_cleanups_.size() == 1,
                "Idle releases existing pin and prepares original WATCH cleanup");
        multi_owner_pass_entry(f.io);
        for (auto tid : f.server.placement().ex_threads()) f.loops[tid].drain_tasks(true);
        flipfix6_owner_drain(f);
        require(client.safe_to_release(), "normal cleanup released every WATCH pin");
        client.set_in_active(false);
        f.io.active_.erase(&client);
        f.io.self_->remove_client(&client);
        f.io.self_->release_wb_slot(client.wb_slot());
        f.server.client_released();
        std::printf(
            "ARMED flipfix6 close db%u %s stage%u: no post-ack cleanup; resumed after Idle\n",
            databases, converting ? "converting" : "surviving", unsigned(stage));
    }
}
