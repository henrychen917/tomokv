// Correctness instrument for the actual strict server plumbing; no network or rates.
#include "src/core/order_watermark.h"
#include "src/exec/op.h"
#include "src/net/conn.h"
#include "src/cmd/command.h"
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <sched.h>
#include <string>
#include <thread>
using namespace tomo;
using namespace tomo::order;
static void check(bool yes, const char* witness) {
    if (!yes) { std::fprintf(stderr, "FAIL witness: %s\n", witness); std::exit(2); }
}
static std::vector<unsigned> cpus{0,8,16,24,32,40,48,56};
static void pin(unsigned cpu) {
    cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set);
    check(sched_setaffinity(0, sizeof(set), &set) == 0, "affinity");
}
struct Events {
    std::atomic<uint64_t> wakes[kThreads]{};
    static void wake(void* p, unsigned, unsigned target) {
        static_cast<Events*>(p)->wakes[target].fetch_add(1, sc);
    }
};
static void prefix() {
    std::atomic<uint64_t> seq{0}, m{0}; Prefix p(seq,m,3,true);
    const auto a=p.reserve(), b=p.reserve();
    check(a==1 && b==2,"M consecutive reservations");
    p.publish(a);
    check(m==1,"COUNT_M: closed first bracket must advance past open younger bracket");
    p.publish(b); check(m==2,"M quiescence");
    const auto first=p.reserve(32);
    for (unsigned i=1;i<32;++i) p.mark(first+i);
    p.advance(); check(m==2,"overflow must not cover a hole");
    p.publish(first); check(m==34,"cold overflow joins ring prefix");
    check(p.overflows>0,"overflow ARMED");
    // Boot recovery starts both allocator and safe cut above all replayed ranks.
    seq.store(1000000); m.store(1000000);
    const auto restored=p.reserve(); check(restored==1000001,"restored M allocator");
    p.publish(restored); check(m==restored,"restored M ring cannot match stale slots");
    std::puts("ARMED T3 prefix M overlapping brackets, small ring overflow, recovery floor");
}
// This standalone fixture never creates MULTI session state.
namespace tomo {
void multi_session_destroy(MultiSession* session) { check(!session, "no MULTI fixture state"); }
void cmd_xshard_only(Shard&, Op&) { std::abort(); }
void cmd_xshard_only_notify(Shard&, Op&) { std::abort(); }
}
static void publication_witness() {
    Client c(-1);
    check(c.strict_last_nb()==none && c.strict_progress()==0,"accept clears Client strict tail");
    check(c.strict_sleepers(0)==0 && c.strict_sleepers(1)==0,"accept clears the sleeper registrations");
    auto& rob=c.rob();
    CommandSpec set("SET",1,-1,CmdFlags::Write,nullptr,0,0,0);
    CommandSpec get("GET",1,-1,0,nullptr,0,0,0);
    CommandSpec pfcount("PFCOUNT",1,-1,CmdFlags::SnapshotWrite,nullptr,0,0,0);
    CommandSpec ro("EVAL_RO",1,-1,CmdFlags::ScriptRoute,nullptr,0,0,0);
    CommandSpec eval("EVAL",1,-1,CmdFlags::ScriptRoute,nullptr,0,0,0);
    auto publish=[&](const CommandSpec& spec,bool barrier=false) -> Op& {
        Op* op=rob.acquire();check(op,"ROB slot acquired");op->spec=&spec;
        publish_nb(c,*op,barrier);rob.publish();return *op;
    };
    Op& first=publish(set);
    check(first.ord_prev==none && first.ord_flags==NB && c.strict_last_nb()==0,"first id zero is a valid NB");
    Op& read=publish(get);check(read.ord_flags==0 && c.strict_last_nb()==0,"read does not link");
    Op& barrier=publish(set,true);
    check(barrier.ord_flags==Barrier && c.strict_last_nb()==0,"interleaved barrier does not replace NB head");
    Op& second=publish(set);check(second.ord_prev==0 && c.strict_last_nb()==3,"live NB predecessor skips reads and barriers");
    Op* refused=rob.acquire();check(refused,"refusal slot");refused->spec=&set;
    auto saved=publish_nb(c,*refused);rob.publish();
    check(refused->ord_prev==3 && c.strict_last_nb()==4,"refused post window ARMED");
    rollback_nb(c,*refused,saved);rob.unpublish();
    check(c.strict_last_nb()==3 && refused->ord_prev==none && refused->ord_flags==0,"refused post restores exact saved head");
    Op& retry=publish(eval);check(retry.ord_prev==3 && c.strict_last_nb()==4,"retry links original predecessor");
    publish(pfcount);publish(ro);check(c.strict_last_nb()==4,"PFCOUNT and RO script are not NB");
    for (uint64_t i=rob.flush_id();i<rob.dispatch_id();++i) rob.at(i).state.store(OpState::Done,release);
    check(rob.drain([](Op&){})==7,"retire first prefix");
    Op& fresh=publish(set);check(fresh.ord_prev==none,"retired predecessor is none");
    fresh.state.store(OpState::Done,release);rob.drain([](Op&){});
    Op& odd=publish(set);odd.state.store(OpState::Done,release);rob.drain([](Op&){});
    // More than two complete ROB revolutions. Keep two writes live in each
    // round and distinguish ids from slot indexes at each 63 -> 0 boundary.
    bool wrapped=false;
    for (unsigned round=0;round<100;++round) {
        auto id=rob.dispatch_id();Op& a=publish(set);Op& b=publish(set);
        wrapped |= (id & 63)==63;
        check(a.ord_prev==none && b.ord_prev==id,"ROB wrap uses generation id, not slot");
        a.state.store(OpState::Done,release);b.state.store(OpState::Done,release);
        check(rob.drain([](Op&){})==2,"wrapped prefix retires");
    }
    check(wrapped,"unretired predecessor across slot 63 to 0 ARMED");
    Op op;op.ord_record_x(7);op.ord_record_x(3);check(op.ord_x==7,"precise X max");
    op.ord_prev=42;op.ord_flags=NB;op.reset();
    check(op.ord_prev==none && op.ord_x==0 && op.ord_flags==0 && op.ord_dispatch_us==0,"Op reset clears strict tail");
    std::puts("ARMED IOP publication normal, rollback, barrier, classification, retirement, ROB wrap and reset");
}
static void units() {
    prefix();
    std::atomic<uint64_t> m{0};MWaiters waiters;Events events;
    check(waiters.arm(1,5,m),"M wait ARMED");
    check(!waiters.prepare_park(1,m),"uncovered M target permits sleep");
    m.store(5,sc);waiters.each([&](unsigned id){Events::wake(&events,0,id);});
    check(events.wakes[1]==1 && waiters.prepare_park(1,m),"advance after registration wakes and refuses park");
    check(!waiters.prepare_park(1,m),"covered target disarmed by owner");
    check(!waiters.arm(1,5,m),"advance before registration caught by recheck");
    check(waiters.arm(1,9,m) && waiters.arm(1,7,m),"multiple consumers retain earliest M target");
    m.store(7,sc);check(waiters.ready(1,m),"earliest target releases owner recheck");
    check(waiters.arm(1,9,m),"later consumer rearms after wake");
    m.store(9,sc);check(waiters.prepare_park(1,m),"park-side registration recheck catches earlier advance");
    std::puts("ARMED prefix-M wait registration, target coalescing and park recheck");
    publication_witness();
}
static void stress(uint64_t completions) {
    constexpr unsigned n=8,batch=64; const uint64_t rounds=(completions+n*batch-1)/(n*batch);
    std::atomic<uint64_t> seq{0},m{0};Prefix prefix(seq,m,14,true);MWaiters waiters;
    Events events;std::array<std::array<uint64_t,batch>,n> tags{};
    std::barrier sync(n);std::vector<std::thread> workers;
    for (unsigned id=0;id<n;++id) workers.emplace_back([&,id] {
        pin(cpus.at(id));
        for (uint64_t round=0;round<rounds;++round) {
            check(unsigned(sched_getcpu())==cpus.at(id),"test worker affinity changed externally");
            for (unsigned j=0;j<batch;++j) tags[id][j]=prefix.reserve();
            const auto wakes=events.wakes[id].load();bool armed=false;
            if (!(round&1)) { armed=waiters.arm(id,tags[id][batch-1],m);check(armed,"M waiter ARMED before publication"); }
            sync.arrive_and_wait();
            if (round&1) armed=waiters.arm(id,tags[id][batch-1],m);
            const auto source=(id+1)%n;
            for (unsigned j=batch;j--;) {
                const auto ticket=tags[source][j];check(m.load(sc)<ticket,"M never covers unpublished remote ticket");
                if(prefix.publish(ticket)) waiters.each([&](unsigned to){Events::wake(&events,id,to);});
            }
            sync.arrive_and_wait();
            check(unsigned(sched_getcpu())==cpus.at(id),"test worker left assigned CCX");
            check(m==seq,"NO_FENCE: quiescent prefix must advance");
            check(!armed || events.wakes[id]>wakes,"M registration race has no lost wake");
            waiters.disarm(id);sync.arrive_and_wait();
        }
    });
    for(auto& worker:workers)worker.join();
    check(m==rounds*n*batch,"all commit publications covered");
    std::printf("PASS cross-CCX M publications=%llu\n",(unsigned long long)m.load());
}
// Adjacent slot stores racing their scans, without an intervening synchronization.
// Barrier calls only delimit windows, never order the two completers inside one.
static void fence_litmus(uint64_t rounds) {
    std::atomic<uint64_t> seq{0},m{0}; Prefix p(seq,m,3); std::barrier sync(2);
    std::atomic<uint64_t> failures{0};
    std::thread peer([&] { pin(cpus.at(1)); for (uint64_t i=0;i<rounds;++i) {
        if (!(i&1023)) check(unsigned(sched_getcpu())==cpus.at(1),"litmus peer affinity changed externally");
        sync.arrive_and_wait(); p.publish(i*2+2); sync.arrive_and_wait(); sync.arrive_and_wait();
    }});
    pin(cpus.at(0));
    for (uint64_t i=0;i<rounds;++i) {
        if (!(i&1023)) check(unsigned(sched_getcpu())==cpus.at(0),"litmus main affinity changed externally");
        seq.store(i*2+2,relaxed); sync.arrive_and_wait(); p.publish(i*2+1); sync.arrive_and_wait();
        if (m.load(sc)!=i*2+2) { ++failures; p.advance(); }
        sync.arrive_and_wait();
    }
    peer.join();
    std::printf("ring/advance litmus windows=%llu lost_advances=%llu\n",
        (unsigned long long)rounds,(unsigned long long)failures.load());
    check(failures==0,"NO_FENCE: completed consecutive slots stranded after quiescence");
}
int main(int argc,char** argv) {
    if (const char* raw=std::getenv("TOMO_ORDER_TEST_CPUS")) {
        cpus.clear(); std::string list(raw); size_t offset=0;
        while (offset<list.size()) {
            size_t end=list.find(',',offset);
            cpus.push_back(std::stoul(list.substr(offset,end-offset)));
            if (end==std::string::npos) break; offset=end+1;
        }
        check(cpus.size()>=8,"eight leased test CPUs required");
    }
    std::printf("test CPUs:"); for (auto cpu:cpus) std::printf(" %u",cpu); std::puts("");
    const std::string mode=argc>1?argv[1]:"unit";
    uint64_t count=argc>2?std::strtoull(argv[2],nullptr,10):10000000;
    if (mode=="stress") stress(count);
    else if (mode=="fence") fence_litmus(count);
    else if (mode=="publication") publication_witness();
    else units();
    std::puts("PASS order-watermark");
}
