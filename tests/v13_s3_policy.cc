#include "src/core/long_yield_budget.h"
#include "src/core/round.h"
#include <cstdio>
#include <cassert>
using namespace tomo;
// Turns of a worker on which others always wait: each begins with a piece or a little more, and goes to commands
// of `rows` units, `cost` ns each and `fixed` ns per slice. Returns the slices per turn after a warm-up.
template<class Rule>
double slices_per_turn(Rule rule, uint64_t cost, uint64_t fixed, uint64_t rows, uint64_t threshold, uint64_t piece) {
    uint64_t left = rows, slices = 0;
    constexpr unsigned kWarm = 32, kTurns = 256;
    for (unsigned turn = 0; turn < kWarm + kTurns; ++turn) {
        for (uint64_t grant = piece + turn % 7 * piece / 7; grant;) {
            const uint64_t done = std::min<uint64_t>(rule.issue(UINT64_MAX, grant), left);
            const uint64_t elapsed = done * cost + fixed;
            rule.observe(done, elapsed, 1, threshold, piece);
            slices += turn >= kWarm;
            left -= done;
            if (!left) left = rows;
            grant -= std::min(grant, elapsed);
        }
    }
    return double(slices) / kTurns;
}
// The rule until 28 Dec 2026: one unit while no rate is known, and only slices with all units teach.
struct UnitsOnly : slices::Target {
    uint32_t issue(uint64_t left, uint64_t grant) const {
        return previous ? Target::issue(left, grant) : uint32_t(std::min<uint64_t>(left, 1));
    }
    void observe(uint64_t actual, uint64_t elapsed, uint64_t tick, uint64_t threshold, uint64_t piece) {
        if (actual >= units || elapsed >= piece) Target::observe(actual, elapsed, tick, threshold, piece);
    }
};
// Whatever the target has learned before: nothing yet, a slice that was stopped for a hundred times its time,
// or a threshold that was much larger then. A turn is a few slices, not one for every unit.
template<class Rule>
double worst_start() {
    double worst = 0;
    for (uint64_t cost : {2, 12, 90, 700})
        for (uint64_t fixed : {20, 100})
            for (uint64_t rows : {40, 500, 100000})
                for (uint64_t piece : {700, 3000, 14000})
                    for (uint64_t threshold : {piece, 5 * piece})
                        for (unsigned start = 0; start < 4; ++start) {
                            Rule rule;
                            rule.units = start == 3 ? 1 : rounds::width;
                            const uint64_t units = std::max<uint64_t>(1, threshold / cost);
                            if (start == 1) rule.observe(std::max<uint64_t>(units, rule.units), 100 * units * cost, 1, threshold, piece);
                            if (start == 2) rule.observe(std::max<uint64_t>(units, rule.units), 100 * units * cost, 1, 50 * threshold, piece);
                            // A command of fewer units than the turn holds is a slice of its own.
                            const double commands = 2.0 * piece / double(rows * cost + fixed);
                            worst = std::max(worst, slices_per_turn(rule, cost, fixed, rows, threshold, piece) - 2 * commands);
                        }
    return worst;
}
// Whether reads of `units` units of 10 ns are set aside, `others` ordinary commands for each window of them; the
// count of the ordinary commands comes a gather at a time. The share of the reads after the first windows.
double set_aside(uint64_t units, uint64_t others_per_window, uint64_t pass) {
    slices::Aside aside;
    slices::Target target;
    target.previous = 100, target.ns = 1000;
    aside.pass = pass;
    constexpr uint32_t kWindow = slices::Aside::kWindow;
    uint64_t ordinary = 0, away = 0;
    for (uint32_t i = 0; i < 4 * kWindow; ++i) {
        const bool pays = aside.pays(target, units);
        ordinary += !pays;  // it runs as an ordinary command
        ordinary += (i + 1) * others_per_window / kWindow - i * others_per_window / kWindow;
        aside.ordinary = ordinary / rounds::width * rounds::width;
        away += i >= 2 * kWindow && pays;
    }
    return double(away) / (2 * kWindow);
}
int main() {
    unsigned failures=0;
    auto check = [&](bool pass, const char* label) {
        std::printf("%s %s\n",pass?"ok":"FAIL",label);
        failures += !pass;
    };
    const double now_worst = worst_start<slices::Target>(), before_worst = worst_start<UnitsOnly>();
    std::printf("slices per turn, the worst start: %.1f; when only full slices teach: %.1f\n", now_worst, before_worst);
    check(now_worst <= 8, "no start leaves a turn in crumbs");
    check(before_worst > 16, "the rule before is caught");
    // A pass is 1000 ns. Reads of 2500 ns: alone they are answered as they come, beside many short commands not.
    constexpr uint64_t kW = slices::Aside::kWindow;
    check(set_aside(250, 0, 1000) == 0 && set_aside(99 * rounds::share, 0, 1000) == 0, "reads that are all alike are never set aside");
    check(set_aside(250, 10 * kW, 1000) == 1 && set_aside(250, kW, 1000) == 1, "short commands behind a read go first");
    check(set_aside(150, kW, 1000) == 0, "but not where the pause would take longer than it saves");
    check(set_aside(100 * rounds::share, 0, 1000) == 1, "a read of B passes is set aside in any case");
    check(set_aside(250, 0, 0) == 1, "without a pass that was measured the first ones are measured");
    // An unchanged clock must not admit the entire captured set for free.
    unsigned left = rounds::width;
    const auto turn = long_yield_service(0, 1, [] { return uint64_t(7); },
        [&] { --left; return true; }, [&] { return left != 0; }, [] { return false; }, 2);
    check(turn.elapsed >= 1 && turn.slices==1 && turn.timed,"one tick per completed slice");
    uint64_t now=0;
    unsigned polls=0;
    left=rounds::width;
    const auto busy = long_yield_service(3, 7, [&] { return now; },
        [&] { now+=2; --left; return true; }, [&] { return left != 0; },
        [&] { ++polls; return true; }, 2);
    check(busy.elapsed==4 && busy.slices==2 && busy.gave_way && polls==1,"c1 guarantee and overshoot");
    left=rounds::width;
    const auto spare = long_yield_service(1, 2, [&] { return now; },
        [&] { ++now; --left; return true; }, [&] { return left != 0; },
        [] { return false; }, 2, [&]{return left > rounds::width-5;});
    check(spare.slices==5 && spare.elapsed==5,"spare readiness rechecked each unit");
    for (auto unit : {uint64_t{1},uint64_t{8},uint64_t{64}}) {
        slices::Target t;
        const uint64_t goal = rounds::width*unit;
        for (unsigned i=0; i<rounds::width; ++i) {
            const auto issued = t.issue(UINT32_MAX);
            if (!i && issued!=1) std::abort();
            t.observe(issued,issued*unit,1,goal);
        }
        check(t.units==rounds::width && t.issue(UINT32_MAX,3*unit)==3 &&
              t.issue(UINT32_MAX,0)==1,"stable target, predicted fit and mandatory progress");
        const auto ns = t.ns;
        for (unsigned i=0; i<rounds::width; ++i) {
            t.observe(t.issue(UINT32_MAX,unit),UINT64_MAX,1,goal);
            t.observe(t.issue(2),0,1,goal);
        }
        check(t.units==rounds::width && ns==t.ns,"budget truncation and short tails never train");
        t.observe(t.units,UINT64_MAX,1,goal);
        check(t.units==1,"an overrun is believed at once");
        unsigned slices = 0;
        for (; t.units<rounds::width; ++slices) t.observe(t.units,0,unit,UINT64_MAX);
        check(slices==std::bit_width(rounds::width)-1 && t.ns==unit,"and the way back doubles, with the tick as floor");
        // What rows of one size teach is not applied to rows of another.
        check(slices::sized(slices::List,16*100,100)!=slices::sized(slices::List,(1<<20)*100ull,100) &&
              slices::sized(slices::List,20*100,100)==slices::sized(slices::List,20*100000,100000) &&
              slices::sized(slices::Probe,UINT64_MAX,1)<slices::Kinds && slices::sized(slices::List,0,7)==slices::List,
              "a target per size of a row, whatever the number of rows");
    }
    left=rounds::width;
    const auto full = long_yield_service(0,7,[&]{return now;},[&](uint64_t grant) {
        if (grant!=7-2*(rounds::width-left)) std::abort();
        now+=2;
        --left;
        return true;
    },[&]{return left!=0;},[]{return true;},0);
    check(full.slices==4 && full.elapsed==8 && full.timed,"deep service debits full last overshoot");
    return failures ? 1 : 0;
}
