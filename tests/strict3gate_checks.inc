// STRICTORDER3 L2a: forced production owner schedules. The same single-key
// witnesses compile against default as controls; no fake return values/cuts.
struct Strict3 {
    Fixture<true> f;
    std::vector<std::unique_ptr<Client>> clients;
    std::array<std::string, 3> keys;
    std::array<bool, 3> pinned{};
    explicit Strict3(bool lb = false, bool local = false)
        : f(lb, 8, 16, 1, 6, local, -1, 1, kStrictBuild) {
        if (lb) {
            for (unsigned id = 0; id < 8; ++id) {
                auto& loop = f.loops[id];
                require(loop.init(&f.server, &f.server.thread(id)), "strict LB executor");
                loop.bind_fused_completion(nullptr, [](void*, Client*) {});
                loop.activate_fused();
            }
        }
        command_bind_server(&f.server);
        std::string error;
        require(acl_initialize(f.server, f.server.cfg(), error), "strict3 ACL");
        f.io.fused_executor_ = &f.loops[f.io_id];
        f.io.refresh_notify_config();
        for (unsigned id = 0; id != 8; ++id) {
#if TOMO_STRICT_BUILD
            f.server.strict_iop().bind(id, &f.loops[id].strict_wake_);
#endif
        }
        for (unsigned i=0;i<3;++i) keys[i]=f.key(f.server.thread(i).shards().front()->id());
        auto& setup = client();
        for (const auto& key:keys)
            require(command(f, setup, {Slice("SET"), slice(key), Slice("0")})=="+OK\r\n", "strict3 initial value");
    }
    Client& client() {
        auto c=std::make_unique<Client>(-1); f.client(*c); c->set_id(4100+clients.size());
        command_client_connected(c.get(), "127.0.0.1:37099", "127.0.0.1:37000", false, 1000);
        clients.push_back(std::move(c)); return *clients.back();
    }
    Task post(Client& c, std::initializer_list<Slice> args) {
        auto& op=prepare(c,args,f.server);
#if TOMO_STRICT_BUILD
        order::publish_nb(c,op,false,f.server.atomic_snapshot());
#endif
        const auto id=c.rob().dispatch_id(); c.rob().publish(); return {&c,id,-1,nullptr};
    }
    Task write(Client& c,unsigned key,const char* value="1",bool incr=false) {
        return incr ? post(c,{Slice("INCR"),slice(keys[key])})
                    : post(c,{Slice("SET"),slice(keys[key]),Slice(value)});
    }
    Task read(Client& c,unsigned key) { return post(c,{Slice("GET"),slice(keys[key])}); }
    Op& op(Task t) { return t.client->rob().at(t.op_id); }
    unsigned owner(Task t) { return f.server.worker_of_shard(t.shard<0?op(t).shard:t.shard); }
    void run(Task t) { require(f.loops[owner(t)].execute(t),"strict3 task consumed"); }
    std::string reply(Task t) { return std::string(op(t).reply.data(),op(t).reply.size()); }
    bool done(Task t) { return op(t).state.load()==OpState::Done; }
    std::string value(unsigned key) { auto& c=client(); return command(f,c,{Slice("GET"),slice(keys[key])}); }
    void pump(unsigned rounds=16) {
        for (unsigned pass=0;pass<rounds;++pass) for (unsigned id=0;id<8;++id) {
#if TOMO_STRICT_BUILD
            f.server.ord_poll(id);
#endif
            auto& l=f.loops[id]; l.service_multi_retries(); l.service_atomic_deferred();
            l.service_xshard_retries(); l.drain_tasks(true); l.flush_xshard_commits();
        }
    }
    void parse(Client& c,std::initializer_list<std::initializer_list<std::string>> commands) {
        std::string wire;
        for (const auto& args:commands) {
            wire+="*"+std::to_string(args.size())+"\r\n";
            for (const auto& arg:args) wire+="$"+std::to_string(arg.size())+"\r\n"+arg+"\r\n";
        }
        require(c.rpos()==c.rlen(),"strict3 input follows parsed prefix");
        if(c.rob().quiesced()) c.reset_rbuf_at_quiescence();
        size_t room=0; require(c.read_space_impl<false>(wire.size(),room,true,1u<<20,0)&&room>=wire.size(),"strict3 input room");
        std::memcpy(c.rbuf()+c.rlen(),wire.data(),wire.size());c.commit_read(wire.size());
        parse_pending(c);
    }
    void parse_pending(Client& c) { f.io.parse_entry<false,kGenthreadIfidBatchOps>(&c); }
    uint64_t limit(Client& c) {
#if TOMO_STRICT_BUILD
        return f.io.strict_retire_limit(c);
#else
        return c.rob().dispatch_id();
#endif
    }
    unsigned retire(Client& c) {
        const auto saved=rob_drain_cut;rob_drain_cut={&c.rob(),limit(c)};
        const auto count=c.rob().drain([&](Op& op) {
            if(op.has_scatter_state()) xshard_retire(f.server,f.server.thread(f.io_id),f.io.ring_,c,op,
                f.io.scatter_pool_,f.io_id,nullptr,nullptr,nullptr);
            if(op.has_multi_state()) multi_retire_entry(f.io,c,op);
        });
        rob_drain_cut=saved;
#if TOMO_STRICT_BUILD
        if(count) order::wake_retired(f.server.strict_iop(),c,f.io_id);
#endif
        if(c.rob().quiesced()) c.barrier_release_quiesced();
#if TOMO_STRICT_BUILD
        // As flush_ready: re-admit a frame refused with atomic backpressure
        // (admission, cut window, or the STRICT4MK key-scoped hold).
        if(c.atomic_backpressure()) script_window_resume(f.server,f.io.scatter_pool_,f.io_id,c);
#endif
        return count;
    }
    void pin(unsigned key) {
        pinned[key]=true;
        auto& s=f.server.shard(f.server.router().shard_of(FlatStore::hash_key(slice(keys[key])))).store();
        require(s.atomic_script_pin(FlatStore::hash_key(slice(keys[key])),slice(keys[key])),"MVCC records ARMED");
    }
    ~Strict3() {
        pump();
        for(auto& c:clients) {
            retire(*c);require(c->rob().quiesced(),"strict3 cleanup quiesces every ROB");
            command_client_disconnected(c.get());
            f.server.thread(f.io_id).release_wb_slot(c->wb_slot());
        }
        for(unsigned key=0;key<3;++key) if(pinned[key]) {
            auto& store=f.server.shard(f.server.router().shard_of(FlatStore::hash_key(slice(keys[key])))).store();
            store.atomic_script_unpin(FlatStore::hash_key(slice(keys[key])),slice(keys[key]));
        }
        for(unsigned i=0;i<16;++i) f.server.shard(i).store().atomic_shutdown_release_records();
        f.io.scatter_pool_.reap_deferred(UINT32_MAX);
        acl_shutdown();command_bind_server(nullptr);
    }
};

