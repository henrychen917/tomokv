// The production controller under a scripted schedule (tests/v13_c3_world.h). Virtual clock, no sockets, no
// kernel timer. Which worker gives what to whom, when it is sure, what an attempt costs, and what two threads do
// to each other.
#include "src/core/pull.h"
#include <cassert>
#include <cstdio>
#include <numeric>
#include <thread>
#include <barrier>

using namespace tomo;
using namespace tomo::pull;
#include "v13_c3_world.h"
using namespace tomo::pull_test;

// Three workers in all six orders: one has all its work in one shard, one has work in both of its shards, one
// sleeps. The work that can be shared out goes to the sleeper, a shard of it; the indivisible work stays where it
// is. Nobody is woken for the comparing.
static void permutations() {
    unsigned p[] = {0,1,2};
    do {
        auto [loser, useful, taker] = p;
        World w(3);
        w.idle(taker);
        unsigned passes = 0;
        for (unsigned i=0; i<100000 && w.attempts.empty(); ++i, ++passes) {
            w.time += w.dt;
            w.demand(loser,1,loser);
            w.demand(useful,2);
        }
        assert(w.attempts.size()==1 && w.attempts[0].from==useful && w.attempts[0].to==taker &&
               w.owner(w.attempts[0].sid)==useful && w.attempts[0].idle);
        // Not before a gather of intervals has agreed.
        assert(passes > rounds::width);
        assert(!w.ctl.counts(taker).notices && !std::accumulate(w.bells.begin(),w.bells.end(),0u));
        w.finish(true);
        assert(w.owner(w.attempts[0].sid)==taker && w.ctl.counts(taker).moves==1 &&
               w.ctl.counts(taker).to_idle==1 && !w.ctl.counts(taker).to_busy);
        // Both have one loaded shard now, and the third has its one: nothing more moves.
        for (unsigned i=0; i<20000; ++i) {
            w.time += w.dt;
            w.demand(loser,1,loser);
            w.demand(useful,4);
            w.demand(taker,4);
        }
        assert(w.attempts.size()==1);
    } while (std::next_permutation(p,p+3));
    puts("ok all 6 orders: divisible work goes to the sleeper, a worker's one loaded shard stays");
}

// What a gather knows is of one placement. A changed route of either worker or a changed topology begins it anew.
static void changes() {
    unsigned plain = 0;
    for (unsigned edge=0; edge<4; ++edge) {
        World w(2);
        w.idle(1);
        unsigned passes = 0;
        for (; passes<100000 && w.attempts.empty(); ++passes) {
            if (edge && passes == rounds::width/2) {
                if (edge == 1) ++w.s[0].route;
                if (edge == 2) ++w.s[1].route;
                if (edge == 3) ++w.shape;
            }
            w.time += w.dt;
            w.demand(0,2);
        }
        assert(w.attempts.size()==1);
        // After the change a whole gather has to agree again.
        if (!edge) plain = passes;
        else assert(passes > rounds::width/2 + rounds::width && passes > plain);
    }
    printf("ok a route or the topology changes: the gather begins anew (first decision after %u passes)\n",plain);
}

// Everybody alike: nothing moves, nobody is woken, and no comparison begins.
static void even() {
    for (unsigned n : {2u,8u,64u}) {
        World w(n);
        for (unsigned i=0; i<8192; ++i) {
            w.time += w.dt;
            for (unsigned id=0; id<n; ++id) w.demand(id,4);
        }
        uint64_t begun = 0, lines = 0;
        for (unsigned id=0; id<n; ++id) {
            begun += w.ctl.counts(id).levels;
            lines += w.ctl.counts(id).probes;
        }
        assert(w.attempts.empty() && !std::accumulate(w.bells.begin(),w.bells.end(),0u));
        // The first look meets workers that have not worked yet, and they seem free for a gather of openings. After that
        // nobody waits longer than anybody else, and no comparison even begins.
        assert(begun <= n * rounds::width);
        // Looking takes no time in this world, so each of the 11 lengths looks at the end of every pass. Everybody's line is
        // read once in a gather of openings: the cost of an opening does not grow with the number of workers.
        assert(lines <= n * ((n-1) * (11*8192/rounds::width + 1) + rounds::width));
        printf("ok %u workers alike: no move, %.1f comparisons and %.0f lines read per worker in 8192 passes\n",n,
               double(begun)/n,double(lines)/n);
    }
}

