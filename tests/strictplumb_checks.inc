// Strict-only production schedules: IOP publication/rollback, prefix M,
// migrated precise X, WATCH parking, and diagnostic holds (no L2 gate yet).
#if TOMO_STRICT_BUILD
static void strictplumb_prefix() {
    Fixture<true> f(false,8,16,1,6,false,-1,1,true);
    auto& server=f.server;
    const auto a=server.atomic_commit_reserve(), b=server.atomic_commit_reserve();
    require(a==1 && b==2,"fresh Server commit allocator");
    server.atomic_commit_publish(a);
    require(server.atomic_snapshot()==a,"Server M closes older bracket despite younger gap");
    // Overflow the actual configured Server ring, not a separately mocked M.
    const uint64_t count=(uint64_t{1}<<TOMO_ORDER_M_BITS)+32;
    const auto first=server.atomic_commit_reserve(count);
    server.atomic_commit_publish(first,count);
    require(server.atomic_snapshot()==a && server.order_commit_overflows()>0,
            "Server M overflow ARMED behind the open second ticket");
    server.atomic_commit_publish(b);
    require(server.atomic_snapshot()==first+count-1 &&
            server.atomic_snapshot()==server.atomic_commit_drawn(),
            "Server M joins the complete ring and overflow prefix");
    std::puts("ARMED strictplumb Server prefix M overlapping brackets and cold overflow");
}

static void strictplumb_publication(bool r7, bool scatter) {
    Fixture<true> f(false, 8, 16, 1, 6, false, -1, 1, true);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "plumbing ACL");
    if (r7) require(f.server.reorder_learning(), "R7 learner initialized at boot");
    f.io.fused_executor_=&f.loops[f.io_id]; f.io.refresh_notify_config();
    Client client(-1); f.client(client); client.set_id(331);
    command_client_connected(&client,"127.0.0.1:36099","127.0.0.1:36000",false,1000);
    const auto a=f.key(f.sid());
    const auto b=f.key(f.server.thread(f.destination).shards().front()->id());
    std::vector<std::string> args=scatter ? std::vector<std::string>{"MSET",a,"v",b,"v"}
                                          : std::vector<std::string>{"SET",a,"v"};
    std::string wire="*"+std::to_string(args.size())+"\r\n";
    for (const auto& arg:args) wire+="$"+std::to_string(arg.size())+"\r\n"+arg+"\r\n";
    auto input=[&] {
        require(client.rob().quiesced(),"plumbing input at quiescence");
        client.reset_rbuf_at_quiescence(); size_t room=0;
        require(client.read_space_impl<false>(wire.size(),room,true,1u<<20,0) && room>=wire.size(),
                "plumbing input room");
        std::memcpy(client.rbuf(),wire.data(),wire.size()); client.commit_read(wire.size());
    };
    auto parse=[&] {
        return r7 ? f.io.r7_parse_entry<false,kGenthreadIfidBatchOps>(&client)
                  : f.io.parse_entry<false,kGenthreadIfidBatchOps>(&client);
    };
    auto finish=[&](unsigned expected=1) {
        for (unsigned pass=0;pass<16;++pass)
            for (unsigned id=0;id<8;++id) {
                f.loops[id].drain_tasks(true); f.loops[id].flush_xshard_commits();
                f.loops[id].service_atomic_deferred();
                f.loops[id].service_xshard_retries();
                f.loops[id].flush_xshard_commits();
                f.server.ord_poll(id);
            }
        require(client.rob().drain([&](Op& op) {
            require(op.ord_flags & order::NB,"real publication classified NB");
            if (op.has_scatter_state()) xshard_retire(f.server,f.server.thread(f.io_id),f.io.ring_,
                client,op,f.io.scatter_pool_,f.io_id,nullptr,nullptr,nullptr);
        })==expected,"plumbing dispatch retires exactly the published prefix");
        if (client.rob().quiesced()) client.barrier_release_quiesced();
    };
    auto refuse=[&] {
        const auto saved=client.strict_last_nb();
        const auto frame=client.rob().dispatch_id();
        const auto credits=f.server.atomic_inflight();
        PassRequests pass;
        pass.allowance=task_pass_allowance(f.server.nthreads());
        auto* outer=std::exchange(pass_requests_local,&pass);
        unsigned fillers=0;
        while(f.server.thread(f.source).post_task_quiet(f.io_id,Task{},f.server.thread(f.io_id).sig())) ++fillers;
        require(fillers>0,"full owner inbox ARMED");input();
        {
            PassRequestWindow window;
            require(parse()==IoLoop::DispatchResult::Progress, "owner refusal ends a parser visit");
        }
        require(client.has_frame() && client.rob().quiesced() && client.rob().dispatch_id()==frame &&
                    client.capacity_wait() && f.io.capacity_waiters_.size()==1 &&
                    f.io.capacity_waiters_.front().demand.count[f.source]==1 &&
                    f.server.atomic_inflight()==credits && !f.server.atomic_apply_inflight(),
                "refused post preserves the unread frame and owns no provisional resources");
        require(client.strict_last_nb()==saved,"refused publication restores exact NB head");
        unsigned removed=0;f.server.thread(f.source).drain_tasks_unmasked([&](const Task&){++removed;});
        require(removed==fillers,"only fixture fillers removed");
        require(parse()==IoLoop::DispatchResult::NeedInput && client.has_frame() &&
                    client.rob().dispatch_id()==frame, "ordinary parse cannot bypass the F2 line");
        auto visit=[&] {
            PassRequestWindow window;
            return f.io.capacity_wait_retry([&](Client* c) {
                require(c==&client && pass.retrying, "B1 retry of the refused connection");
                parse();
            });
        };
        require(visit()==1 && pass.wait_visits==1 && !client.has_input() &&
                    client.rob().dispatch_id()==frame+1 && !client.capacity_wait() &&
                    f.io.capacity_waiters_.empty(), "retry consumes frame once");
        require(visit()==0 && !pass.wait_visits && client.rob().dispatch_id()==frame+1,
                "no duplicate publication on the following pass");
        pass_requests_local=outer;
        require(client.rob().at(client.rob().flush_id()).ord_prev==order::none,
                "retired predecessor normalized to none on actual parser");
        finish();
    };
    refuse();refuse(); // rollback with both none and a retired saved head
    // Exercise both generated and ordinary publication hooks across ROB reuse.
    // Both generated and ordinary parser arms must link two live ROB generations.
    input();parse();finish(); // odd head crosses slot 63 -> 0
    wire+=wire;
    bool wrapped=false;
    for (unsigned round=0;round<36;++round) {
        input();parse();
        auto head=client.rob().flush_id();
        wrapped |= (head & 63)==63;
        require(client.rob().dispatch_id()==head+2 && client.rob().at(head).ord_prev==order::none &&
                client.rob().at(head+1).ord_prev==head && client.strict_last_nb()==head+1,
                "real two-publication chain retains predecessor id, including ROB wrap");
        finish(2);
    }
    require(wrapped,"unretired predecessor across ROB wrap ARMED");
    std::printf("ARMED strictplumb %s %s refusal, rollback, retry and predecessor chain\n",
                r7?"r7":"plain",scatter?"scatter":"owner");
    for (unsigned id=0;id<8;++id) f.loops[id].atomic_cleanup_cycle(256);
    command_client_disconnected(&client);
    f.server.thread(f.io_id).release_wb_slot(client.wb_slot());
    for (unsigned sid=0;sid<16;++sid) f.server.shard(sid).store().atomic_shutdown_release_records();
    f.io.scatter_pool_.reap_deferred(UINT32_MAX); acl_shutdown(); command_bind_server(nullptr);
}

