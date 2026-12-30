// Exact virtual-clock trace of the production estimator and service gate.
// This unit does not time a machine instruction or infer a wire latency.
#include "src/core/long_yield_budget.h"
#include "src/core/round.h"
#include <cstdio>
#include <cstdlib>
using namespace tomo;
static void require(bool ok,const char* what) {
    if (!ok) {
        std::fprintf(stderr,"FAIL %s\n",what);
        std::exit(1);
    }
}
static void trace(uint64_t history) {
    constexpr uint64_t B=rounds::width;
    rounds::Cost clock;
    clock.seed(1,history*B);
    auto& model = slices::targets[slices::Bits];
    model = {};
    slices::tick=clock.tick;
    slices::threshold=clock.threshold();
    const uint64_t T=clock.threshold();
    uint64_t now=0;
    auto step=[&](const char* phase,uint64_t remaining,uint64_t left,uint64_t prologue) {
        const auto start=now;
        const auto before=model.units;
        const auto fit=remaining==UINT64_MAX ? before :
            (model.previous ? remaining*model.previous/model.ns : 1);
        const auto issued=model.issue(left,remaining);
        // Without a grant one threshold; with one, what fits it: less or more than a threshold.
        const auto expected=remaining==UINT64_MAX ? std::min<uint64_t>(before,left) :
            std::min<uint64_t>(std::min<uint64_t>(left,UINT32_MAX),std::max<uint64_t>(fit,1));
        require(issued==expected && issued,"exact issue and mandatory progress");
        now+=prologue+issued;
        slices::Measurement{slices::Bits,issued}.finish(start,now);
        const auto excess=now-start>remaining ? now-start-remaining : 0;
        std::printf("step history=%lu phase=%s T=%lu grant=%lu fit=%lu target=%u issued=%u "
                    "prologue=%lu service=%lu excess=%lu next=%u\n",history,phase,T,
                    remaining,fit,before,issued,prologue,now-start,excess,model.units);
    };
    step("first",UINT64_MAX,UINT64_MAX,T);
    require(model.ns==T+1 && model.units==1,"include prologue and first vector");
    for (unsigned n=0; model.units<T && n<B; ++n)
        step("full",UINT64_MAX,UINT64_MAX,0);
    step("settled",UINT64_MAX,UINT64_MAX,0);
    require(model.units==T && model.previous==T && model.ns==T,"settled full target");
    const auto guarantee=T/2;
    // Under pressure, the first issued fragment fits the previous price.
    // Charge one tick of newly arrived overhead. No further slice may start.
    const auto busy=long_yield_service(guarantee,T,[&]{return now;},
        [&](uint64_t grant) {
            require(grant==guarantee,"busy remaining");
            step("competing",grant,UINT64_MAX,clock.tick);
            return true;
        },[]{return true;},[]{return true;},2);
    require(busy.gave_way && busy.slices==1 && busy.elapsed==guarantee+clock.tick,
            "charge observed overshoot");
    step("progress",0,UINT64_MAX,0);
    step("tail",UINT64_MAX,T-1,0);
    require(model.units==T && model.ns==T && model.previous==T,
            "grants and tails do not train");
    require(!clock.eligible && clock.current==history && clock.reference==history,
            "continuation-only interval leaves the ordinary history alone");
    // Behind a long pass the guarantee is several thresholds (EXPATH.2): one slice of as many, not
    // one threshold at a time, and a slice that long tells the rate like a full one.
    if (4*T <= UINT32_MAX) {
        const auto before=now;
        step("share",4*T,UINT64_MAX,0);
        require(now-before==4*T && model.units==T && model.previous==4*T && model.ns==4*T,
                "a grant of four thresholds is one slice of four and trains the target");
    }
    std::printf("ok virtual ordinary=%lu target=%u busy=%lu excess=%lu\n",
                history,model.units,busy.elapsed,busy.elapsed-guarantee);
}
int main() {
    trace(1);
    trace(rounds::width);
}
