// The existing S4 source must be armed before a ready prefix can wait.
// Use the production clocks, class transition and both kernel wait APIs.
#include "src/core/idle_policy.h"
#include "src/core/wblat.h"
#include "src/core/signal.h"
#include "src/net/epoll.h"
#include "src/net/uring.h"
#include <cassert>
#include <thread>
#include <fstream>
#include <string>
using namespace tomo;
void tomo::multi_session_destroy(MultiSession* p) { assert(!p); }
static void publish(Client& c) {
    auto* op = c.rob().acquire<false>();
    assert(op);
    c.rob().publish();
    op->state.store(OpState::Done);
}
template<class Row> static void schedules(Row* rows) {
    IdleDeadlines idle;
    auto& q = rows[0].room;
    auto& a = rows[1].slow.visit;
    auto& b = rows[2].slow.visit;
    unsigned wakes = 0;
    q.bind(idle, &wakes, [](void* p) { ++*static_cast<unsigned*>(p); });
    Client first(-1), second(-1);
    publish(first); publish(second);
    // now+remainder wins, then origin+budget wins on the second owner.
    a.begin(0, 100, 90, 60, 110);
    b.begin(0, 100, 30, 0, 120);
    assert(!q.keep(first, 1, a, 1, 115));
    assert(q.keep(first, 1, a, 0, 115));
    assert(idle.next()==140 && wakes==1);
    const auto old = q.generation;
    assert(q.keep(first, 1, a, 0, 120) && q.generation==old && idle.next()==140);
    assert(q.keep(second, 2, b, 0, 120));
    assert(idle.next()==130 && wakes==2 && q.generation!=old);
    assert(!idle.cancel(IdleDeadlines::ShortVisit, old));
    assert(!idle.service(129) && idle.service(130)==1);
    assert(!q.keep(second, 2, b, 0, 130));
    assert(q.keep(first, 1, a, 0, 131) && idle.next()==140);
    assert(idle.service(140)==1 && !q.keep(first,1,a,0,140));
    assert(q.empty() && idle.next()==UINT64_MAX);
    puts("PASS earlier deadline, repeat refusal, stale cancellation, two expiries");

    // Space, changed visit, class pulse, a longer prediction after the first
    // ready reply, movement and a lost arm must never start a new wait.
    a.begin(0, 200, 50, 0, 200);
    assert(q.keep(first,1,a,0,201));
    a.end();
    assert(q.changed() && !q.keep(first,1,a,0,202));
    a.begin(0, 210, 50, 0, 210);
    assert(q.keep(first,1,a,0,211));
    a.end();
    a.begin(0, 212, 100, 0, 212);
    assert(!q.keep(first,1,a,0,213));
    assert(q.keep(first,1,a,0,214));
    publish(first);
    assert(!q.keep(first,1,a,0,215));
    assert(q.keep(first,1,a,0,216));
    { wblat::SlowScope step(&rows[1],true,[]{}); }
    assert(!q.keep(first,1,a,0,217));
    a.begin(0,220,50,0,220);
    assert(q.keep(first,1,a,0,221));
    rows[0].attach(first,0);
    rows[0].detach(first);
    assert(q.empty() && idle.next()==UINT64_MAX);
    assert(idle.arm(IdleDeadlines::ShortVisit,q.generation+1,400,
                    [](void*,uint64_t){},nullptr,[]{}));
    assert(!q.keep(first,1,a,0,222) && idle.next()==400 && q.empty());
    a.end();
    a.begin(0,UINT64_MAX-5,10,0,UINT64_MAX-4);
    assert(!q.keep(first,1,a,0,UINT64_MAX-3));
    a.begin(0,300,20,21,300);
    assert(!q.keep(first,1,a,0,300));
    puts("PASS space, generation, growing prefix, cost pulse, transfer, failed arm, invalid bounds");
}
template<class Row> static void wake(bool epoll, bool change) {
    g_ring_epoll_mode = epoll;
    Ring target;
    EpollSet set;
    assert(target.init(8));
    if (epoll) assert(set.init() && set.add(target.wake_fd(),EPOLLIN,ur_tag(UrKind::Wake,nullptr)));
    IdleDeadlines idle;
    Row rows[2];
    for (auto& row:rows) { row.threads=rows; row.nthreads=2; }
    auto& q=rows[0].room;
    auto& visit=rows[1].slow.visit;
    Client c(-1);
    publish(c);
    q.bind(idle,&target,[](void* p) { static_cast<Ring*>(p)->interrupt(); });
    const auto start=now_ns();
    constexpr uint64_t second=1000000000;
    visit.begin(0,start,second,0,start);
    // Insert from an external publisher only while the IO is in the
    // kernel. The IO does not inspect its queue until that producer joins.
    auto interrupt = [&] {
        assert(q.keep(c,1,visit,0,now_ns()));
    };
    auto wait = [&] {
        if (epoll) return set.wait_ns(second) == 1;
        return target.submit_and_wait_ns(1,second) >= 0 && io_uring_cq_ready(target.raw());
    };
    if (change) {
        interrupt();
        assert(wait());
        target.for_each_cqe([](io_uring_cqe*){});
        if (epoll) target.drain_wake_fd();
    }
    IdleStats stats;
    wblat::SlowWait interested(&rows[0],stats,0);
    const auto stat="/proc/self/task/"+std::to_string(gettid())+"/stat";
    std::atomic<bool> waiting=false;
    std::thread other([&] {
        // Wait for the target's actual kernel sleep. A racing publication
        // before entry or a timeout followed by join must fail this test.
        for (;;) {
            assert(now_ns()<start+second);
            if (!waiting.load()) continue;
            std::string status;
            assert(std::getline(std::ifstream(stat),status));
            if (status.at(status.rfind(')')+2)=='S') break;
        }
        assert(waiting.load());
        if (change) {
            wblat::SlowScope promoted(&rows[1],true,[&] {
                assert(rows[0].routes.waiting_on[0].load() & 2);
                target.interrupt();
            });
        } else interrupt();
    });
    waiting.store(true);
    const auto woke=wait();
    waiting.store(false);
    other.join();
    assert(woke && now_ns()<idle.next());
    if (change) assert(q.changed() && !q.keep(c,1,visit,0,now_ns()));
    else assert(q.cancel(c));
    assert(idle.next()==UINT64_MAX);
    std::printf("PASS %s %s kernel wake\n",epoll?"epoll":"uring",change?"promotion":"arm");
}
template<class Row> static int run() {
    if constexpr (requires(Row& row) { row.room; row.slow.visit; }) {
        Row rows[3];
        schedules(rows);
        for (bool ep:{true,false}) for (bool change:{false,true}) wake<Row>(ep,change);
        return 0;
    } else {
        puts("FAIL no short-visit publication or B3 subscription on the base");
        return 1;
    }
}
int main() { return run<wblat::Thread>(); }
