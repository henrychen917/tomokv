// Family C placement replay with the production balancer and its book.
// No command dispatch. One burst opportunity per model ms. Work is counted
// in ns, with equal connection IO and owner demand in the uniform profiles.
// A command takes 100 ns on the worker where its shard began (the count that the rule's
// second instrument reads), and a list command of the lpos profiles 100 times as much.
#include "src/core/pull.h"
#include <cassert>
#include <cmath>
#include <fstream>
#include <iostream>
#include <numeric>
#include <thread>
#include <string>
using namespace tomo;
using namespace tomo::pull;
using U = uint64_t;
constexpr U tick = shard_seal::Board::kTickNs, horizon = 20'000*tick;
struct Receipt {
    U move, lift, seal, control;
} receipt;
enum Arm { Off, Accounting, Watches, Live };
enum Shape { Independent, Common, Limited, Arrival, Skew, Spare, Zipf, Lists, Noise };
static constexpr const char* names[] = {"independent","common","limited","arrival","skew","spare",
                                         "zipf","lpos","noisy"};
static constexpr const char* arms[] = {"off","accounts","watches","live"};

struct Trial {
    unsigned n, clients, per, shards, seed, load;
    Shape shape;
    Arm arm;
    std::string label;
    std::ofstream& summary;
    std::ofstream& events;
    std::unique_ptr<Controller> ctl;
    std::vector<Snapshot> s;
    std::vector<unsigned> placement, initial, sizes;
    std::vector<U> useful, owner_work, demand, credit, tax, idle_tail, counted;
    std::vector<double> weights;
    std::vector<bool> arrivals, empty_pass;
    std::mt19937 rng;
    U t = 0, epoch = 0, deadline = 0, now = 0, total_idle = 0, idle_first = 0, idle_last = 0;
    U visits = 0, scans = 0, first = 0, last = 0, first_qual = 0;
    U moves = 0, failed = 0, qualified = 0, renewals = 0, useful_moves = 0;
    unsigned lo, hi;
    bool open = false, lift = false, refuse_first = true;
    Proposal pending{};
    shard_seal::Board board;
    shard_seal::Word word;
    Trial(unsigned workers,unsigned count,unsigned draw,unsigned percent,Shape workload,Arm mode,
          std::ofstream& rows,std::ofstream& log)
        : n(workers), clients(count), per(std::min(count,shard_seal::Word::kShards/n)),
          shards(n*per), seed(draw), load(percent), shape(workload), arm(mode),
          label(std::string(names[shape])+" "+std::to_string(n)+" "+std::to_string(clients)+" "+
                std::to_string(seed)+" "+std::to_string(load)+" "+arms[arm]),
          summary(rows), events(log), s(n), placement(shards), initial(shards), sizes(n,per),
          useful(n), owner_work(n), demand(shards), credit(n), tax(n), idle_tail(n), counted(shards), weights(shards),
          arrivals(n), empty_pass(n), rng(seed), lo(per), hi(per) {
        if (mode>=Watches) ctl = std::make_unique<Controller>(n,shards);
        if (mode!=Off) for (auto& v:s) v.shards.resize(shards);
        for (unsigned j=0; j<shards; ++j) {
            placement[j] = initial[j] = j%n;
            weights[j] = 0.5/per;
        }
        if (shape==Zipf) {
            std::shuffle(initial.begin(),initial.end(),rng);
            placement = initial;
            for (unsigned j=0; j<shards; ++j)
                weights[j] = std::pow(double(j+1),-1.2);
        }
        if (shape==Lists || shape==Noise) {
            // Several indivisible hot lists initially share an owner.
            for (unsigned j=0; j<shards; ++j)
                weights[j] = j%n ? 0.125/per : (j ? 0.4/(per-1) : 0.6);
        }
    }

    U topology() const { return 1; }
    U begun(unsigned j) const { return counted[j]; }
    bool parked(unsigned id) const { return s[id].idle; }
    U connections(unsigned) const { return 0; }
    U route(unsigned id) const { return s[id].route; }
    unsigned owner(unsigned j) const { return placement[j]; }
    U clock() { now += receipt.control/2; return now; }
    void control(unsigned id,U ns) { tax[id]+=ns; }
    void wake(unsigned) {}
    static double ratio(unsigned a,unsigned b) {
        // Synthetic topology. Compare the observed k against its known
        // paired service ratio. No ratio is passed to the controller.
        return double(4+(b&1))/double(4+(a&1));
    }
    bool qualification(const Proposal& p, Ratio k, U factor) {
        ++qualified;
        if (!first_qual) first_qual=t;
        const auto predicted=double(k.post)/k.pre, actual=ratio(p.from,p.to);
        events<<label<<' '<<t<<' '<<p.from<<' '<<p.to<<' '<<p.sid<<' '<<p.gain<<' '
              <<p.price<<' '<<factor<<' '<<predicted-actual<<' '<<total_idle<<' ';
        if (arm==Watches) { events<<"observe 0\n"; return false; }
        return true;
    }