static void strict3_mp(const std::string& kind,bool mvcc) {
    Strict3 s; auto& w=s.client(); auto& observer=s.client();
    if(mvcc) s.pin(kind=="INCR-reveal"?1:0);
    auto a=s.write(w,0,kind=="S"?"2":"1");
    auto b=s.write(w,1);
    // The first owner is deliberately unscheduled; the second has real work.
    s.run(b);
    require(!s.done(a)&&s.owner(a)!=s.owner(b),"distinct owners and unpublished predecessor ARMED");
    std::puts("ARMED witness predecessor unscheduled; successor owner executed");
    const bool reordered=s.done(b);
    if constexpr(kStrictBuild) require(!reordered,"G forbids a successor before its predecessor");
    else require(reordered,"default writer reorder control must be nonzero");
    bool target=false;
    if(kind=="MP" || kind=="MP+overwrite") {
        if(kind=="MP+overwrite") {auto& w2=s.client();auto b2=s.write(w2,1,"2");s.run(b2);}
        auto rb=s.read(observer,1);s.run(rb); auto ra=s.read(observer,0);s.run(ra);
        target=(s.reply(rb)==(kind=="MP"?"$1\r\n1\r\n":"$1\r\n2\r\n"))&&s.reply(ra)=="$1\r\n0\r\n";
        // For overwrite MP the co prerequisite b1<b2 is part of the target.
        if(kind=="MP+overwrite") target &= reordered;
    } else if(kind=="R" || kind=="INCR-reveal") {
        auto b2=s.write(observer,1,"2",kind=="INCR-reveal");s.run(b2);
        auto ra=s.read(observer,0);s.run(ra);
        target=reordered&&s.reply(ra)=="$1\r\n0\r\n";
        if(kind=="INCR-reveal") target &= s.reply(b2)==":2\r\n";
    } else if(kind=="ISA2") {
        auto ry=s.read(observer,1);s.run(ry);auto z=s.write(observer,2);s.run(z);
        auto& third=s.client();auto rz=s.read(third,2);s.run(rz);auto rx=s.read(third,0);s.run(rx);
        target=s.reply(ry)=="$1\r\n1\r\n"&&s.reply(rz)=="$1\r\n1\r\n"&&s.reply(rx)=="$1\r\n0\r\n";
    } else if(kind=="S") {
        auto ry=s.read(observer,1);s.run(ry);auto x=s.write(observer,0);s.run(x);s.run(a);s.pump();
        target=s.reply(ry)=="$1\r\n1\r\n"&&s.value(0)=="$1\r\n2\r\n";
    }
    if(kind!="S") {s.run(a);s.pump();}
    require(s.done(a)&&s.done(b),"G completer wake completes both writes");
    require(target==!kStrictBuild,"strict3 forbidden writer litmus versus default control");
    std::printf("ARMED strict3gate %s%s target=%u mode=%s\n",kind.c_str(),mvcc?"-MVCC":"",target,kStrictBuild?"IOP":"DEFAULT");
}
static void strict3_22w(bool incr,bool mvcc,bool reads=false) {
    Strict3 s;auto& p=s.client();auto& q=s.client(); if(mvcc){s.pin(0);s.pin(1);}
    auto x1=s.write(p,0,"1",incr),y2=s.write(p,1,"2",incr);
    auto y1=s.write(q,1,"1",incr),x2=s.write(q,0,"2",incr);
    s.run(y2);s.run(x2);s.run(x1);s.run(y1);s.pump();
    if(reads) {auto rx=s.read(p,0),ry=s.read(q,1);s.run(rx);s.run(ry);
        require(s.done(rx)&&s.done(ry),"2+2W follower replies complete");}
    bool target=incr ? s.reply(x1)==":2\r\n"&&s.reply(y1)==":2\r\n" :
        s.value(0)=="$1\r\n1\r\n"&&s.value(1)=="$1\r\n1\r\n";
    require(target==!kStrictBuild,"2+2W physical order and INCR reveal");
    std::printf("ARMED strict3gate %s2+2W%s%s target=%u mode=%s\n",incr?"INCR-":"",mvcc?"-MVCC":"",reads?"-read-holds":"",target,kStrictBuild?"IOP":"DEFAULT");
}
static void strict3_model_chains() {
    {
        Strict3 s;auto& p=s.client();auto& q=s.client();auto& r=s.client();
        auto a=s.write(p,0),b=s.write(p,1),c=s.write(p,2);
        s.run(c);s.run(b);s.run(a);s.pump();require(s.retire(p)==3,"3x3 first write chain delivered");
        auto rc=s.read(q,2);s.run(rc);require(s.reply(rc)=="$1\r\n1\r\n"&&s.retire(q)==1,"3x3 first handoff");
        auto b2=s.write(q,1,"2"),a2=s.write(q,0,"2");s.run(a2);s.run(b2);s.pump();
        require(s.retire(q)==2,"3x3 second write chain delivered");
        for(unsigned key:{1,0,2}) {auto read=s.read(r,key);s.run(read);
            require(s.reply(read)==(key==2?"$1\r\n1\r\n":"$1\r\n2\r\n"),"3x3 reply-dependent read current");
            require(s.retire(r)==1,"3x3 each read reply precedes next publication");}
        std::printf("ARMED strict3gate 3x3-chain target=0 mode=%s\n",kStrictBuild?"IOP":"DEFAULT");
    }
    for(bool mvcc:{false,true}) {
        Strict3 s;auto& p=s.client();if(mvcc)s.pin(0);
        auto w=s.write(p,0),r=s.read(p,0);s.run(w);s.run(r);s.pump();
        require(s.reply(r)=="$1\r\n1\r\n"&&s.retire(p)==2,"same-connection RYOW exact replies");
        std::printf("ARMED strict3gate same-connection-RYOW%s target=0 mode=%s\n",mvcc?"-MVCC":"",kStrictBuild?"IOP":"DEFAULT");
    }
}
static void strict3_allow(const std::string& kind,bool mvcc) {
    Strict3 s;auto& p=s.client();auto& q=s.client(); if(mvcc){s.pin(0);s.pin(1);}
    bool target=false;
    if(kind=="MP-pipelined") {
        auto a=s.write(p,0),b=s.write(p,1);auto rb=s.read(q,1),ra=s.read(q,0);
        s.run(ra);s.run(a);s.run(b);s.pump();s.run(rb);
        target=s.reply(ra)=="$1\r\n0\r\n"&&s.reply(rb)=="$1\r\n1\r\n";
    } else if(kind=="SB-pipelined") {
        auto x=s.write(p,0),ry=s.read(p,1),y=s.write(q,1),rx=s.read(q,0);
        s.run(ry);s.run(rx);s.run(x);s.run(y);s.pump();
        target=s.reply(ry)=="$1\r\n0\r\n"&&s.reply(rx)=="$1\r\n0\r\n";
    } else {
        auto rx=s.read(p,0),y=s.write(p,1),ry=s.read(q,1),x=s.write(q,0);
        s.run(x);s.run(y);s.pump();s.run(rx);s.run(ry);
        target=s.reply(rx)=="$1\r\n1\r\n"&&s.reply(ry)=="$1\r\n1\r\n";
    }
    require(target,"ALLOW litmus must be reachable");
    std::printf("ARMED strict3gate %s%s target=1 mode=%s\n",kind.c_str(),mvcc?"-MVCC-direct-current-cut":"",kStrictBuild?"IOP":"DEFAULT");
}
static void strict3_waits(const std::string& kind,bool mvcc) {
    Strict3 s; auto& p=s.client(); auto& q=s.client(); auto& r=s.client(); auto& t=s.client();
    if(mvcc){s.pin(0);s.pin(1);}
    auto x=s.write(p,0);s.run(x);s.pump();
    // A reply is actually retired before the dependent bytes are published.
    require(s.retire(p)==1,"waits first write reply delivered");
    bool target=false;
    if(kind=="WRC") {
        auto rx=s.read(q,0);s.run(rx);require(s.retire(q)==1,"WRC first read reply delivered");
        auto y=s.write(q,1);s.run(y);s.pump();require(s.retire(q)==1,"WRC relay write reply delivered");
        auto ry=s.read(r,1);s.run(ry);require(s.reply(ry)=="$1\r\n1\r\n","WRC relay observed");
        require(s.retire(r)==1,"WRC relay read reply delivered");
        auto last=s.read(r,0);s.run(last);target=s.reply(last)=="$1\r\n0\r\n";
    } else if(kind=="SB-waits") {
        auto y=s.write(q,1);s.run(y);s.pump();require(s.retire(q)==1,"SB second write reply delivered");
        auto ry=s.read(p,1),rx=s.read(q,0);s.run(ry);s.run(rx);
        target=s.reply(ry)=="$1\r\n0\r\n"&&s.reply(rx)=="$1\r\n0\r\n";
    } else if(kind=="IRIW-waits") {
        auto y=s.write(q,1);s.run(y);s.pump();require(s.retire(q)==1,"second write reply delivered");
        auto rx=s.read(r,0),ry=s.read(t,1);s.run(rx);s.run(ry);
        require(s.reply(rx)=="$1\r\n1\r\n"&&s.reply(ry)=="$1\r\n1\r\n","first positive observations ARMED");
        require(s.retire(r)==1&&s.retire(t)==1,"IRIW first replies precede next requests");
        auto ry2=s.read(r,1),rx2=s.read(t,0);s.run(ry2);s.run(rx2);
        target=s.reply(ry2)=="$1\r\n0\r\n"&&s.reply(rx2)=="$1\r\n0\r\n";
    } else {
        auto first=s.read(q,0);s.run(first);require(s.reply(first)=="$1\r\n1\r\n","positive observation ARMED");
        require(s.retire(q)==1,"coherence first reply delivered");
        auto last=s.read(r,0);s.run(last);target=s.reply(last)=="$1\r\n0\r\n";
    }
    require(!target,"waits and cross-connection coherence forbid stale follow-up");
    std::printf("ARMED strict3gate %s%s target=0 mode=%s\n",kind.c_str(),mvcc?"-MVCC":"",kStrictBuild?"IOP":"DEFAULT");
}
#if TOMO_STRICT_BUILD
static void strict3_m_gate() {
    Strict3 s;auto& p=s.client();s.pin(0);
    s.f.server.strict_m_hold(true);
    auto a=s.write(p,0),b=s.write(p,1);s.run(a);s.run(b);
    require(s.done(a)&&s.op(a).ord_x>s.f.server.atomic_snapshot(),"M gap ARMED after applied predecessor");
    std::puts("ARMED witness applied predecessor above held M");
    require(!s.done(b)&&s.value(1)=="$1\r\n0\r\n","gate requires performed, not only applied");
    auto same=s.read(p,1);s.run(same);
    require(!s.done(same)&&s.f.loops[s.owner(b)].atomic_deferred_.empty(),"R6 same-key follower uses gated list");
    for(unsigned i=0;i<32;++i) require(s.f.loops[s.owner(b)].service_atomic_deferred()==0,"held tasks are never polled work");
    require(s.retire(p)==0,"rule R holds precise-X reply");
    s.f.server.strict_m_hold(false);s.pump();
    require(s.done(b)&&s.done(same)&&s.reply(same)=="$1\r\n1\r\n","M rings gate and same-key follower");
    require(s.retire(p)==3,"rule R releases after M");
    std::puts("ARMED strict3gate MP-M-lag R6 R7c R reply and no-polled-work");
}
static void strict3_group() {
    for(const char* verb:{"MSET","DEL","UNLINK"}) {
        Strict3 s;auto& p=s.client();auto a=s.write(p,2);
        if(!std::strcmp(verb,"MSET"))s.parse(p,{{"MSET",s.keys[0],"1",s.keys[1],"1"}});
        else s.parse(p,{{verb,s.keys[0],s.keys[1]}});
        if(std::strcmp(verb,"MSET")) {
            // A delete over two shards takes claims. Like MSETNX it waits in the parser until the
            // connection's earlier write has retired, so no owner ever defers a fragment of it.
            s.pump();
            require(p.has_input()&&p.rob().dispatch_id()==1&&!s.f.loops[0].strict_has_gated()&&
                    !s.f.loops[1].strict_has_gated(),"R1 a claimed delete waits in the parser ARMED");
            s.run(a);s.pump();require(s.retire(p)==1,"the earlier write retires first");
            s.parse_pending(p);s.pump();
            require(!p.has_input()&&p.rob().at(1).state==OpState::Done,"R1 then it runs on both owners");
            require(s.retire(p)==1&&s.value(0)=="$-1\r\n"&&s.value(1)=="$-1\r\n","multi-owner group retires");
            std::printf("ARMED strict3gate R1 %s multi-owner completer fanout\n",verb);
            continue;
        }
        require(!p.has_input()&&p.rob().dispatch_id()==2,"multi-owner NB group published");
        s.pump();
        // STRICT5POLL: each owner defers its own fragment in the connection's chain there.
        auto& l0=s.f.loops[0];auto& l1=s.f.loops[1];
        require(l0.strict_chain_find(p)!=FusedExLoop::kStrictNone&&l1.strict_chain_find(p)!=FusedExLoop::kStrictNone,
                "R1 two distinct owners defer the group's fragments ARMED");
        require(s.f.server.atomic_commit_drawn()==0,"gate before any group ticket");
        std::puts("ARMED witness two owner fragments registered; no IO drain");
        s.run(a);s.pump();
        require(p.rob().at(1).state==OpState::Done&&!l0.strict_has_gated()&&!l1.strict_has_gated(),
                "R1 every owner's poll runs its fragment without IO backstop");
        require(s.retire(p)==2,"multi-owner group retires");
        std::printf("ARMED strict3gate R1 %s multi-owner completer fanout\n",verb);
    }
}
#endif
static void strict3_ack() {
    for(const char* kind:{"out-of-band","cross-connection-RYOW","SB-waits","WRC-RMW","INCR-reveal"}) {
        Strict3 s;auto& p=s.client();auto& q=s.client();s.pin(0);
        if(!std::strcmp(kind,"SB-waits"))s.pin(1);
#if TOMO_STRICT_BUILD
        s.f.server.strict_m_hold(true);
#else
        s.f.server.atomic_commit_reserve();
#endif
        auto x=s.write(p,0);s.run(x);
#if TOMO_STRICT_BUILD
        require(s.done(x)&&s.op(x).ord_x>s.f.server.atomic_snapshot(),"ack gap ARMED");
#else
        require(s.done(x)&&s.f.server.atomic_commit_drawn()>s.f.server.atomic_snapshot(),"default ack gap ARMED");
#endif
        if(!std::strcmp(kind,"SB-waits")) {auto y=s.write(q,1);s.run(y);require((s.limit(q)==q.rob().flush_id())==kStrictBuild,"SB second write waits for M only in strict");}
        if(!std::strcmp(kind,"WRC-RMW") || !std::strcmp(kind,"INCR-reveal")) {
            auto inc=s.write(q,0,"1",true);s.run(inc);
            require(s.reply(inc)==":2\r\n","RMW read of unperformed write ARMED");
#if TOMO_STRICT_BUILD
            require(s.op(inc).ord_x>s.op(x).ord_x,"RMW precise X increases");
#endif
            require((s.limit(q)==q.rob().flush_id())==kStrictBuild,"RMW reveal reply waits for M only in strict");
        }
        std::puts("ARMED witness Done write above held M");
        require((s.limit(p)==p.rob().flush_id())==kStrictBuild,"rule R blocks the acknowledged handoff witness");
        if constexpr(!kStrictBuild) {
            require(s.retire(p)==1,"default ack is actually delivered before handoff");
            s.retire(q);
            if(!std::strcmp(kind,"WRC-RMW")) {
                auto y=s.write(q,1);s.run(y);
                auto& observer=s.client();auto ry=s.read(observer,1);s.run(ry);
                require(s.reply(ry)=="$1\r\n1\r\n"&&s.retire(observer)==1,"WRC RMW relay reply delivered");
                auto rx=s.read(observer,0);s.run(rx);
                require(s.reply(rx)=="$1\r\n0\r\n","default full WRC RMW target is nonzero");
            }
        }
        require(s.value(0)=="$1\r\n0\r\n","foreign read cut hides unperformed write");
        if(!std::strcmp(kind,"SB-waits"))require(s.value(1)=="$1\r\n0\r\n","SB both follow-up reads are old");
#if TOMO_STRICT_BUILD
        s.f.server.strict_m_hold(false);
#else
        s.f.server.atomic_commit_publish();
#endif
        s.pump();
        require(s.retire(p)==unsigned(kStrictBuild),"ack releases at exact X");
        if constexpr(kStrictBuild) if(!std::strcmp(kind,"WRC-RMW")) {
            require(s.retire(q)==1,"WRC RMW reply delivered only after M");
            auto y=s.write(q,1);s.run(y);
            auto& observer=s.client();auto ry=s.read(observer,1);s.run(ry);
            require(s.reply(ry)=="$1\r\n1\r\n"&&s.retire(observer)==1,"WRC RMW relay reply delivered");
            auto rx=s.read(observer,0);s.run(rx);
            require(s.reply(rx)=="$1\r\n2\r\n","strict full WRC RMW target is zero");
        }
        require(s.value(0)!="$1\r\n0\r\n","cross-connection observation after reply is current");
        std::printf("ARMED strict3gate %s-MVCC rule-R target=%u mode=%s\n",kind,!kStrictBuild,kStrictBuild?"IOP":"DEFAULT");
    }
}
#if TOMO_STRICT_BUILD
static void strict3_snapshot_lb() {
    Strict3 s;auto& p=s.client();
    // A writer now copies a frame itself. Force a preimage that cannot finish in its first pass.
    const std::string old(2*kSnapshotChunkBytes,'x');
    require(command(s.f,p,{Slice("SET"),slice(s.keys[1]),slice(old)})=="+OK\r\n","R7b long preimage");
    auto a=s.write(p,0),b=s.write(p,1);s.run(b);
    auto& owner=s.f.loops[s.owner(b)];
    using State=std::remove_reference_t<decltype(owner)>::SnapshotOwnerState;
    const auto sid=s.op(b).shard;auto& store=s.f.server.shard(sid).store();
    require(store.snapshot_prepare(1,1000)==FlatStore::SnapshotWriteResult::Ready&&store.snapshot_mark(sid,1000),"R7 snapshot capture ARMED");
    // STRICT5POLL rings only sleepers: the owner registered before the freeze put it to sleep.
    require(!s.f.server.ord_prepare_park(s.owner(b)),"owner with a deferred write sleeps registered");
    owner.snapshot_backlogs_.resize(s.f.server.nshards());owner.snapshot_owner_state_=State::Frozen;
    s.run(a);require(owner.strict_wake_.load(),"gated completion wake retained during freeze");
    require(owner.service_atomic_deferred()==0&&!s.done(b)&&!owner.strict_wake_.load()&&owner.strict_frozen_wake_,"R7b freeze consumes doorbell and retains deferred service");
    owner.snapshot_owner_state_=State::Capturing;
    owner.service_atomic_deferred();
    // The two-frame value above must put this write on the retry queue.
    require(!s.done(b)&&owner.xshard_retries_.size()==1&&store.snapshot_preimages()==1,
            "R7b gated rerun captures preimage through snapshot scheduler");
    store.snapshot_progress(1<<20,0);
    for(unsigned i=0;i<16&&!s.done(b);++i)owner.service_xshard_retries();
    require(s.done(b),"R7b preimage completion releases gated write");
    owner.snapshot_owner_state_=State::None;store.snapshot_cancel();
    auto c=s.write(p,0),d=s.write(p,1);s.run(d);s.run(c);
    const bool engine=g_ring_epoll_mode;g_ring_epoll_mode=true;
    require(owner.ring_.init(8),"R7a real owner completion mailbox initialized");
    g_ring_epoll_mode=engine;
    owner.lb_controller_armed_=true;s.f.server.lb_coordinator_=0;s.f.server.lb_stage_=LbStage::ExDrain;
    owner.template fused_pass_impl<kGenthreadExBatchOps,false>();
    require(s.done(d),"R7a LB-frozen branch services gated list");
    owner.lb_controller_armed_=false;s.f.server.lb_stage_=LbStage::Idle;s.f.server.lb_coordinator_=UINT32_MAX;
    require(s.retire(p)==4,"snapshot/LB sequence retires");
    std::puts("ARMED strict3gate R7 snapshot-freeze preimage and LB-frozen service");
}
static void strict3_exec() {
    Strict3 s;auto& p=s.client();auto a=s.write(p,0);
    s.parse(p,{{"MULTI"},{"SET",s.keys[1],"1"},{"EXEC"}});
    std::puts("ARMED witness EXEC follows an unscheduled write");
    require(p.has_input(),"EXEC with writes waits for older performed writes");
    s.pump();require(s.value(1)=="$1\r\n0\r\n","EXEC installs nothing before rule A");
    s.run(a);s.pump();s.parse_pending(p);s.pump();
    require(!p.has_input()&&s.value(1)=="$1\r\n1\r\n","EXEC resumes after prior write");
    require(s.retire(p)==4,"EXEC ordered reply prefix");
    // The ordinary broad envelope also stops the unapplied prefix above.
    // A Done-but-unperformed predecessor isolates the added M admission rule.
    s.pin(0);s.f.server.strict_m_hold(true);
    auto applied=s.write(p,0,"2");s.run(applied);
    require(s.done(applied)&&s.op(applied).ord_x>s.f.server.atomic_snapshot(),"EXEC older write Done above M ARMED");
    s.parse(p,{{"MULTI"},{"SET",s.keys[1],"2"},{"EXEC"}});
    std::puts("ARMED witness EXEC follows a Done write above held M");
    require(p.has_input(),"EXEC with writes waits for older performed writes");
    s.pump();require(s.value(1)=="$1\r\n1\r\n","EXEC installs nothing while older X exceeds M");
    s.f.server.strict_m_hold(false);s.pump();s.parse_pending(p);s.pump();
    require(!p.has_input()&&s.value(1)=="$1\r\n2\r\n"&&s.retire(p)==4,"EXEC M-admission resumes and retires");
    std::puts("ARMED strict3gate EXEC second write rule-A");
}
static void strict3_watch() {
    Strict3 s;auto& watcher=s.client();auto& writer=s.client();s.pin(0);
    s.parse(watcher,{{"WATCH",s.keys[0]}});s.pump();require(s.retire(watcher)==1,"WATCH installed");
    s.f.server.strict_m_hold(true);
    auto x=s.write(writer,0);s.run(x);s.pump();
    require(watcher.watch_dirty()&&s.op(x).ord_x>s.f.server.atomic_snapshot(),"WATCH dirty above M ARMED");
    s.parse(watcher,{{"MULTI"},{"GET",s.keys[0]},{"EXEC"}});s.pump();
    auto& exec=watcher.rob().at(watcher.rob().dispatch_id()-1);
    require(exec.state==OpState::Done,"WATCH-aborted EXEC Done");
    std::puts("ARMED witness WATCH dirty observed above M; aborted EXEC Done");
    require(exec.ord_x>=s.op(x).ord_x,"WATCH abort records drawn X after dirty observation");
    require(s.retire(watcher)==2&&!watcher.rob().quiesced(),"WATCH abort cannot expose dirty before M");
    s.f.server.strict_m_hold(false);s.pump();require(s.retire(watcher)==1,"WATCH abort wakes on M");
    std::puts("ARMED strict3gate WATCH-abort rule-W target=0");
}
inline static std::function<void()> strict3_free_hook;
static void strict3_free_call() { strict3_free_hook(); }
static void strict3_io_wake() {
    // STRICT5POLL: G reads the pipeline's progress word, never the predecessor's slot, so a
    // Free slot cannot hide an applied predecessor. The window that remains lies between an
    // applied write's Done store and its progress publication, which an early retirement can
    // race: a successor deferred there, whose owner then sleeps, is rung by the IO's post-drain
    // backstop (flush -> SC fence -> progress flag).
    Strict3 s;auto& p=s.client();auto a=s.write(p,0),b=s.write(p,1);
    bool armed=false;
    strict3_free_hook=[&] {
        order::test_strict_before_progress=nullptr;
        require(s.done(a)&&(p.strict_progress().load()>>1)<a.op_id+1,"Done before its progress publication ARMED");
        s.run(b);require(!s.done(b),"gate defers before the progress publication");
        require(!s.f.server.ord_prepare_park(s.owner(b)),"deferring owner may sleep in the window");
        require(s.retire(p)==1,"IO retires the predecessor before its progress publication");
        std::puts("ARMED witness gate registered between Done and the progress publication; IO retired first");
        std::fflush(stdout);  // a failing witness _Exits: keep its ARMED line
        // strict5adopt: checked here, while the completer is still held before its progress
        // exchange (which also sees the sleeper flag and rings): only the IO drain can ring yet.
        require(s.f.loops[s.owner(b)].strict_wake_.load(),"IO post-drain backstop MUST ring the sleeper");
        armed=true;
    };
    order::test_strict_before_progress=strict3_free_call;
    s.run(a);
    order::test_strict_before_progress=nullptr;strict3_free_hook={};
    require(armed,"progress window reached");
    s.pump();require(s.done(b),"IO post-drain backstop wakes Free-before-flush waiter");
    std::puts("ARMED strict3gate Free-before-flush IO wake");
}
static void strict3_claim_cycle() {
    Strict3 s;auto& p=s.client();auto& q=s.client();
    auto a=s.write(p,0),b=s.write(q,1);
    s.parse(p,{{"MSET",s.keys[1],"2",s.keys[2],"2"}});
    s.parse(q,{{"MSET",s.keys[0],"2",s.keys[2],"3"}});
    s.pump();
    require(!s.done(a)&&!s.done(b),"two unpublished predecessors and crossing groups ARMED");
    std::puts("ARMED witness cross-group claims scheduled before both predecessors");
    s.run(a);s.run(b);s.pump(128);
    require(s.done(a)&&s.done(b)&&p.rob().at(1).state==OpState::Done&&q.rob().at(1).state==OpState::Done,
            "gate-before-install breaks the cross-group claim cycle");
    std::puts("ARMED strict3gate claim-cycle completes without a decision gate");
}
static void strict3_gate_retiring() {
    Strict3 s; auto& p=s.client(); auto a=s.write(p,0),b=s.write(p,1);
    s.run(a);
    bool armed=false;
    strict3_free_hook=[&] {
        s.op(a).state.store(OpState::Free,order::release);
        // STRICT5POLL: G reads the monotone progress word, not the predecessor's slot, so a
        // performed predecessor stays performed for the predicate through its retirement.
        require(p.rob().flush_id()==a.op_id && s.f.loops[s.owner(b)].strict_gate_ready(b),
                "successful G followed by Free-before-flush ARMED; the predicate stays true");
        armed=true;
    };
    FusedExLoop::test_strict_after_gate_=strict3_free_call;
    s.run(b);
    FusedExLoop::test_strict_after_gate_=nullptr; strict3_free_hook={};
    require(armed && s.done(b),"performed predecessor stays admitted through retirement");
    // Complete the simulated IO retirement normally, including its reply sink.
    s.op(a).state.store(OpState::Done,order::release);
    std::puts("ARMED strict3gate performed predecessor retires after successful G");
}
static void strict3_watch_close() {
    Strict3 s;auto& p=s.client();auto& writer=s.client();
    s.parse(p,{{"WATCH",s.keys[0]}});s.pump();require(s.retire(p)==1,"WATCH registration retires");
    auto write=s.write(writer,0);s.run(write);s.pump();
    require(p.watch_dirty(),"dirty WATCH cleanup ARMED");
    std::puts("ARMED witness dirty WATCH closes with no EXEC reply carrier");
    multi_close_entry(s.f.io,p);
    for(unsigned i=0;i<32;++i) {multi_owner_pass_entry(s.f.io);s.pump();}
    require(s.f.io.pending_multi_cleanups_.empty(),"dirty WATCH close publishes cleanup");
    for(unsigned i=0;i<16;++i)require(!s.f.server.shard(i).has_watches(),"dirty WATCH close releases owners");
    std::puts("ARMED strict3gate dirty WATCH close has no reply carrier");
}
static void strict3_chain() {
    Strict3 s;auto& p=s.client();std::vector<Task> tasks;
    for(unsigned i=0;i<64;++i)tasks.push_back(s.write(p,i%3));
    for(unsigned i=64;i-->1;)s.run(tasks[i]);
    require(!s.done(tasks.back()),"64-write chain ARMED");s.run(tasks[0]);s.pump(80);
    for(auto t:tasks)require(s.done(t),"64-write chain completes on targeted wakes");
    require(s.retire(p)==64,"64-write chain retires");
    std::puts("ARMED strict3gate 64-write chain");
}
#endif
static void strict3gate_all(const std::string& row) {
    require(row=="strict3gate" || row=="strict3gate-mp" || row=="strict3gate-22w" ||
            row=="strict3gate-allow" || row=="strict3gate-waits" || row=="strict3gate-ack" ||
            row=="strict3gate-m" || row=="strict3gate-group" || row=="strict3gate-chain" ||
            row=="strict3gate-snapshot" || row=="strict3gate-exec" || row=="strict3gate-watch" ||
            row=="strict3gate-io-wake" || row=="strict3gate-claim-cycle" ||
            row=="strict3gate-gate-retiring" || row=="strict3gate-watch-close", "known strict3gate witness selector");
    if(row=="strict3gate" || row=="strict3gate-mp")
        for(bool mvcc:{false,true})for(const char* kind:{"MP","MP+overwrite","ISA2","R","S","INCR-reveal"})strict3_mp(kind,mvcc);
    if(row=="strict3gate" || row=="strict3gate-22w")
        for(bool mvcc:{false,true})for(bool incr:{false,true})strict3_22w(incr,mvcc);
    if(row=="strict3gate") {strict3_22w(false,false,true);strict3_model_chains();}
    if(row=="strict3gate" || row=="strict3gate-allow")
        for(const char* kind:{"MP-pipelined","SB-pipelined","LB-pipelined"})strict3_allow(kind,false);
    if(row=="strict3gate")strict3_allow("SB-pipelined",true);
    if(row=="strict3gate" || row=="strict3gate-waits")
        for(bool mvcc:{false,true})for(const char* kind:{"WRC","out-of-band","cross-connection-RYOW","CoRR","SB-waits","IRIW-waits"})strict3_waits(kind,mvcc);
    if(row=="strict3gate" || row=="strict3gate-ack")strict3_ack();
#if TOMO_STRICT_BUILD
    if(row=="strict3gate" || row=="strict3gate-m")strict3_m_gate();
    if(row=="strict3gate" || row=="strict3gate-group")strict3_group();
    if(row=="strict3gate" || row=="strict3gate-chain")strict3_chain();
    if(row=="strict3gate" || row=="strict3gate-snapshot")strict3_snapshot_lb();
    if(row=="strict3gate" || row=="strict3gate-exec")strict3_exec();
    if(row=="strict3gate" || row=="strict3gate-watch")strict3_watch();
    if(row=="strict3gate" || row=="strict3gate-io-wake")strict3_io_wake();
    if(row=="strict3gate" || row=="strict3gate-claim-cycle")strict3_claim_cycle();
    if(row=="strict3gate" || row=="strict3gate-gate-retiring")strict3_gate_retiring();
    if(row=="strict3gate" || row=="strict3gate-watch-close")strict3_watch_close();
#endif
}
