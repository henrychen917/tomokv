// Reuse B1's in-memory workers and ordered parser. No listener or worker
// loop. The IO selects the gate, arms the F2 threshold and serves the FIFO.
#define main b1_walk_main
#include "v13_b1_walk.cc"
#undef main
using namespace tomo;

static void schedule(std::string_view event, bool r7) {
    test = "b3";
    reordered = r7;
    auto f = std::make_unique<CoreConcurrencyTest>();
    auto& s = f->srv;
    auto& io = f->io;
    const bool native = event == "native";
    if (native) {
        // B1 built the workers without a listener. Replace only the unused
        // eventfd issuer so the real async WB path can issue its first SQE.
        std::destroy_at(&io.ring_);
        std::construct_at(&io.ring_);  // independent issuer without a boot reservation
        g_ring_epoll_mode = false;
        assert(io.ring_.init(8));
    }
    auto& src = *io.self_;
    auto& dst = s.thread(1);
    auto* row = s.wb_group_thread(0);
    wblat::Binding bind(row);
    io.wb_group_bind();
    io.wb_group_poll();
    int fd[2];
    assert(!socketpair(AF_UNIX, SOCK_NONBLOCK|SOCK_STREAM, 0, fd));
    auto& c = f->add();
    c.replace_fd(fd[0]);
    io.wb_group_attach(c);
    std::string key;
    for (unsigned i = 0; i < 10000; ++i) {
        key = "reply" + std::to_string(i);
        auto shard = s.router().shard_of(FlatStore::hash_key(Slice(key.data(),key.size())));
        if (s.worker_of_shard(shard) == dst.id()) break;
    }
    const auto shard = s.router().shard_of(FlatStore::hash_key(Slice(key.data(),key.size())));
    assert(s.worker_of_shard(shard) == 1);
    auto& costs = *s.reorder_learning();
    cost::Ticket t;
    t.threshold = 100; t.elapsed = 1; t.io = 0; t.generation = costs.generation();
    t.cell = command_lookup(Slice("GET"))->id * cost::widths + std::bit_width(key.size());
    assert(!costs.complete(1,t,1) && !costs.workers[1].table.late(t.cell));

    // Leave exactly one post for two same-owner GETs. The refused final
    // frame must stay in the same group while its predecessor becomes ready.
    const auto cap = dst.task_free_slots(0);
    assert(cap>1);
    for (unsigned i=1; i<cap; ++i)
        assert(dst.post_task_quiet(0,{nullptr,i,0,nullptr},src.sig()));
    append(c, "GET " + key + "\r\n", 2);
    {
        PassRequestWindow w;
        f->walk();
        assert(c.capacity_wait() && c.rob().in_flight()==1 && !dst.task_free_slots(0));
        assert(pass_requests_local->paused.at(&c).room.owner==1);
        assert(dst.task_line().interests[0].wanted.load()==1);
    }
    auto& op=c.rob().at(0);
    assert(op.wb_class!=wblat::Heavy);
    op.direct=nullptr; op.direct_cap=op.direct_len=0;
    op.sink().append("+A\r\n",4);
    op.state.store(OpState::Done);
    io.enqueue_serve(&c);
    auto& slow=s.wb_group_thread(1)->slow;
    auto executor=std::make_unique<FusedExLoop>();
    executor->srv_=&s; executor->self_=&dst;
    executor->refresh_live_config();
    auto& sweep=*s.fused_drain_budget(1).sweep;
    FusedExLoop::RoundHooks hooks{*executor,sweep,false};
    rounds::Visit visit;
    visit.capture(event=="expiry" ? 1 : cap);
    visit.start(1000000);
    const auto origin=now_ns();
    auto* prediction=hooks.short_visit(0,visit,origin);
    assert(prediction && prediction->stamp());
    auto serve=[&] {
        io.wb_group_poll();
        if (native) {
            if (r7) io.strict_serve<false,false,true>();
            else wb_rule::Phase2::serve<false,false,IoLoop,true>(io);
        } else if (r7) io.strict_serve<false,true,true>();
        else wb_rule::Phase2::serve<false,true,IoLoop,true>(io);
    };
    char bytes[8];
    if (event=="refused-long") {
        wblat::SlowScope owner(s.wb_group_thread(1),true,[]{});
        serve();
        assert(!row->counters[wblat::Holds]);
    } else {
        serve();
        assert(c.wb_wait_active() && c.serve_pending() && !c.wb_dormant() && !c.rob().flush_id());
        const auto until=s.idle_deadlines(0).next();
        assert(until==origin+visit.allowance);
        {
            PassRequestWindow w;
            f->retry();
            serve();
            assert(s.idle_deadlines(0).next()==until && c.wb_wait_active());
        }
        assert(recv(fd[1],bytes,sizeof bytes,0)==-1 && errno==EAGAIN);
        if (event=="transfer") {
            io.wb_group_detach(c);
            assert(row->room.empty() && s.idle_deadlines(0).next()==UINT64_MAX);
            io.wb_group_attach(c);
        } else if (event=="long" || native) { wblat::SlowScope pulse(s.wb_group_thread(1),true,[]{}); }
        else if (event=="expiry") {
            while (now_ns() <= until) usleep(1000);
            assert(s.idle_deadlines(0).service(now_ns())==1);
        } else if (event=="refill") {
            // Physical space was taken by another post before F2's release.
            Task task;
            assert(dst.task_line().pop_unretired(0,task));
            assert(dst.post_task_quiet(0,{nullptr,cap,0,nullptr},src.sig()));
            src.set_ring(&io.ring_);
            src.arm_blocked();
            wblat::SlowWait interested(row,s.idle_stats(0),0);
            assert(!row->busy_changed() && src.ring()==&io.ring_);
            assert(!io.ring_.submit_and_wait_ns(1,0));
            prediction->end();
            dst.retire_task(0);
            assert(!src.task_room_changed());
            []<class T>(T& h) {
                if constexpr (requires { h.wake_visit_end(0); }) h.wake_visit_end(0);
            }(hooks);
            assert(io.ring_.submit_and_wait_ns(1,0)==1);
            src.clear_blocked();
            src.set_ring(nullptr);
        } else if (event=="space") {
            Task task;
            assert(dst.task_line().pop_unretired(0,task));
            dst.retire_task(0);
            assert(src.task_room_changed());
        } else if (event=="pause") io.climon_armed_cached_=Server::kClimonPause;
        else if (event=="seal") io.pubsub_sealed_=c.id();
        else if (event=="eof") io.deferred_timers_.push_back(
            {&c,0,0,0,{},IoLoop::DeferredTimerKind::ReceiveFin});
        else if (event=="barrier") c.barrier_acquire(BarrierOwner::Wait);
        else if (event=="credit") c.set_atomic_backpressure(true);
        else if (event=="push") assert(io.wb_.defer_oob(c,">0\r\n",4));
        else if (event=="stale") {
            slow.visit.end();
            assert(slow.visit.begin(0,origin,visit.allowance,0,origin));
        } else if (event=="controls") ++pass_requests_local->paused.at(&c).room.controls;
        else if (event=="hint") costs.workers[0].hints.publish(1,t.cell,costs.generation(),false);
        else std::abort();
        serve();
    }
    assert(c.rob().quiesced() && !c.wb_wait_active() && row->room.empty());
    assert(s.idle_deadlines(0).next()==UINT64_MAX);
    const std::string expected = event=="push" ? "+A\r\n>0\r\n" : "+A\r\n";
    if (native) {
        assert(row->counters[wblat::EarlySubmits]==1 && !io.ring_.sq_ready() && c.send_inflight());
        // The peer must become readable with no intervening enter, later
        // completion, park, poll sweep or rescue submission by the issuer.
        pollfd peer{fd[1],POLLIN,0};
        assert(poll(&peer,1,1000)==1 && (peer.revents & POLLIN));
    }
    const auto n=recv(fd[1],bytes,sizeof bytes,0);
    assert(n==ssize_t(expected.size()) && !std::memcmp(bytes,expected.data(),n));
    if (native) {
        if (!io_uring_cq_ready(io.ring_.raw()))
            assert(io.ring_.submit_and_wait_ns(1,1000000000)>=0);
        io.ring_.for_each_cqe([&](io_uring_cqe* cqe) {
            assert(cqe->res==n && io.wb_.on_send_complete(c,cqe->res));
        });
        assert(!c.send_inflight() && c.nothing_to_write());
    }
    assert(row->counters[wblat::RoomReleases]==(event!="refused-long") && !row->held_replies);
    if (event=="expiry") assert(row->counters[wblat::DeadlineLateNs]>0);
    prediction->end();
    io.deferred_timers_.clear();
    io.capacity_wait_forget(&c);
    io.wb_group_detach(c);
    io.wb_.teardown(c);
    c.replace_fd(-1);
    close(fd[0]); close(fd[1]);
    executor->self_=nullptr;
    std::printf("PASS %s %.*s\n",r7?"R7":"ordinary",int(event.size()),event.data());
}
int main(int argc,char** argv) {
    assert(argc>=2 && command_registry_init(false));
    schedule(argv[1],argc==3);
}
