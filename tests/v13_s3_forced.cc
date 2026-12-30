// Share the real visit harness. A cut must leave the requester unconsumed.
#define main s1_round_main
#include "round_unit.cc"
#undef main
#define TOMO_HELD_UNIT
#include "src/core/reorder_held.h"
#include "src/store/pinned_rows.h"

namespace {
struct Force : Gates {
    Lanes* input;
    unsigned* older;
    bool dependency(const Lanes::Lane* lane) const {
        return lane == &input->lanes.front() && *older;
    }
    bool single(const Lanes::Lane* lane) const { return dependency(lane); }
    void force(const Lanes::Lane* lane) {
        if (!dependency(lane) || lane->head || lane->retired) std::abort();
        input->post(0,B);
        input->now += B;
        --*older;
    }
};
void forced() {
    Lanes q;
    bool open = true, io = true;
    unsigned local = 0, cuts = 0, older = 3;
    Force hooks{{&open,&io,&local,&cuts},&q,&older};
    q.owner.sweep->cost.seed(1,B);
    q.post(0,1);
    q.post(127,1);
    q.visit([](unsigned) {},false,hooks);
    check(q.ids.empty() && older==2 && cuts==1 && local==1 && q.owner.sweep->active &&
          q.owner.sweep->first()==127 && q.owner.sweep->lanes[0].charged==B && q.owner.sweep->cost.eligible==0,
          "a forced predecessor is the turn of its lane: the head stays queued, IO goes first, then the peer");
    open = false;
    q.visit([](unsigned) {},true,hooks);
    check(q.ids.empty() && older==2,"closed gate preserves predecessor cursor");
    open = true;
    io = false;
    q.visit([](unsigned) {},true,hooks);
    check(older==2 && q.ids.size()==1 && q.ids.front()==127*kInboxSlots &&
          q.lanes[0].retired==0 && !q.owner.sweep->active,"the peer finishes before the next predecessor");
    for (unsigned i = 0; i < 2; ++i) q.visit([](unsigned) {},false,hooks);
    check(!older && q.ids.at(1)==0 && q.lanes[0].retired>=1,
          "resume at follower exactly once before newer arrivals");
}

// IO waits at every boundary. A lane whose head depends on a chain of held reads takes one turn per sweep.
// It used to stay at the front of the open sweep: every other lane waited for the whole chain.
void chain() {
    Lanes q;
    bool open = true, io = true;
    unsigned local = 0, cuts = 0, older = 8, visits = 0;
    Force hooks{{&open,&io,&local,&cuts},&q,&older};
    q.owner.sweep->cost.seed(1,B);
    for (unsigned p : {0u,5u,64u,127u}) q.post(p,1);
    while (q.ids.size() < 3 && ++visits < 100) q.visit([](unsigned) {},false,hooks);
    check(older==7 && !q.lanes[0].head,"every peer runs after one forced predecessor, not after eight");
    while (!q.lanes[0].head && ++visits < 100) q.visit([](unsigned) {},false,hooks);
    check(!older && q.ids.at(3)==0 && visits<=16,"one more per sweep, then the head itself");
}

void sides() {
    r7::HeldSides s;
    check(s.begins(true,true) && !s.begins(false,true),"a held read begins when nobody is ahead");
    s.took(true,5);
    check(!s.begins(true,true),"then the paused one goes on");
    s.took(false,4);
    check(!s.begins(true,true),"until it has had as much time");
    s.took(false,1);
    check(s.begins(true,true),"and the next one begins");
    s.took(true,UINT64_MAX);
    check(s.ahead>0 && s.begins(true,false) && !s.begins(true,true),"what cannot go on in this turn is first in the next");
    s.turn(true);
    check(!s.begins(true,true) && (s.turn(false), s.begins(true,true)),"with one kind of work alone nothing is owed");
}
void spill() {
    r7::HeldOwner h;
    // Only membership identity is inspected by the queue.
    Client* first = reinterpret_cast<Client*>(&h);
    Client* other = reinterpret_cast<Client*>(&h.initial_connections);
    if (first == other) std::abort();
    for (unsigned i=0; i<r7::kHeldCap; ++i) {
        if (!h.make_room()) std::abort();
        h.push(Task{i ? other : first,i,int32_t(i),nullptr},i);
    }
    const auto cap = h.sequence;
    h.fail_growth = true;
    check(!h.make_room() && h.capacity==h.size && h.sequence==cap &&
          h.counts[r7::HeldGrowFailures]==1 && h.first(first)==h.head,
          "failed spill leaves both membership orders unchanged");
    h.fail_growth = false;
    if (!h.make_room()) std::abort();
    h.push(Task{first,r7::kHeldCap,0,nullptr},cap);
    h.held_first(r7::kHeldCap-1);
    auto slot = h.preferred(cap);
    check(slot==h.first(other) && h.queue[slot].task.op_id==1,
          "held_first prioritizes the sealed shard through its oldest predecessor");
    while (h.captured(cap)) h.take(0);
    check(h.size==1 && h.entry(0).sequence>cap && h.preferred(cap)==r7::kHeldNil,
          "new identity cannot enter the old command set");
}
void versions() {
    PinnedRows<std::string> index;
    auto first = index.pin(2);
    index.preserve(0,[] { return "one"; });
    auto second = index.pin(2);
    index.preserve(0,[] { return "two"; });
    check(*first->lookup(0)=="one" && *second->lookup(0)=="two","overlapping pinned versions");
    index.preserve(1,[]() -> std::string { throw std::bad_alloc(); });
    bool rejected=false;
    try { second->lookup(1); } catch (const std::bad_alloc&) { rejected=true; }
    check(rejected,"failed preservation cannot fall through to a modified live row");
}
}
#include "captured_stderr.h"
#include "src/core/cost_table.h"
#include "src/net/output_limit.h"
#include <sys/resource.h>
#include <sys/wait.h>