static void strictplumb_owner() {
    Fixture<true> f(true,8,16,1,6,false,-1,1,true);
    Client client(-1); f.client(client); const auto sid=f.sid(); const auto key=f.key(sid);
    Op& moved=prepare(client,{Slice("SET"),slice(key),Slice("moved")},f.server);
    order::publish_nb(client,moved);
    Task task{&client,client.rob().dispatch_id(),-1,nullptr}; client.rob().publish();
    f.move(sid,false);
    require(f.loops[f.source].execute(task) && moved.state.load()==OpState::Issued && moved.ord_flags==order::NB,
            "stale owner forwards with publication metadata");
    require(f.loops[f.destination].drain_tasks(true)==1 && moved.state.load()==OpState::Done && moved.ord_flags==order::NB,
            "current owner completes forwarded task");
    require(client.rob().drain([](Op&){})==1,"forwarded task retires");
    auto& store=f.server.shard(sid).store();
    require(store.atomic_script_pin(FlatStore::hash_key(slice(key)),slice(key)),"MVCC path ARMED");
    const auto gap=f.server.atomic_commit_reserve();
    Op& deferred=prepare(client,{Slice("SET"),slice(key),Slice("deferred")},f.server);
    order::publish_nb(client,deferred);
    task=Task{&client,client.rob().dispatch_id(),-1,nullptr};client.rob().publish();
    require(f.loops[f.destination].execute(task) && deferred.state.load()==OpState::Done,
            "precise X leaves existing v1 Done semantics intact");
    require(deferred.ord_x>gap && f.server.atomic_snapshot()<deferred.ord_x,
            "precise X above M on migrated owner");
    require(f.server.strict_m_wait(f.destination,deferred.ord_x),"real M waiter ARMED");
    require(client.rob().drain([](Op&){})==1,"deferred public slot retires");
    deferred.reset();
    require(!f.server.ord_prepare_park(f.destination),"uncovered M wait may sleep after recheck");
    f.server.atomic_commit_publish(gap);
    require(f.server.ord_prepare_park(f.destination),"M advanced: park recheck requests owner service");
    require(f.server.atomic_snapshot()==f.server.atomic_commit_drawn(),
            "prefix M covers migrated writes after public slot reset");
    store.atomic_script_unpin(FlatStore::hash_key(slice(key)),slice(key));
    store.atomic_shutdown_release_records();
    std::puts("ARMED strictplumb migrated owner and real precise-X and M wake");
}