    bool install(const Proposal& p) {
        assert(!open && p.from!=p.to && owner(p.sid)==p.from);
        pending=p;
        open=true;
        // Hold a unit through the first seal in each live trace. Later
        // epochs receive genuine progress at the measured seal interval.
        lift = refuse_first && !failed;
        word = shard_seal::Word(++epoch,p.sid,p.from,p.to,shard_seal::Stage::Seal);
        ctl->begin(p,epoch);
        board.allow(std::max(tick,receipt.seal));
        deadline = board.deadline(now,word,n);
        return true;
    }
    void complete() {
        auto& p=pending;
        U end;
        if (lift) {
            end=std::max(deadline,now+receipt.lift);
            ++failed;
        } else {
            const U progress=now+receipt.seal;
            assert(progress<deadline);
            board.milestone(p.from,word,progress);
            const auto renewed=board.deadline(now,word,n);
            assert(renewed>deadline);
            ++renewals;
            end=now+receipt.move;
            assert(end<renewed);
            const double before = demand[p.sid];
            const double actual_gain = std::min(before,double(tick)-useful[p.to]-
                                                     before*ratio(p.from,p.to));
            if (actual_gain>0) {
                ++useful_moves;
                if (!first) { first=end; idle_first=total_idle; }
            }
            ++moves;
            placement[p.sid]=p.to;
            ++s[p.from].route;
            ++s[p.to].route;
            lo=std::min(lo,--sizes[p.from]);
            hi=std::max(hi,++sizes[p.to]);
            last=end;
            idle_last=total_idle;
        }
        // Sealed from the decision on (this replay has no round), and nobody else was held up.
        ctl->finish(epoch,!lift,end,0,p.started);
        events<<(lift ? "lift" : "move")<<' '<<end-p.started<<'\n';
        tax[p.to]+=end-p.started;
        open=false;
    }
    void step(unsigned turn) {
        t+=tick;
        now=t;
        const auto threshold=U(load)*(U{1}<<32)/100;
        const bool common = rng()<threshold;
        for (unsigned i=0;i<n;++i) {
            const bool draw = rng()<threshold;
            arrivals[i] = shape==Common ? common : shape==Limited ? turn%4!=0 :
                          shape==Arrival ? (turn+i)%clients==0 :
                          shape==Spare ? !i : shape==Skew ? (!i || draw) : shape>=Zipf || draw;
            owner_work[i]=0;
        }
        for (unsigned j=0;j<shards;++j) {
            const auto src=initial[j], id=placement[j];
            const double boost = (shape==Skew || shape==Spare) && !src ? 1.5 : 1;
            demand[j]=arrivals[src] ? std::llround(tick*weights[j]*boost*ratio(src,id)) : 0;
            owner_work[id]+=demand[j];
        }
        for (unsigned i=0;i<n;++i) {
            U available=tick-std::min(tick,tax[i]);
            const U io=arrivals[i] ? tick/2 : 0;
            const U due=credit[i]+io+owner_work[i];
            useful[i]=std::min(due,available);
            credit[i]=due-useful[i];
            total_idle+=available-useful[i];
            if (!arm) continue;
            auto& v=s[i];
            v.stamp=t;
            v.control_ns+=tick-available;
            tax[i]-=tick-available;
            const auto busy=useful[i];
            const auto owner_ns=std::min(owner_work[i],busy);
            if (busy) {
                v.idle=false;
                v.owner_ns+=owner_ns;
                v.io_ns+=busy-owner_ns;
                v.last_pass=busy;
                ++v.passes;
            }
            idle_tail[i]=available-busy;
            empty_pass[i]=idle_tail[i]!=0;
        }
        if (!arm) return;
        for (unsigned j=0;j<shards;++j) {
            if (!demand[j]) continue;
            const unsigned i=placement[j];
            auto& v=s[i];
            U ns=demand[j]*std::min(useful[i],owner_work[i])/owner_work[i];
            // A missing sample is uncertainty, never free headroom.
            if (shape==Noise && (rng()&1)) ns/=2;
            v.shards[j].exact+=ns;
            v.owner_exact+=ns;
            // What the shard counts: its commands, at the price of its first worker.
            const U count=ns*(4+(initial[j]&1))/(4+(i&1))/((shape==Lists || shape==Noise) && !(j%n) ? 10000 : 100);
            counted[j]+=count;
            v.starts+=count;
        }
        // Close shorter passes before the full ones. Deliver the offer
        // after its timestamp, even when the taker has a higher worker ID.
        // An earlier version visited in worker order and made worker zero
        // meet a busy response on every aligned LPOS opportunity.
        for (bool partial:{true,false}) for (unsigned i=0;i<n;++i) {
            if (empty_pass[i]!=partial) continue;
            auto& v=s[i];
            v.stamp=t-idle_tail[i];
            if (ctl && useful[i]) ctl->pass(*this,i,v);
            if (partial) {
                v.stamp=t;
                v.idle_ns+=idle_tail[i];
                if (!v.idle) {
                    v.idle=true;
                    ++v.generation;
                    if (ctl) ctl->pass(*this,i,v);
                }
                if (ctl) ctl->idle(*this,i,v);
            }
        }
        // A signal to a sleeping observer runs its next audit immediately,
        // before the next arrival. The first loop can post to a peer whose
        // turn is over, or whose current burst ends at this same cut.
        if (ctl) for (unsigned i=0;i<n;++i)
            if (s[i].idle && ctl->ready(i)) ctl->idle(*this,i,s[i]);
        if (open) complete();
    }
    void run() {
        for (unsigned turn=0; t<horizon; ++turn) step(turn);
        U notices=0, timers=0, empty=0, remote=0, cpu=0, matches=0;
        for (unsigned i=0;i<n;++i) {
            if (arm) {
                auto& v=s[i];
                assert(v.owner_exact<=v.owner_ns && v.idle_ns+v.busy()==horizon);
            }
            if (!ctl) continue;
            const auto& c=ctl->counts(i);
            scans+=c.probes;
            visits+=c.visits;
            notices+=c.notices;
            timers+=c.timers;
            remote+=c.writes;
            empty+=c.empty;
            cpu+=c.control_ns;
            matches+=c.matches;
        }
        assert(notices>=visits && notices-visits<=n && visits==timers);
        assert(arm!=Live || qualified==moves+failed);
        assert(moves==renewals);
        if (shape==Common || shape==Limited) assert(!moves);
        if (shape==Skew && arm==Live && !moves)
            std::cerr<<"no sustained overlap "<<label<<" q="<<qualified<<" lifts="<<failed<<'\n';
        if (shape==Spare && arm==Live && refuse_first) {
            if (!moves || !failed) std::cerr<<"unarmed "<<label<<' '<<qualified<<' '<<failed<<'\n';
            assert(moves && failed);
        }
        summary<<label<<' '<<qualified<<' '<<failed<<' '<<moves<<' '<<useful_moves<<' '
               <<renewals<<' '<<lo<<' '<<hi<<' '<<first_qual<<' '<<first<<' '<<last<<' '
               <<idle_first<<' '<<idle_last<<' '<<total_idle<<' '<<scans<<' '<<notices<<' '
               <<visits<<' '<<timers<<' '<<empty<<' '<<remote<<' '<<cpu<<' '<<matches<<' '
               <<*std::max_element(credit.begin(),credit.end())<<'\n';
    }
};

