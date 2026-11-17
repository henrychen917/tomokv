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
            const uint64_t guarantee = rule == 0 ? std::max(since, uint64_t(50000)) :
                rule == 1 ? 10000 : std::min(since, uint64_t(50000));
            auto busy = run(true);
            require(rule != 0 || probes == 0, "rule A never inspects short work");
            require(busy.elapsed == guarantee, "each rule guaranteed share and short wait bound");
            require(busy.slices == guarantee / 10000, "rule is frozen throughout service");
            now = 0;
            const auto next_rule = selected;
            auto next = run(true);
            const auto expected = next_rule == 0 ? std::max(since, uint64_t(50000)) :
                next_rule == 1 ? 10000 : std::min(since, uint64_t(50000));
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
    std::puts("longyield quantum: PASS");
}