static void strictplumb_watch() {
    Fixture<true> f(false,8,16,1,6,false,-1,1,true);
    Client client(-1),blocker(-1);f.client(client);blocker.set_id(92700);
    const auto key=f.key(f.sid()); auto& shard=f.server.shard(f.sid()); auto& loop=f.loops[f.source];
    std::atomic<uint64_t> epoch{0};std::atomic<bool> aborted{false};std::atomic<uint32_t> refs{0};
    require(shard.watch_append_reservation(database_owned_key(slice(key)),
        Shard::WatchReservation{&epoch,&epoch,&aborted,&refs,&blocker,0,false,true}),"WATCH claim ARMED");
    Op& op=prepare(client,{Slice("SET"),slice(key),Slice("after")},f.server);
    order::publish_nb(client,op);
    Task task{&client,client.rob().dispatch_id(),-1,nullptr};client.rob().publish();
    require(!loop.execute(task) && op.atomic_hazard(),"WATCH first refusal");
    require(loop.execute(task) && loop.atomic_deferred_.size()==1 &&
            op.ord_flags==order::NB,"WATCH retry preserves NB metadata");
    aborted.store(true,std::memory_order_release);
    require(loop.service_atomic_deferred<false>()==1 && op.state.load()==OpState::Done &&
            op.ord_flags==order::NB,
            "WATCH final Done preserves publication metadata");
    require(client.rob().drain([](Op&){})==1 && refs==0,"WATCH task and claim retire");
    std::puts("ARMED strictplumb WATCH refusal, park and terminal completion");
}
static void strictplumb_holds() {
    Fixture<true> f(false,8,16,1,6,false,-1,1,true);
    Client client(-1),reader(-1);f.client(client);f.client(reader);reader.set_id(2);
    auto& loop=f.loops[f.source];
    f.server.strict_iop().bind(f.source,&loop.strict_wake_);
    const auto sid=f.sid();const auto key=f.key(sid);
    require(command(f,client,{Slice("SET"),slice(key),Slice("old")})=="+OK\r\n","hold setup");
    f.server.strict_iop().hold(client.id(),sid,true,f.io_id);
    Op& write=prepare(client,{Slice("SET"),slice(key),Slice("new")},f.server);
    order::publish_nb(client,write);
    Task task{&client,client.rob().dispatch_id(),-1,nullptr};client.rob().publish();
    require(loop.execute(task) && write.state==OpState::Issued && loop.strict_state_->count==1,
            "diagnostic hold parks actual owner task before mutation");
    require(command(f,reader,{Slice("GET"),slice(key)})=="$3\r\nold\r\n",
            "foreign read still sees old value while write is held");
    require(loop.strict_service_held()==0 && loop.strict_state_->count==1,
            "held list contributes no busy-polled work");
    // Release the control but delay servicing its wake: the writer remains in
    // the parked list while its freshly arriving same-key successor dispatches.
    f.server.strict_iop().hold(client.id(),sid,false,f.io_id);
    Op& read=prepare(client,{Slice("GET"),slice(key)},f.server);
    Task next{&client,client.rob().dispatch_id(),-1,nullptr};client.rob().publish();
    require(loop.execute(next) && loop.strict_state_->count==2 && read.state==OpState::Issued,
            "same-connection same-key read waits behind held writer");
    require(loop.strict_wake_.load() && loop.service_atomic_deferred()==2 &&
            !loop.strict_has_gated() && read.state==OpState::Done && write.state==OpState::Done,
            "off rings owner, releases held write and same-key successor");
    require(client.rob().drain([](Op&){})==2,"held prefix retires");
    f.server.strict_m_hold(true);const auto drawn=f.server.atomic_commit_drawn();
    f.server.strict_m_hold(true);require(f.server.atomic_commit_drawn()==drawn,"M hold is idempotent");
    Op precise;{
        order::ExecutionScope scope(f.source,&precise);
        const auto ticket=f.server.atomic_commit();
        require(precise.ord_x==ticket && ticket>drawn && f.server.atomic_snapshot()<drawn,
                "M hold preserves hole beneath real commit and precise X");
    }
    require(f.server.strict_m_wait(f.source,precise.ord_x),"M hold waiter ARMED");
    f.server.strict_m_hold(false);
    require(f.server.atomic_snapshot()==f.server.atomic_commit_drawn() && loop.strict_wake_.load(),
            "M hold release publishes reservation and rings waiter");
    loop.strict_reap_held();
    f.server.thread(f.io_id).release_wb_slot(client.wb_slot());
    f.server.thread(f.io_id).release_wb_slot(reader.wb_slot());
    std::puts("ARMED strictplumb diagnostic holds, same-key RYOW, idle list and M release");
}
static void strictplumb_all() {
    strictplumb_prefix();
    for (bool r7:{false,true}) for (bool scatter:{false,true}) strictplumb_publication(r7,scatter);
    strictplumb_owner(); strictplumb_watch(); strictplumb_holds();
}
#endif
