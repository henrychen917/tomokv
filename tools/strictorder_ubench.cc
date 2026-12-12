// Standalone fused STRICTORDER2 plumbing model. No server code is linked.
#include "strictorder_support.h"
#include <barrier>
#include <thread>

using namespace strictorder;
constexpr unsigned keys=1u<<20;
enum class Scheme { None, Exact1, Exact16, Epoch };
struct Options {
    std::vector<unsigned> cpus;
    unsigned depth=16,exec_ns=300,delta_us=5,group_every=16,repeat=0;
    double writes=0.5,seconds=5;
    uint64_t seed=1;
    bool zipf=false,blind=false;
    Scheme scheme=Scheme::Epoch; std::string name="EPOCH";
};
// Discrete Zipf(0.99), exact finite normalization via Walker's alias table.
// An odd permutation spreads the hottest ranks over owners without changing p.
class Targets {
    std::vector<double> probability_;
    std::vector<unsigned> alias_;
public:
    explicit Targets(bool zipf) {
        if (!zipf) return;
        probability_.resize(keys); alias_.resize(keys);
        double sum=0;
        for (unsigned i=0;i<keys;++i) sum+=(probability_[i]=std::pow(i+1.,-0.99));
        std::vector<unsigned> small,large; small.reserve(keys); large.reserve(keys);
        for (unsigned i=0;i<keys;++i) {
            probability_[i]*=keys/sum;
            (probability_[i]<1?small:large).push_back(i);
        }
        while (!small.empty() && !large.empty()) {
            auto s=small.back(); small.pop_back(); auto l=large.back(); large.pop_back();
            alias_[s]=l; probability_[l]-=1-probability_[s];
            (probability_[l]<1?small:large).push_back(l);
        }
        for (auto i:large) probability_[i]=1;
        for (auto i:small) probability_[i]=1;
    }
    unsigned next(uint64_t& rng) const {
        uint64_t r=random_next(rng); unsigned rank=r&(keys-1);
        if (!probability_.empty() && double(r>>32)/4294967296.>=probability_[rank]) rank=alias_[rank];
        return (rank*0x9e3779b1u+0x5bd1e995u)&(keys-1);
    }
};
struct alignas(64) Op {
    uint64_t tag=0,tobs=0,x=0,observed=0;
    unsigned source=0,key=0,owner=0;
    bool write=false,group=false,held=false;
    std::atomic<bool> done{false};
};
struct Queue {
    alignas(64) std::atomic<uint64_t> tail{0};
    alignas(64) std::atomic<uint64_t> head{0};
    unsigned entries[32]{};
    void push(unsigned value) {
        auto t=tail.load(relaxed);
        check(t-head.load(acquire)<32,"bounded SPSC capacity");
        entries[t%32]=value; tail.store(t+1,release);
    }
    bool pop(unsigned& value) {
        auto h=head.load(relaxed); if (h==tail.load(acquire)) return false;
        value=entries[h%32]; head.store(h+1,release); return true;
    }
    bool empty() const { return head.load(relaxed)==tail.load(acquire); }
};
struct Result {
    uint64_t total=0,timed=0,writes=0,groups=0,holds=0,sleeps=0;
    uint64_t tag_cycles=0,complete_cycles=0,hold_cycles=0,prefix_cycles=0,cpu_ns=0;
    Stats stats; Histogram hold,observation;
};
static void run(const Options& o) {
    const unsigned n=o.cpus.size(),box=box_cores();
    const bool epoch=o.scheme==Scheme::Epoch,exact=o.scheme==Scheme::Exact1 || o.scheme==Scheme::Exact16;
    Targets targets(o.zipf);
    auto events=std::make_unique<Event[]>(n);
    auto queues=std::make_unique<Queue[]>(n*n);
    auto ops=std::make_unique<Op[]>(n*o.depth);
    // Each owner gets a contiguous slice. At grid thread counts the boundaries
    // are cache-line aligned, so unrelated owners never write the same stamp line.
    std::vector<uint64_t> stamps(keys);
    auto m=o.group_every?std::make_unique<Prefix>():nullptr;
    Waiters m_reply_waiters,exact_waiters;
    std::unique_ptr<Prefix> tickets=exact?std::make_unique<Prefix>(20):nullptr;
    std::unique_ptr<Epoch> epochs=epoch?std::make_unique<Epoch>(n,o.delta_us*1000,ns,wake_event,events.get(),thread_cpu_ns):nullptr;
    std::vector<Result> results(n);
    const auto timer_cost=timer_overhead(); const double frequency=tsc_per_ns();
    const uint64_t exec_ticks=uint64_t(o.exec_ns*frequency);
    std::atomic<unsigned> finished{0};
    uint64_t begin=0,deadline=0; std::barrier start(n+1);
    auto covered=[&]() -> uint64_t { return epoch?epochs->omega.load(sc):exact?tickets->value.load(sc):0; };
    auto ring_m=[&](Stats& s) {
        m_reply_waiters.ring_all(wake_event,events.get(),s);
        if (epoch) epochs->m_waiters.ring_all(wake_event,events.get(),s);
    };
    std::vector<std::thread> workers;
    for (unsigned id=0;id<n;++id) workers.emplace_back([&,id] {
        pin(o.cpus[id]); auto& r=results[id]; auto& s=r.stats;
        uint64_t rng=(o.seed+0x9e3779b97f4a7c15ULL*(id+1))|1,issued=0,retired=0,write_seq=0;
        unsigned cursor=id; bool retired_all=false,exact_dirty=false;
        DeferredList deferred(epoch && o.group_every?o.depth*n:0); std::vector<Deferred> exact_deferred;
        if (exact && o.group_every) exact_deferred.reserve(o.depth*n);
        start.arrive_and_wait(); auto cpu_start=thread_cpu_ns();
        while (true) {
            auto now=ns(); check(now<deadline+30000000000ULL,"drain exceeded 30 seconds");
            bool progress=false;
            if (epoch) {
                Timer timer(r.hold_cycles,timer_cost);
                if (!deferred.empty()) deferred.drain(*epochs,*m,s);
                epochs->poll(now,s);
            }
            if (exact && !exact_deferred.empty()) {
                Timer timer(r.complete_cycles,timer_cost);
                const auto mv=m->value.load(acquire);
                for (size_t i=0;i<exact_deferred.size();) {
                    auto d=exact_deferred[i];
                    check(d.tag>covered(),"I1: exact watermark covers deferred write");
                    if (mv>=d.x) {
                        tickets->mark(d.tag,s); exact_dirty=true;
                        exact_deferred[i]=exact_deferred.back(); exact_deferred.pop_back();
                    } else ++i;
                }
            }
            // Serve the in-order ROB prefix. Histograms start at OWNER observation,
            // not at the later IO discovery of a hold.
            uint64_t wait_target=0,wait_x=0;
            uint64_t release_end=retired;
            {
                Timer timer(r.hold_cycles,timer_cost);
                const auto watermark=covered();
                while (release_end<issued) {
                    auto& op=ops[id*o.depth+release_end%o.depth];
                    if (!op.done.load(acquire)) break;
                    bool m_hold=op.x && m->value.load(acquire)<op.x;
                    bool order_hold=op.tobs>watermark;
                    if (m_hold || order_hold) {
                        if (!op.held) { op.held=true; ++r.holds; }
                        wait_target=order_hold?op.tobs:0; wait_x=m_hold?op.x:0; break;
                    }
                    ++release_end;
                }
                if (!wait_x && m_reply_waiters.contains(id)) m_reply_waiters.clear(id);
                if (exact && !wait_target && exact_waiters.contains(id)) exact_waiters.clear(id);
                if (epoch && epochs->parked(id) &&
                    (!wait_target || wait_target!=epochs->io[id].wait_target.load(sc))) epochs->cancel(id,s);
            }
            if (release_end>retired) {
                const auto released=ns();
                for (;retired<release_end;++retired) {
                    auto& op=ops[id*o.depth+retired%o.depth];
                    r.observation.add(released-op.observed);
                    if (op.held) r.hold.add(released-op.observed);
                    ++r.total; if (released<=deadline) ++r.timed;
                }
                progress=true;
            }
            if (now<deadline && issued-retired<o.depth) {
                const unsigned count=o.depth-unsigned(issued-retired);
                std::array<unsigned,16> batch{}; unsigned nwrites=0;
                for (unsigned k=0;k<count;++k) {
                    unsigned index=id*o.depth+(issued+k)%o.depth; batch[k]=index;
                    auto& op=ops[index]; op.source=id; op.key=targets.next(rng);
                    op.owner=uint64_t(op.key)*n/keys;
                    op.write=double(random_next(rng)>>11)/9007199254740992.<o.writes;
                    op.group=op.write && o.group_every && ++write_seq%o.group_every==0;
                    op.tag=op.tobs=op.x=op.observed=0; op.held=false; op.done.store(false,relaxed);
                    nwrites+=op.write; r.groups+=op.group;
                }
                Epoch::Pass pass(id,s);
                {
                    Timer timer(r.tag_cycles,timer_cost);
                    if (epoch && nwrites) pass.open(*epochs);
                    uint64_t chunk=0; unsigned used=0;
                    if (o.scheme==Scheme::Exact16 && nwrites) chunk=tickets->reserve(16);
                    for (unsigned k=0;k<count;++k) {
                        auto& op=ops[batch[k]]; if (!op.write) continue;
                        if (epoch) { op.tag=pass.tag; pass.add(); }
                        else if (exact) {
                            op.tag=chunk?chunk+used++:tickets->reserve();
                            check(op.tag>covered(),"I2: issuing a covered exact ticket");
                        }
                    }
                    if (chunk) for (unsigned k=used;k<16;++k) { tickets->mark(chunk+k,s); exact_dirty=true; }
                }
                for (unsigned k=0;k<count;++k) {
                    auto& op=ops[batch[k]];
                    queues[id*n+op.owner].push(batch[k]); events[op.owner].notify();
                }
                if (epoch && nwrites) { Timer timer(r.tag_cycles,timer_cost); pass.finish(); }
                issued+=count; r.writes+=nwrites; progress=true;
            }
            // One owner task per visit bounds time away from IO/epoch service.
            // Tasks from all origins are round-robin; there is no steward thread.
            unsigned index=0; bool found=false;
            for (unsigned k=0;k<n;++k) {
                unsigned source=cursor; cursor=(cursor+1)%n;
                if (queues[source*n+id].pop(index)) { found=true; break; }
            }
            if (found) {
                auto& op=ops[index]; const auto source=op.source;
                uint64_t xfirst=0;
                if (op.group) { Timer timer(r.prefix_cycles,timer_cost); xfirst=m->reserve(2); op.x=xfirst+1; }
#ifdef STRICTORDER_UBENCH_NEGATIVE_CONTROL
                // negative-control: cover work BEFORE its effects are applied.
                // The normal owner-side I1 checks, not a special test assertion,
                // must reject this in all four schemes (NONE exercises M).
                if (op.write) {
                    if (epoch) epochs->omega.store(op.tag,sc);
                    else if (exact) tickets->value.store(op.tag,sc);
                    else if (xfirst) m->value.store(op.x,sc);
                }
#endif
                auto until=__rdtsc()+exec_ticks; while (__rdtsc()<until) relax();
                {
                    Timer timer(r.complete_cycles,timer_cost);
                    auto prior=stamps[op.key];
                    op.tobs=op.write && o.blind?0:prior;
                    if (op.write) stamps[op.key]=std::max(prior,op.tag);
                }
                op.observed=ns();
                if (xfirst) {
                    Timer timer(r.prefix_cycles,timer_cost);
                    check(m->value.load(sc)<xfirst,"M watermark covers incomplete group");
                    if (m->publish(xfirst,2,s)) ring_m(s);
                }
                if (op.write) {
                    Timer timer(r.complete_cycles,timer_cost);
                    if (epoch) {
                        if (op.x) deferred.complete_or_defer(*epochs,*m,source,op.tag,op.x,s);
                        else epochs->complete(source,op.tag,s);
                    }
                    else if (exact) {
                        check(op.tag>covered(),"I1: exact watermark covers incomplete op");
                        if (op.x && m->value.load(acquire)<op.x) {
                            exact_deferred.push_back({source,op.tag,op.x}); ++s.deferred;
                        } else {
                            tickets->mark(op.tag,s); exact_dirty=true;
                            if (o.scheme==Scheme::Exact1) {
                                if (tickets->advance(s)) exact_waiters.ring_all(wake_event,events.get(),s);
                                exact_dirty=false;
                            }
                        }
                    }
                }
                op.done.store(true,release); // No Op access after this store.
                events[source].notify(); progress=true;
            }
            if (exact_dirty) {
                Timer timer(r.complete_cycles,timer_cost);
                if (tickets->advance(s)) exact_waiters.ring_all(wake_event,events.get(),s);
                exact_dirty=false; // EXACT-16: one advance per owner/IO visit.
            }
            if (now>=deadline && retired==issued && deferred.empty() && exact_deferred.empty() && !retired_all) {
                retired_all=true; finished.fetch_add(1,sc);
                for (unsigned t=0;t<n;++t) events[t].notify();
            }
            if (finished.load(sc)==n) break;
            if (!progress) {
                uint32_t sequence;
                bool can_park=true;
                {
                    Timer timer(r.hold_cycles,timer_cost);
                    sequence=events[id].arm();
                    if (wait_x) m_reply_waiters.set(id); else m_reply_waiters.clear(id);
                    if (epoch) {
                        if (wait_target && !epochs->parked(id)) epochs->arm(id,wait_target,s);
                        if (m) can_park=deferred.prepare_park(*epochs,*m,id,s);
                    } else if (exact && wait_target) exact_waiters.set(id);
                    if (!exact_deferred.empty()) can_park=false;
                    // Registration precedes all predicate rechecks.
                    if (wait_target && covered()>=wait_target) can_park=false;
                    if (wait_x && m->value.load(sc)>=wait_x) can_park=false;
                    if (retired<issued && !wait_target && !wait_x && ops[id*o.depth+retired%o.depth].done.load(acquire)) can_park=false;
                    for (unsigned src=0;src<n;++src) if (!queues[src*n+id].empty()) can_park=false;
                    if (finished.load(sc)==n) can_park=false;
                }
                if (can_park) {
                    ++r.sleeps;
                    // Epoch's delta timer claims real ticks; work and watermark
                    // rings wake sooner. Never rely on the server's ms backstop.
                    events[id].wait(sequence,epoch?o.delta_us*1000:1000000);
                } else events[id].cancel();
            }
        }
        if (epoch && epochs->parked(id)) { Timer t(r.hold_cycles,timer_cost); epochs->cancel(id,s); }
        r.cpu_ns=thread_cpu_ns()-cpu_start;
    });
    begin=ns(); deadline=begin+uint64_t(o.seconds*1e9); start.arrive_and_wait();
    for (auto& t:workers) t.join();
    const uint64_t elapsed=ns()-begin;
    Stats final_stats;
    if (epoch) {
        epochs->kick(true,final_stats); epochs->kick(true,final_stats);
        check(epochs->omega.load()==epochs->epoch.load()-1,"epoch quiescent watermark");
        for (unsigned i=0;i<n;++i) for (unsigned j=0;j<8;++j)
            check(epochs->io[i].issued[j].load()==epochs->done[i].done[j].load(),"epoch issued == done at drain");
    }
    if (exact) check(tickets->value.load()==tickets->sequence.load(),"exact tickets drained including chunk tails");
    if (m) check(m->value.load()==m->sequence.load(),"prefix M drained");
    Result total;
    for (const auto& r:results) {
        total.total+=r.total; total.timed+=r.timed; total.writes+=r.writes; total.groups+=r.groups;
        total.holds+=r.holds; total.sleeps+=r.sleeps; total.cpu_ns+=r.cpu_ns;
        total.tag_cycles+=r.tag_cycles; total.complete_cycles+=r.complete_cycles;
        total.hold_cycles+=r.hold_cycles; total.prefix_cycles+=r.prefix_cycles;
        total.hold.merge(r.hold); total.observation.merge(r.observation);
        total.stats.passes+=r.stats.passes; total.stats.pass_ns+=r.stats.pass_ns;
        total.stats.pass_cpu_ns+=r.stats.pass_cpu_ns; total.stats.advances+=r.stats.advances;
        total.stats.kicks+=r.stats.kicks; total.stats.cas_failures+=r.stats.cas_failures;
        total.stats.rings+=r.stats.rings; total.stats.deferred+=r.stats.deferred;
        total.stats.ring_overflows+=r.stats.ring_overflows;
        total.stats.max_pass_ns=std::max(total.stats.max_pass_ns,r.stats.max_pass_ns);
        total.stats.max_combined=std::max(total.stats.max_combined,r.stats.max_combined);
    }
    check(total.total && total.writes,"nonempty workload");
    check(total.hold.count==total.holds && total.observation.count==total.total,"all holds and observations drained");
    const double count=total.total,seconds=elapsed/1e9;
    std::printf("{\"schema\":1,\"tool\":\"strictorder-ubench\",\"topology\":\"fused\",\"cycle_clock\":\"invariant_tsc\",\"scheme\":\"%s\","
                "\"threads\":%u,\"box_physical_cores\":%u,\"D\":%u,\"w\":%.3f,\"keys\":\"%s\",\"key_count\":%u,"
                "\"c_exec_ns\":%u,\"delta_us\":%u,\"group_every\":%u,\"blind_writes\":%s,\"repeat\":%u,\"seed\":%llu,"
                "\"requested_seconds\":%.6f,\"elapsed_seconds\":%.6f,\"operations\":%llu,\"timed_operations\":%llu,"
                "\"throughput_ops_s\":%.3f,\"plumbing_cycles_per_op\":%.3f,\"tag_cycles_per_op\":%.3f,"
                "\"complete_cycles_per_op\":%.3f,\"hold_cycles_per_op\":%.3f,\"prefix_cycles_per_op\":%.3f,"
                "\"hold_rate\":%.9f,\"hold_samples\":%llu,\"hold_p50_ns\":%llu,\"hold_p99_ns\":%llu,\"hold_p999_ns\":%llu,"
                "\"observation_p99_ns\":%llu,\"steward_passes\":%llu,\"steward_pass_mean_ns\":%.3f,\"steward_pass_max_ns\":%llu,"
                "\"steward_cpu_pct_box\":%.6f,\"E_advances_s\":%.3f,\"kicks_s\":%.3f,\"CAS_failures\":%llu,"
                "\"waiter_rings\":%llu,\"park_sleeps\":%llu,\"deferred_completions\":%llu,\"M_groups\":%llu,"
                "\"ring_overflows\":%llu,\"max_combined_passes\":%llu,\"tsc_hz\":%.0f,\"timer_pair_cycles\":%llu,"
                "\"worker_cpu_pct_box\":%.6f,\"correctness\":\"PASS\",\"cpus\":[",
                o.name.c_str(),n,box,o.depth,o.writes,o.zipf?"zipf":"uniform",keys,o.exec_ns,epoch?o.delta_us:0,o.group_every,
                o.blind?"true":"false",o.repeat,(unsigned long long)o.seed,o.seconds,seconds,
                (unsigned long long)total.total,(unsigned long long)total.timed,total.timed/o.seconds,
                (total.tag_cycles+total.complete_cycles+total.hold_cycles+total.prefix_cycles)/count,
                total.tag_cycles/count,total.complete_cycles/count,total.hold_cycles/count,total.prefix_cycles/count,total.holds/count,
                (unsigned long long)total.hold.count,(unsigned long long)total.hold.quantile(500),
                (unsigned long long)total.hold.quantile(990),(unsigned long long)total.hold.quantile(999),
                (unsigned long long)total.observation.quantile(990),(unsigned long long)total.stats.passes,
                total.stats.passes?double(total.stats.pass_ns)/total.stats.passes:0,(unsigned long long)total.stats.max_pass_ns,
                total.stats.pass_cpu_ns/(double(elapsed)*box)*100,total.stats.advances/seconds,total.stats.kicks/seconds,
                (unsigned long long)total.stats.cas_failures,(unsigned long long)total.stats.rings,(unsigned long long)total.sleeps,
                (unsigned long long)total.stats.deferred,(unsigned long long)total.groups,(unsigned long long)total.stats.ring_overflows,
                (unsigned long long)total.stats.max_combined,frequency*1e9,(unsigned long long)timer_cost,
                total.cpu_ns/(double(elapsed)*box)*100);
    for (unsigned i=0;i<n;++i) std::printf("%s%u",i?",":"",o.cpus[i]);
    std::printf("],\"per_thread_ops_s\":[");
    for (unsigned i=0;i<n;++i) std::printf("%s%.3f",i?",":"",results[i].timed/o.seconds);
    std::puts("]}");
}
int main(int argc,char** argv) try {
    Options o;
    for (int i=1;i<argc;++i) {
        std::string k=argv[i];
        if (k=="--help") {
            std::puts("strictorder-ubench --cpus LIST [--scheme NONE|EXACT-1|EXACT-16|EPOCH]\n"
                      "  [--depth 1|16] [--writes 0.5|1.0] [--keys uniform|zipf] [--exec-ns 300]\n"
                      "  [--delta-us 2|5|10] [--seconds 5] [--repeat 0] [--seed 1]\n"
                      "  [--group-every 16 (0 disables)] [--blind-writes 0|1]\n"
                      "Groups reserve two consecutive M tickets; default writes reveal prior stamps."); return 0;
        }
        if (i+1==argc) throw std::runtime_error("missing option value");
        std::string v=argv[++i];
        if (k=="--cpus") o.cpus=cpu_list(v);
        else if (k=="--scheme") {
            o.name=v;
            if (v=="NONE") o.scheme=Scheme::None;
            else if (v=="EXACT-1") o.scheme=Scheme::Exact1;
            else if (v=="EXACT-16") o.scheme=Scheme::Exact16;
            else if (v=="EPOCH") o.scheme=Scheme::Epoch;
            else throw std::runtime_error("unknown scheme");
        } else if (k=="--depth") o.depth=integer(v);
        else if (k=="--exec-ns") o.exec_ns=integer(v);
        else if (k=="--delta-us") o.delta_us=integer(v);
        else if (k=="--group-every") o.group_every=integer(v);
        else if (k=="--repeat") o.repeat=integer(v);
        else if (k=="--seed") o.seed=integer(v);
        else if (k=="--seconds") o.seconds=std::stod(v);
        else if (k=="--writes") o.writes=std::stod(v);
        else if (k=="--keys" && (v=="uniform" || v=="zipf")) o.zipf=v=="zipf";
        else if (k=="--blind-writes" && (v=="0" || v=="1")) o.blind=v=="1";
        else throw std::runtime_error("unknown/invalid option: "+k);
    }
    validate_cpus(o.cpus);
    if (o.cpus.empty() || o.cpus.size()>128 || !o.depth || o.depth>16 || !o.exec_ns || o.exec_ns>1000000 ||
        !std::isfinite(o.seconds) || o.seconds<=0 || o.seconds>3600 || !std::isfinite(o.writes) || o.writes<=0 || o.writes>1 ||
        (o.delta_us!=2 && o.delta_us!=5 && o.delta_us!=10)) throw std::runtime_error("option outside supported range");
    run(o); return 0;
} catch (const std::exception& e) { std::fprintf(stderr,"%s\n",e.what()); return 1; }