static void grid(unsigned n,const std::string& path) {
    std::ofstream summary(path+".rows."+std::to_string(n)), events(path+".events."+std::to_string(n));
    assert(summary && events);
    for (auto k:{2,4,8,16}) for (auto seed:{1,2,3})
        for (auto arm:{Off,Accounting,Watches,Live}) {
            for (auto load:{30,60,90}) for (auto shape:{Independent,Common})
                Trial(n,k,seed,load,shape,arm,summary,events).run();
            for (auto shape:{Limited,Arrival,Skew,Spare})
                Trial(n,k,seed,30,shape,arm,summary,events).run();
            if (k==8) for (auto shape:{Zipf,Lists,Noise})
                Trial(n,k,seed,100,shape,arm,summary,events).run();
        }
    assert(summary && events);
}

int main(int argc,char** argv) {
    if (argc!=2 && !(argc==3 && std::string(argv[2])=="clean")) return 2;
    std::string name;
    if (!(std::cin>>name>>receipt.move>>receipt.lift>>receipt.seal>>receipt.control)
        || name!="receipt" || !receipt.move || !receipt.lift || !receipt.seal || !receipt.control)
        return 2;
    if (argc==3) {
        // Check whether the scripted first lift masked burst churn. These
        // are all the qualifying independent rows from the refusal arm.
        std::ofstream rows(std::string(argv[1])+".rows.clean");
        std::ofstream events(std::string(argv[1])+".events.clean");
        for (unsigned seed:{1,2,3}) {
            Trial t(seed==1?8:48,2,seed,seed==1?30:60,Independent,Live,rows,events);
            t.refuse_first=false;
            t.run();
            std::cerr<<"clean seed="<<seed<<" qualified="<<t.qualified<<" failed="<<t.failed
                     <<" moves="<<t.moves<<'\n';
            // A burst that ends by itself is worth no move, or one that succeeds.
            assert(!t.failed && t.qualified==t.moves);
        }
        return (rows && events) ? 0 : 1;
    }
    std::vector<std::jthread> runs;
    for (unsigned n:{8,16,32,48,64}) runs.emplace_back(grid,n,argv[1]);
}
