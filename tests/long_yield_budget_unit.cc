#include "src/core/long_yield_budget.h"
#include <cstdio>
#include <cstdlib>
#include <vector>
using namespace tomo;
static void require(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL longyield quantum: %s\n", message); std::exit(1); }
}
int main() {
    // Revision 6: use the same timestamp boundaries as owner admission/service.
    uint64_t now = 100;
    uint64_t service_end = now;
    now += 1000000000;
    long_yield_restart(service_end, now); // empty -> non-empty
    unsigned quiet_left = 16;
    auto quiet = long_yield_service(now - service_end, 50000, [&] { return now; },
        [&] { --quiet_left; now += 7000; return true; },
        [&] { return quiet_left != 0; });
    require(quiet.timed && quiet.slices == 8 && quiet_left == 8,
            "quiet second excluded: first quantum is Q and command yields");
    service_end = now;
    bool was_frozen = false;
    now += 1000000000;
    require(long_yield_freeze(service_end, was_frozen, now, true),
            "task freeze refuses service");
    now += 1000000000;
    require(!long_yield_freeze(service_end, was_frozen, now, false),
            "thaw permits service");
    quiet_left = 16;
    auto thaw = long_yield_service(now - service_end, 50000, [&] { return now; },
        [&] { --quiet_left; now += 7000; return true; },
        [&] { return quiet_left != 0; });
    require(thaw.timed && thaw.slices == 8 && quiet_left == 8,
            "task freeze excluded: first thaw quantum is Q and command yields");
    now = 0;
    unsigned left = 8;
    auto slice = [&] { --left; now += 7000; return true; };
    auto pending = [&] { return left != 0; };
    auto first = long_yield_service(0, 50000, [&] { return now; }, slice, pending);
    auto second = long_yield_service(0, 50000, [&] { return now; }, slice, pending);
    require(!left && first.slices + second.slices == 8,
            "S=0 eight 7us slices finish within two rotations");
    require(first.elapsed == 56000 && first.drained == 1,
            "floor grants 50us with at most one slice overshoot");
    now = 0; left = 100;
    auto wall = long_yield_service(200000, 50000, [&] { return now; },
        [&] { --left; now += 10000; return true; }, pending);
    require(wall.elapsed == 200000 && wall.timed == 1 && wall.slices == 20,
            "wall time S=200us grants 200us");
    now = 0;
    std::vector<unsigned> remaining(16, 8), completed;
    unsigned head = 0, turns = 0;
    while (head < remaining.size()) {
        auto result = long_yield_service(0, 50000, [&] { return now; }, [&] {
            now += 7000;
            if (!--remaining[head]) completed.push_back(head++);
            return true;
        }, [&] { return head < remaining.size(); });
        require(result.elapsed <= 56000, "sixteen commands cannot extend a quantum");
        require(result.slices == 8, "floor supplies eight slices each rotation");
        require(++turns <= 16, "continuous load cannot starve older commands");
    }
    for (unsigned i = 0; i < completed.size(); ++i)
        require(completed[i] == i, "arrival order is completion order");
    auto frozen = long_yield_service(200000, 50000, [&] { return now; },
        [] { return false; }, [] { return true; });
    require(!frozen.slices && !frozen.timed && !frozen.drained,
            "snapshot freeze stops without claiming a drained or timed quantum");
    now = 0; left = 100;
    auto arrival = long_yield_service(0, 50000, [&] { return now; },
        [&] { --left; now += 7000; return true; }, pending,
        [&] { return now >= 14000; });
    require(arrival.gave_way && arrival.slices == 2 && arrival.elapsed == 14000,
            "short arrival interrupts floor after current slice");
    left = 1;
    auto minimum = long_yield_service(0, 0, [&] { return now; }, slice, pending);
    require(minimum.slices == 1 && minimum.drained, "zero quantum still grants one slice");
    for (uint32_t rule : {2U, 0U, 1U}) {
        for (uint64_t since : {20000ULL, 100000ULL}) {
            now = 0;
            unsigned selected = rule, probes = 0;
            auto run = [&](bool busy) {
                const auto sampled = selected;
                return long_yield_service(since, 50000, [&] { return now; }, [&] {
                    now += 10000;
                    selected = (rule + 1) % 3; // a concurrent DEBUG update
                    return true;
                }, [] { return true; }, [&] { ++probes; return busy; }, sampled);
            };
            // Rule C: paused work is served as long as everything else took since its last
            // service, whether that was less than the quantum or more (EXPATH.2).
            const uint64_t guarantee = rule == 0 ? std::max(since, uint64_t(50000)) :
                rule == 1 ? 10000 : since;
            auto busy = run(true);
            require(rule != 0 || probes == 0, "rule A never inspects short work");
            require(busy.elapsed == guarantee, "each rule guaranteed share and short wait bound");
            require(busy.slices == guarantee / 10000, "rule is frozen throughout service");
            now = 0;
            const auto next_rule = selected;
            auto next = run(true);
            const auto expected = next_rule == 0 ? std::max(since, uint64_t(50000)) :
                next_rule == 1 ? 10000 : since;
            require(next.elapsed == expected, "updated rule takes effect at next service");
            selected = rule; now = 0;
            auto idle = run(false);
            require(idle.elapsed == std::max(since, uint64_t(50000)), "opportunistic upper bound");
            // A short arrival after the guarantee waits at most one slice;
            // an arrival at entry waits at most the guarantee plus slice overshoot.
            now = 0;
            auto arrival = long_yield_service(since, 50000, [&] { return now; },
                [&] { now += 7000; return true; }, [] { return true; },
                [] { return true; }, rule);
            require(arrival.elapsed >= (rule == 1 ? 1 : guarantee) &&
                    arrival.elapsed < guarantee + 7000, "slice overshoot bounds short wait");
            now = 0;
            std::vector<unsigned> done;
            unsigned front = 0, count = 3;
            while (front < 4) {
                long_yield_service(since, 50000, [&] { return now; }, [&] {
                    now += 10000;
                    if (!--count) { done.push_back(front++); count = 3; }
                    return true;
                }, [&] { return front < 4; }, [] { return true; }, rule);
            }
            require(done == std::vector<unsigned>({0,1,2,3}), "all rules complete oldest first");
        }
    }
    // Behind a pass of 15 ms with work waiting all the time: 15 ms of service, not one quantum,
    // and the first slice is told how much of it is left, so that it can be one long slice.
    now = 0;
    uint64_t told = 0;
    auto share = long_yield_service(15000000, 50000, [&] { return now; }, [&](uint64_t rest) {
        if (!told) told = rest;
        now += 1000000;
        return true;
    }, [] { return true; }, [] { return true; }, 2);
    require(share.elapsed == 15000000 && share.slices == 15 && share.gave_way && told == 15000000,
            "the guarantee is the time the others took, and a slice hears what is left of it");
    // Twenty such passes serve 300 ms of paused work; the fixed quantum served one millisecond.
    uint64_t served = 0;
    for (unsigned pass = 0; pass < 20; ++pass) {
        now = 0;
        served += long_yield_service(15000000, 50000, [&] { return now; }, [&](uint64_t) {
            now += 50000;
            return true;
        }, [] { return true; }, [] { return true; }, 2).elapsed;
    }
    require(served == 20 * 15000000ULL, "the share of paused work does not fall with the length of a pass");
    // The account: equal turns in the long run, whatever the lengths of the passes and of the slices.
    {
        LongYieldAccount account;
        uint64_t others = 0, paused = 0;
        unsigned served = 0;
        for (unsigned pass = 0; pass < 4000; ++pass) {  // passes of 1 us, slices of 4 us
            others += 1000;
            const auto turn = account.turn(1000, 4000, true);
            if (!turn) continue;
            ++served;
            paused += turn;
            account.settle(turn, true);
        }
        require(served == 1000 && paused == others, "short passes are carried over until they are worth a slice");
        account = {};
        others = paused = 0;
        for (unsigned pass = 0; pass < 1000; ++pass) {  // a slice cannot be cut and takes 100 us
            others += 7000;
            if (!account.turn(7000, 4000, true)) continue;
            paused += 100000;
            account.settle(100000, true);
        }
        require(paused <= others + 100000 && paused + 100000 >= others, "a slice that is too long is paid back");
        account = {};
        account.turn(5000, 4000, false);
        account.settle(1000000000, false);
        require(account.owed == 0 && account.turn(4000, 4000, true) == 4000, "what nobody else wanted is owed to nobody");
        account = {};
        require(account.turn(1, 0, true) == 1, "without a measured slice every turn is served");
        require(LongYieldAccount{}.turn(UINT64_MAX, 4000, true) > 0, "an absurd time does not wrap");
    }
    // Looking up costs one part in the width of a gather, whatever a look costs here: a pass that found nothing.
    for (uint64_t look : {600ULL, 1500ULL, 6000ULL}) {
        LongYieldQuiet quiet;
        require(quiet.span(15000000, true, 4000, 1) == 32 * 4000, "before the first look a pass counts up to one gather");
        uint64_t span = 0;
        for (unsigned i = 0; i < 1000; ++i) span = quiet.span(look, false, 4000, 1);
        require(span >= 32 * look && span <= 32 * look + 32, "then the last 32 looks together");
        require(quiet.span(15000000, true, 4000, 1) == span && quiet.span(1, true, 4000, 1) == span,
                "a pass that found work says nothing about a look");
        require(quiet.span(1, false, 4000, 1) > span * 15 / 16, "one very short look does not make every slice pay for a pass");
        require(quiet.span(9000000, false, 4000, 1) <= span + look, "one that was interrupted counts twice at most");
    }
    require(LongYieldQuiet{}.span(0, false, 0, 1) == 32, "a clock without resolution still gives a span");
    std::puts("longyield quantum: PASS");
}