namespace {
enum class Fault { Sampler, Forced, Clock, Count };

void accounting_fault(Fault fault, output_limit::Account* clients) {
    if (fault == Fault::Sampler) {
        cost::Sampler sampler(23);
        if (!sampler.consume_misses(sampler.before_draw() + 1)) clients[0].broken();
        check(!sampler.before_draw() && sampler.select(), "bad countdown draws at the next command");
        return;
    }
    struct Recovery : Gates {
        bool predecessor;
        output_limit::Account* clients;
        bool dependency(const Lanes::Lane*) const { return predecessor; }
        void force(const Lanes::Lane*) { predecessor = false; }
        void broken(const Lanes::Lane& task) { clients[task.head].broken(); }
    };
    Lanes q;
    q.owner.sweep->cost.seed(1, B);
    bool open = true, waiting = false;
    unsigned local = 0, cuts = 0;
    Recovery hooks{{&open, &waiting, &local, &cuts}, fault == Fault::Forced, clients};
    q.post(0, 1);
    Lanes::Lane batch[1]{};
    auto receive = [&](unsigned p, unsigned slot) {
        if (!q.depth(p)) return false;
        batch[slot] = q.lanes[p];
        ++q.lanes[p].head;
        return true;
    };
    auto execute = [&](unsigned count) {
        FusedDrainBudget::Service service{};
        service.accounted = true;
        service.count = count + (fault == Fault::Count);
        service.end = fault == Fault::Clock ? 99 : 101;
        return service;
    };
    unsigned clocks = 0;
    auto clock = [&]() -> uint64_t { return fault == Fault::Forced && ++clocks == 2 ? 99 : 100; };
    auto n = q.owner.drain(q, q, q.lanes.size(), false, receive, execute, clock, hooks, batch);
    check(n == 1 && q.lanes[0].retired == 1 && q.owner.max_us <= 1 &&
          q.owner.sweep->excluded <= 1, "accounting fault neither loses work nor wraps a measurement");
}

void accounting() {
    const auto before = tomokv_accounting::errors.load();
    for (auto [fault, name] : {std::pair{Fault::Sampler, "commands before a cost sample"},
                               std::pair{Fault::Forced, "forced service clock"},
                               std::pair{Fault::Clock, "batch service clock"},
                               std::pair{Fault::Count, "commands in a batch"}}) {
        output_limit::Account clients[2];
        tomokv_accounting::fatal = false;
        const auto said = captured_stderr([&] { accounting_fault(fault, clients); });
        tomokv_accounting::fatal = true;
        check(said.find(std::string("Accounting error: ") + name + ":") != std::string::npos &&
              clients[0].refused == output_limit::Account::kBroken && !clients[1].refused,
              "release reports the count and refuses just the affected connection");
        int status = 0;
        const auto log = captured_stderr([&] {
            const auto pid = fork();
            if (!pid) {
                // Each expected abort needs only its signal and diagnostic.
                const rlimit no_core{};
                if (setrlimit(RLIMIT_CORE, &no_core) != 0) _exit(1);
                accounting_fault(fault, clients);
                _exit(0);
            }
            if (pid < 0 || waitpid(pid, &status, 0) != pid) std::abort();
        });
        check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT && log == said,
              "fixture reports the same count and stops");
    }
    check(tomokv_accounting::errors == before + 4, "one report per fault");
}
}


int main() {
    accounting();
    forced();
    chain();
    sides();
    spill();
    versions();
    return failures!=0;
}