// An attempt that is given up leaves its cost for the next one to earn, once. However often it fails, the price is
// what a move costs plus the last failure: no doubling, and the pair is never locked out (BAL.3).
static void refused() {
    World w(2);
    w.idle(1);
    uint64_t first = 0, most = 0;
    unsigned before = 0;
    for (unsigned step=0; step<60000; ++step) {
        w.time += w.dt;
        w.demand(0,2);
        if (w.attempts.size() == before) continue;
        before = unsigned(w.attempts.size());
        const auto& p = w.attempts.back();
        assert(p.from==0 && p.to==1);
        if (!first) first = p.price;
        most = std::max(most,p.price);
        w.finish(false);
    }
    const auto& c = w.ctl.counts(1);
    printf("lifts=%zu first_price=%llu highest=%llu\n",w.attempts.size(),(unsigned long long)first,
           (unsigned long long)most);
    // It goes on trying, ever more seldom (what makes a move fail may last, and an attempt takes every worker
    // through a round), and it is never locked out.
    assert(w.attempts.size() >= 6 && w.attempts.size() <= 100 && c.refusals == w.attempts.size() && !c.moves);
    // The cold price, and one failure: sealed for one step, four commands held for a step each, no more.
    assert(most <= first + 6*w.dt);
    // And then it moves, with the failure paid.
    for (unsigned step=0; step<200000 && w.attempts.size()==before; ++step) {
        w.time += w.dt;
        w.demand(0,2);
    }
    assert(w.attempts.size()==before+1);
    w.finish(true);
    assert(c.moves==1 && w.owner(w.attempts.back().sid)==1);
    puts("ok 60000 passes of failures: the price never exceeds the cost and the last failure, then it moves");
}

// A move that is undone before it has paid for itself pays what the way there has not earned yet.
static void undone() {
    World w(2);
    w.idle(1);
    for (unsigned i=0; i<4096 && w.attempts.empty(); ++i) {
        w.time += w.dt;
        w.demand(0,2);
    }
    assert(w.attempts.size()==1);
    const auto there = w.attempts[0];
    w.finish(true);
    // Now the taker has all the work, in the shard it got and in its own two: one of them goes back.
    for (unsigned i=0; i<20000 && w.attempts.size()==1; ++i) {
        w.time += w.dt;
        w.demand(1,2);
        w.idle(0,false);
    }
    if (w.attempts.size()!=2 || w.attempts[1].from!=1 || w.attempts[1].to!=0) {
        const auto& c1 = w.ctl.counts(1);
        printf("undone: attempts=%zu from=%u to=%u begun=%llu unsure=%llu unpaid=%llu paid=%llu looks=%llu\n",
               w.attempts.size(),w.attempts.back().from,w.attempts.back().to,(unsigned long long)c1.levels.load(),
               (unsigned long long)c1.unsure.load(),(unsigned long long)c1.unpaid.load(),
               (unsigned long long)c1.candidates.load(),(unsigned long long)c1.probes.load());
    }
    assert(w.attempts.size()==2 && w.attempts[1].from==1 && w.attempts[1].to==0);
    printf("ok there for %llu, back for %llu (unearned part of the last price: %llu)\n",
           (unsigned long long)there.price,(unsigned long long)w.attempts[1].price,
           (unsigned long long)w.ctl.counts(1).price_unearned.load());
    assert(w.attempts[1].gain >= 2*w.attempts[1].price);
}

