// The price of a move (pull::Debt) and the choice of connections (pull::Connections), by themselves. No workers
// and no clocks. The rule as a whole runs in tests/v13_balance_model.cc and tests/v13_level_unit.cc.
#include "src/core/weighted_lb.h"
#include "src/core/pull_measure.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#if __has_include("src/core/pull.h")
#include "src/core/pull.h"
#endif
using namespace tomo;
using namespace tomo::pull;

static int errors;
static void check(bool ok, const char* name) {
    printf("%s %s\n", ok ? "ok" : "FAIL", name);
    errors += !ok;
}

// BAL.3. A move that is given up leaves its cost for the next attempt to earn, once. However often a pair fails,
// the price is what a move costs plus the last failure, and one success clears it: nothing doubles, nothing adds
// up, and no history locks a pair out.
static void failures() {
    constexpr uint64_t ms = 1'000'000;
    const Debt::Cost cold{4*ms,0};
    Debt debt;
    check(debt.base(cold,1).total(0) == 4*ms && !debt.failed, "before anybody measured: the first estimate");
    uint64_t most = 0;
    for (unsigned n = 1; n <= 60; ++n) {
        debt.failure(n % 2 ? 3*ms : ms);
        most = std::max(most,debt.base(cold,1).total(0) + debt.failed);
    }
    check(most == 7*ms && debt.failed == ms, "60 failures: the price is the cost and the last failure, never more");
    debt.success(1,{2*ms,0},2*ms,100*ms,0.5);
    check(!debt.failed && debt.base(cold,1).total(0) == 2*ms && debt.base(cold,-1).total(0) == 2*ms,
          "a success clears the failure and sets the measured cost, for the way back as well");
    debt.failure(5*ms);
    check(debt.failed == 5*ms && debt.base(cold,1).total(0) == 2*ms, "a failure leaves the cost alone");
}

// Whoever names a shard while it is sealed waits, so a move costs by how often its shard is named, whichever shard
// moved last: a hot one is dear, a cold one cheap.
static void popular() {
    constexpr uint64_t ms = 1'000'000;
    Debt debt;
    // The last one was named by a command a us, held up others for 3 ms in all, and took 1 ms itself.
    debt.success(1,{1*ms,3.0*double(ms)/1e-3},4*ms,10*ms,1);
    const auto cost = debt.base({},1);
    check(cost.total(1e-3) == 4*ms, "the same shard again: what it cost");
    check(cost.total(3e-2) == 91*ms, "one that is named 30 times as often holds up 30 times as many");
    check(cost.total(0) == 1*ms, "one that nobody names costs its own time");
    check(cost.total(1e30) < UINT64_MAX/2, "no wrap");
}

// A move that is undone before it has paid for itself: the way back has to earn what the way there has not earned
// yet, at the rate it promised. That part falls to nothing as long as the placement lasts.
static void undone() {
    constexpr uint64_t ms = 1'000'000;
    Debt debt;
    debt.success(1,{10*ms,0},10*ms,1000*ms,2.0);  // cost 10 ms of waiting, promised 2 ns of wait saved per ns
    check(debt.unearned(1,1001*ms) == 0, "the same direction owes nothing");
    check(debt.unearned(-1,1000*ms) == 10*ms, "undone at once: all of it");
    check(debt.unearned(-1,1002*ms) == 6*ms, "after 2 ms it has earned 4 ms");
    check(debt.unearned(-1,1005*ms) == 0 && debt.unearned(-1,5000*ms) == 0, "after 5 ms it is paid, for good");
    Debt useless;
    useless.success(-1,{10*ms,0},10*ms,1000*ms,0.0);  // promised nothing: it never earns
    check(useless.unearned(1,9000*ms) == 10*ms, "a move that earns nothing leaves its whole cost on the way back, no more");
    Ratio cheaper{0.5,1}, dearer{3,2};
    check(cheaper.dearer() == 1 && dearer.dearer() == 1.5, "a unit is never taken to be cheaper at its new place");
}

// Which connections leave together: the busiest first, as many as the part allows, and one in any case.
static void bundle() {
    std::vector<Census> before{{1,100},{2,100},{3,100},{4,100},{6,50}}, after{{1,400},{2,150},{3,100},{4,200},{5,900},{6,60}};
    Connections bid;
    const auto all = [](const Connections::Item&) { return false; };  // nobody stays
    bid.choose(before,after,1000,0.42,all);
    check(bid.count == 2 && bid.order[0].id == 1 && bid.order[1].id == 4 && bid.commands == 400,
          "the two busiest fit into 42% of 1000 commands, the third would not");
    bid.choose(before,after,1000,0.05,all);
    check(bid.count == 1 && bid.order[0].id == 1, "one in any case");
    bid.choose(before,after,1000,1.0,all);
    check(bid.count == 4, "a silent connection and a new one are no relief");
    bid.choose(before,after,1000,0.42,[](const Connections::Item& row) { return row.id == 1; });
    check(bid.count == 3 && bid.order[0].id == 4 && bid.order[1].id == 2 && bid.order[2].id == 6 && bid.commands == 160,
          "the busiest one stays at home: the next ones leave in its place");
    bid.choose(before,after,1000,1.0,[](const Connections::Item&) { return true; });
    check(!bid.count && !bid.commands, "all stay at home: nobody leaves");
    bid.choose(before,before,1000,1.0,all);
    check(!bid.count && bid.order.empty(), "nobody sent anything: nobody to move");
}

int main() {
    failures();
    popular();
    undone();
    bundle();
    return errors != 0;
}
