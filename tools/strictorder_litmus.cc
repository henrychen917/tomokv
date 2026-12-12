// Native x86 announce/advance/scan/completion litmus. No server code.
// Each pair repeats on fresh state; the barrier is OUTSIDE the tested window.
#include "strictorder_support.h"
#include <barrier>
#include <thread>

using namespace strictorder;
struct alignas(64) Pair {
    alignas(64) std::atomic<uint64_t> epoch{1};
    alignas(64) std::atomic<uint64_t> announce{idle};
    std::atomic<bool> active{false};
    std::atomic<unsigned> issued[3]{};
    alignas(64) std::atomic<unsigned> done[3]{};
    alignas(64) std::atomic<unsigned> applied{0};
    alignas(64) std::atomic<uint64_t> omega{0};
    uint64_t tag=0, closed=0, first=0;
    unsigned applied_at_close=0;
    bool i2=false;
    uint64_t iterations=0, i1_failures=0, i2_failures=0, old_tags=0,new_tags=0,missed=0,known_active=0;
    void finish() {
        i1_failures+=closed>=tag && applied_at_close<2;
        i2_failures+=i2;
        old_tags+=tag==1; new_tags+=tag==2; missed+=first==2;
        known_active+=(iterations&2)!=0;
        ++iterations;
        epoch.store(1,relaxed); announce.store(idle,relaxed);
        active.store((iterations&2)!=0,relaxed); // Alternate new and already-active IOs.
        for (unsigned i=0;i<3;++i) { issued[i].store(0,relaxed); done[i].store(0,relaxed); }
        applied.store(0,relaxed); omega.store(0,relaxed);
    }
};
int main(int argc,char** argv) try {
    uint64_t iterations=1000000,seed=1; unsigned delay_mask=7;
    std::vector<unsigned> cpus;
    for (int i=1;i<argc;++i) {
        std::string k=argv[i];
        if (k=="--help") {
            std::puts("strictorder-litmus --cpus LIST [--iterations TOTAL=1000000] [--seed 1] [--delay-mask 7]\n"
                      "One IO/steward pair per two distinct physical cores; total includes all pairs."); return 0;
        }
        if (i+1==argc) throw std::runtime_error("missing option value");
        std::string v=argv[++i];
        if (k=="--cpus") cpus=cpu_list(v);
        else if (k=="--iterations") iterations=integer(v);
        else if (k=="--seed") seed=integer(v);
        else if (k=="--delay-mask") delay_mask=integer(v);
        else throw std::runtime_error("unknown option: "+k);
    }
    validate_cpus(cpus);
    if (cpus.empty() || cpus.size()%2 || iterations<cpus.size()/2 || delay_mask>1023)
        throw std::runtime_error("require an even nonempty CPU list, enough iterations, delay-mask <= 1023");
    const unsigned pairs=cpus.size()/2;
    for (unsigned i=0;i<pairs;++i)
        if (sysfs(cpus[i*2],"cache/index3/id")==sysfs(cpus[i*2+1],"cache/index3/id"))
            throw std::runtime_error("each litmus pair must occupy different L3/CCX domains");
    auto states=std::make_unique<Pair[]>(pairs); std::vector<std::thread> outer;
    const auto begin=ns();
    for (unsigned id=0;id<pairs;++id) outer.emplace_back([&,id] {
        auto& p=states[id]; auto rounds=iterations/pairs+(id<iterations%pairs);
        auto finish=[&]() noexcept { p.finish(); };
        std::barrier boundary(2,finish);
        std::thread io([&] {
            pin(cpus[id*2]); uint64_t rng=(seed+id*17+1)|1;
            auto delay=[&] { spin_delay(rng,delay_mask); };
            for (uint64_t i=0;i<rounds;++i) {
                delay(); if (!p.active.load(relaxed)) p.active.store(true,sc);
                delay(); auto e0=p.epoch.load(sc);
                delay(); p.announce.store(e0,sc);
                delay(); p.tag=p.epoch.load(sc);
                delay(); p.i2=p.tag<=p.omega.load(sc);
                // Alternate completion before/after sealing: done may exceed
                // issued only while this parse pass is still announced.
                if (i&1) {
                    delay(); p.applied.fetch_add(1,relaxed);
                    delay(); p.done[p.tag].fetch_add(1,sc);
                }
                delay(); p.issued[p.tag].store(2,relaxed);
                delay(); p.announce.store(idle,release);
                if (!(i&1)) {
                    delay(); p.applied.fetch_add(1,relaxed);
                    delay(); p.done[p.tag].fetch_add(1,sc);
                }
                delay(); p.applied.fetch_add(1,relaxed);
                delay(); p.done[p.tag].fetch_add(1,sc);
                boundary.arrive_and_wait();
            }
        });
        pin(cpus[id*2+1]); uint64_t rng=(seed+id*71+999)|1;
        auto delay=[&] { spin_delay(rng,delay_mask); };
        for (uint64_t i=0;i<rounds;++i) {
            delay(); auto et=p.epoch.load(sc)+1;
#ifdef STRICTORDER_NEGATIVE_CONTROL
            p.epoch.store(et,release); // negative-control: no StoreLoad fence
#else
            p.epoch.store(et,sc);
#endif
            delay();
#ifndef STRICTORDER_NEGATIVE_CONTROL
            std::atomic_thread_fence(sc);
#endif
            delay(); uint64_t first=et;
            if (p.active.load(sc)) {
                delay(); auto a=p.announce.load(sc);
                if (a!=idle) first=std::min(first,a);
                for (uint64_t e=1;e<first;++e) {
                    delay(); auto d=p.done[e].load(sc);
                    delay(); auto issued=p.issued[e].load(relaxed);
                    if (d!=issued) { first=e; break; }
                }
            }
            p.first=first;
            delay(); p.omega.store(first-1,sc);
            delay(); p.closed=first-1; p.applied_at_close=p.applied.load(acquire);
            boundary.arrive_and_wait();
        }
        io.join();
    });
    for (auto& t:outer) t.join();
    auto elapsed=ns()-begin;
    uint64_t total=0,i1=0,i2=0,old=0,fresh=0,missed=0,known=0;
    for (unsigned i=0;i<pairs;++i) {
        total+=states[i].iterations; i1+=states[i].i1_failures; i2+=states[i].i2_failures;
        old+=states[i].old_tags; fresh+=states[i].new_tags; missed+=states[i].missed;
        known+=states[i].known_active;
    }
#ifdef STRICTORDER_NEGATIVE_CONTROL
    const char* arm="negative-control";
#else
    const char* arm="amended";
#endif
    std::printf("{\"tool\":\"strictorder-litmus\",\"arm\":\"%s\",\"iterations\":%llu,\"pairs\":%u,"
                "\"seconds\":%.6f,\"iterations_per_second\":%.3f,\"estimated_1e8_seconds\":%.3f,"
                "\"I1_failures\":%llu,\"I2_failures\":%llu,\"old_tags\":%llu,\"new_tags\":%llu,"
                "\"scan_first_2\":%llu,\"known_active_iterations\":%llu,\"seed\":%llu,\"delay_mask\":%u,\"status\":\"%s\",\"cpus\":[",
                arm,(unsigned long long)total,pairs,elapsed/1e9,total/(elapsed/1e9),elapsed/1e9*1e8/total,
                (unsigned long long)i1,(unsigned long long)i2,(unsigned long long)old,
                (unsigned long long)fresh,(unsigned long long)missed,(unsigned long long)known,(unsigned long long)seed,delay_mask,
                i1+i2?"VIOLATION":
#ifdef STRICTORDER_NEGATIVE_CONTROL
                "NO_VIOLATION_OBSERVED"
#else
                "PASS"
#endif
                );
    for (unsigned i=0;i<cpus.size();++i) std::printf("%s%u",i?",":"",cpus[i]);
    std::puts("]}");
    std::fflush(stdout);
    check(total==iterations && old && fresh && missed && known && known<total,"litmus windows must be exercised");
#ifndef STRICTORDER_NEGATIVE_CONTROL
    check(!i1 && !i2,"I1/I2 announce protocol");
#endif
    return i1+i2?2:0;
} catch (const std::exception& e) { std::fprintf(stderr,"%s\n",e.what()); return 1; }