// Connections (client-lb 1): a worker with all the owner work and its share of the connections gives connections to
// the one that has less to do. The decision goes to the taker, which begins the move; it is rung once for it.
static void connections() {
    World w(2,true);
    w.idle(1);
    for (unsigned i=0; i<100000 && w.attempts.empty(); ++i) {
        w.time += w.dt;
        w.demand(0,2,0);  // all owner work in one shard: no shard can leave, connections can
        if (w.ctl.ready(1)) w.idle(1);
    }
    assert(w.attempts.size()==1 && w.attempts[0].client && w.attempts[0].count>=1 && w.attempts[0].from==0 &&
           w.attempts[0].to==1 && w.bells[1]==1 && w.ctl.counts(0).notices==1 && w.ctl.counts(1).visits==1);
    assert(w.connections(0)+w.connections(1)==8 && w.connections(1)==4+w.attempts[0].count &&
           w.ctl.counts(1).clients==w.attempts[0].count && !w.ctl.ready(1));
    // The one that got them serves them now; it has no more owner work than before, and gives nothing back.
    const auto moved = w.attempts.size();
    for (unsigned i=0; i<20000; ++i) {
        w.time += w.dt;
        w.demand(0,2,0);
        w.demand(1,64);
        if (w.ctl.ready(1)) w.idle(1);
        if (w.ctl.ready(0)) w.idle(0);
    }
    for (size_t k=moved; k<w.attempts.size(); ++k) assert(w.attempts[k].from==0);
    // The owner work of worker 0 weighs as much as reading and answering all eight, so all of its own have to go.
    assert(!w.connections(0));
    printf("ok connections: %u left at first, %llu of 4 in all; none came back\n",w.attempts[0].count,
           (unsigned long long)(4-w.connections(0)));
    // Without the setting no connection is ever counted or moved.
    World off(2);
    off.idle(1);
    for (unsigned i=0; i<20000; ++i) {
        off.time += off.dt;
        off.demand(0,2,0);
    }
    assert(off.attempts.empty() && !off.bells[1]);
}

// Two threads: one works in both of its shards, one sleeps and wakes. Each publishes its line and looks at the
// other's without a lock; a decided move finds the host unwilling. No torn state, and every attempt is counted.
static void race() {
    struct Host {
        std::atomic<unsigned> refused{};
        std::atomic<uint64_t> commands[4]{};
        uint64_t clock() const { return 1; }
        uint64_t connections(unsigned) const { return 0; }
        uint64_t topology() const { return 0; }
        uint64_t route(unsigned) const { return 0; }
        unsigned owner(unsigned sid) const { return sid%2; }
        uint64_t begun(unsigned sid) const { return commands[sid].load(std::memory_order_relaxed); }
        void wake(unsigned) {}
        void control(unsigned,uint64_t) {}
        bool install(const Proposal&) { ++refused; return false; }
    } host;
    Controller ctl(2,4);
    std::barrier turn(2);
    auto run = [&](unsigned id) {
        Snapshot s;
        s.shards.resize(4);
        for (unsigned i=1;i<=8192;++i) {
            s.stamp=i*ms;
            s.idle=id && i%4==0;
            if (s.idle) {
                ++s.generation;
                s.idle_ns+=ms;
            } else {
                // The busier one is at work all the time, the other for a quarter of it.
                const uint64_t work = id ? ms/16 : ms/2, length = id ? ms/4 : ms;
                s.last_pass=length;
                ++s.passes;
                s.owner_ns+=work;
                s.owner_exact+=work;
                s.io_ns+=length-work;
                s.idle_ns+=ms-length;
                for (unsigned sid : {id,id+2}) {
                    s.shards[sid].exact+=work/2;
                    host.commands[sid].fetch_add(work/200,std::memory_order_relaxed);
                }
                s.starts+=work/100;
            }
            turn.arrive_and_wait();
            ctl.pass(host,id,s);
            if (s.idle) ctl.idle(host,id,s);
            turn.arrive_and_wait();
        }
    };
    std::thread worker(run,0);
    run(1);
    worker.join();
    assert(host.refused && host.refused==ctl.counts(1).attempts && !ctl.counts(0).attempts &&
           host.refused==ctl.counts(1).empty && !ctl.ready(0) && !ctl.ready(1));
    // An unwilling host is asked ever more seldom, not at every look.
    assert(host.refused < 8192/rounds::width);
    printf("ok two threads: %u decisions of the busier one, all counted, none of the other\n",host.refused.load());
}

int main() {
    setvbuf(stdout,nullptr,_IONBF,0);
    permutations();
    changes();
    even();
    refused();
    undone();
    connections();
    race();
}
