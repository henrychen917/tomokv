#include "../tools/strictorder_support.h"
#include <barrier>
#include <thread>

using namespace strictorder;
static uint64_t fake_now=10000;
static uint64_t fake_clock() { return fake_now; }
struct Wakes {
    unsigned count[128]{};
    Epoch* epoch=nullptr; Stats* stats=nullptr; bool combine=false;
    static void wake(void* p,unsigned id) {
        auto& w=*static_cast<Wakes*>(p); ++w.count[id];
        if (w.combine) w.epoch->kick(false,*w.stats);
    }
};
static void alias_and_counters() {
    Wakes w; Stats s; Epoch e(2,2000,fake_clock,Wakes::wake,&w);
    uint64_t tag=e.begin(0); e.end(0,tag,1,s);
    for (unsigned i=0;i<20;++i) e.kick(true,s);
    check(e.epoch.load()==7 && e.omega.load()==0,"E - Omega = 7 stops aliasing");
    e.complete(0,tag,s); e.kick(true,s);
    check(e.omega.load()==6,"closed old epoch");
    e.kick(true,s); check(e.epoch.load()==8,"advance resumes after closure");
    e.kick(true,s); // epoch 9 aliases epoch 1, whose cumulative counts are equal.
    check(e.epoch.load()==9,"alias epoch reached");
    tag=e.begin(0); e.end(0,tag,1,s); e.kick(true,s);
    check(e.omega.load()<tag,"reused residue remains incomplete");
    e.complete(0,tag,s); e.kick(true,s);
    check(e.omega.load()==e.epoch.load()-1,"quiescent closure");
    // Cumulative uint32 counters can wrap; equality is valid with <2^32 live ops.
    auto slot=e.epoch.load()%8;
    e.io[1].issued[slot].store(UINT32_MAX); e.done[1].done[slot].store(UINT32_MAX);
    { Epoch::Pass p(e,1,s); p.add(); p.add(); p.refused(); e.complete(1,p.tag,s); }
    check(e.io[1].issued[slot].load()==0 && e.done[1].done[slot].load()==0,"counter wrap/refused post");
    e.kick(true,s); check(e.omega.load()==e.epoch.load()-1,"wrapped counter closes");
    std::puts("PASS aliasing, E-Omega=7, cumulative counters, refused post");
}
static void case_b() {
    Wakes w; Stats s; Epoch e(2,2000,fake_clock,Wakes::wake,&w);
    // Active filtering may miss a new IO. Its subsequent tag must see advance.
    auto prior=e.epoch.load(); e.kick(true,s);
    auto t=e.begin(0); check(t>prior && t>e.omega.load(),"Case B after missed active/announce");
    // Completion before the pass seal cannot make an open announce disappear.
    e.complete(0,t,s); e.kick(true,s);
    check(e.omega.load()<t,"announce caps even done > issued");
    e.end(0,t,1,s); e.kick(true,s);
    check(e.omega.load()>=t,"release idle publishes issued");
    // Explicit schedule for E advancing between e0 and the tag reload.
    auto e0=e.epoch.load(); e.io[1].active.store(true,sc);
    e.io[1].announce.store(e0,sc); e.kick(true,s);
    t=e.epoch.load(sc); check(t>e0 && e.omega.load()<e0,"mid-pass E advance");
    e.end(1,t,1,s); e.kick(true,s); check(e.omega.load()<t,"new tag counted in right slot");
    e.complete(1,t,s); e.kick(true,s);
    // Paused e0 load, followed by several advances, then a stale announce.
    e0=e.epoch.load(); e.kick(true,s); e.kick(true,s);
    auto previous=e.omega.load(); e.io[1].announce.store(e0,sc);
    t=e.epoch.load(sc); e.kick(true,s);
    check(e.omega.load()==previous && t>previous,"stale e0 cannot regress Omega");
    e.end(1,t,1,s); e.complete(1,t,s); e.kick(true,s);
    std::puts("PASS Case B, active filtering, pre-seal completion, E advance mid-pass");
}
static void prefix_and_deferred() {
    Wakes w; Stats s; Epoch e(2,2000,fake_clock,Wakes::wake,&w); Prefix m(3);
    auto first=m.reserve(12);
    check(first==1,"prefix reserve");
    m.publish(2,11,s); check(m.value.load()==0 && s.ring_overflows>0,"prefix gap plus overflow");
    DeferredList list; auto t=e.begin(0); e.end(0,t,1,s);
    list.complete_or_defer(e,m,0,t,12,s);
    check(list.size()==1 && !e.m_waiters.any(),"N3 deferral changes only local list");
    check(!list.prepare_park(e,m,1,s) && e.m_waiters.contains(1),"nonempty list prevents fused park");
    e.kick(true,s); check(e.omega.load()<t,"M-deferred completion pins Omega");
    check(m.publish(1,1,s) && m.value.load()==12,"M is consecutive prefix, not completion count");
    e.m_waiters.ring_all(Wakes::wake,&w,s); check(w.count[1]>0,"M advance rings owner");
    check(list.prepare_park(e,m,1,s) && list.empty() && !e.m_waiters.any(),"park recheck drains M");
    e.kick(true,s); check(e.omega.load()>=t,"deferred tag completes exactly once");
    // A decision already published before registration is found by the recheck.
    t=e.begin(0); e.end(0,t,1,s); auto x=m.reserve();
    list.complete_or_defer(e,m,0,t,x,s); m.publish(x,1,s);
    check(list.prepare_park(e,m,1,s),"missed M ring recovered by registration recheck");
    std::puts("PASS prefix holes/overflow, deferred list, M waiter handshake");
}
static void waiter_tick_combine() {
    Wakes w; Stats s; Epoch e(3,2000,fake_clock,Wakes::wake,&w); w.epoch=&e; w.stats=&s;
    auto t=e.begin(0); e.end(0,t,1,s);
    check(e.arm(1,t,s),"waiter must remain held");
    check(e.park_max()==t,"park maximum raised");
    e.complete(0,t,s); e.kick(true,s);
    check(w.count[1],"Omega advance rings waiter");
    e.cancel(1,s);
    check(!e.parked(1) && e.park_max()==0,"IO wake clears/lower maximum");
    auto omega=e.omega.load(); auto old_rings=s.rings;
    // Target is ALREADY covered: N2 must ring with no Omega advance.
    auto open=e.begin(0);
    w.combine=true; e.arm(2,omega,s); w.combine=false;
    check(s.rings>old_rings && s.max_combined==2,"unchanged Omega rings; one extra combined pass");
    e.end(0,open,0,s);
    auto old=e.epoch.load(); fake_now+=2000; e.poll(fake_now,s);
    check(e.epoch.load()>old,"N5 claimed tick carries advance flag");
    check(s.max_combined<=2,"combining bound");
    // Completer kicks cannot run sooner than delta/2 after the prior pass.
    t=e.begin(0); e.end(0,t,1,s); e.arm(1,t,s);
    auto kicks=s.kicks; e.complete(0,t,s);
    check(s.kicks==kicks,"completion kick rate limit");
    e.kick(false,s);
    std::puts("PASS Omega ring every pass, park_max lowering, bounded combining, ticks, kick limit");
}
static void threaded() {
    constexpr unsigned n=4, iterations=20000;
    auto events=std::make_unique<Event[]>(n); Epoch e(n,2000,ns,wake_event,events.get());
    std::barrier start(n); std::vector<std::thread> ts;
    for (unsigned id=0;id<n;++id) ts.emplace_back([&,id] {
        Stats s; start.arrive_and_wait();
        for (unsigned i=0;i<iterations;++i) {
            uint64_t tag;
            { Epoch::Pass p(e,id,s); tag=p.tag; p.add(); if (i%2) e.complete(id,tag,s); }
            if (!(i%2)) e.complete(id,tag,s);
            if (i%3==0) e.kick(true,s);
            else e.poll(ns(),s);
        }
    });
    for (auto& t:ts) t.join();
    Stats s; e.kick(true,s); e.kick(true,s);
    check(e.omega.load()==e.epoch.load()-1,"threaded quiescence");
    for (unsigned i=0;i<n;++i) for (unsigned j=0;j<8;++j)
        check(e.io[i].issued[j].load()==e.done[i].done[j].load(),"threaded issued == done");
    std::puts("PASS 80000 concurrent passes and owner completions");
}
int main() { alias_and_counters(); case_b(); prefix_and_deferred(); waiter_tick_combine(); threaded(); }
