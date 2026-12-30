// How long a worker without work stays awake for the commands that wait at it (AwakeSpell in
// src/core/step_wait.h, docs/design/sleep-and-wakeup.md). Every small case of one line against the best choice made
// with knowledge of when the step comes: never more than twice its cost, however often other work
// comes in between. A rule that starts anew after such work fails.
#include "src/core/step_wait.h"
#include <cstdio>
#include <cstdlib>

using namespace tomo;

namespace {
void require(bool value, const char* what) {
    if (value) return;
    std::fprintf(stderr, "FAIL v13-awake: %s\n", what);
    std::exit(1);
}

struct Restarting : AwakeSpell {  // the control: other work gives a wait its whole time back
    void worked(uint64_t) { until = 0, waiting = false; }
};

// `commands` wait for a step that comes at `step`. Bit t of `work`: at time t the worker gets something else to
// do, which wakes it if it sleeps and takes no time. Returns what the wait costs: the time that the worker
// was awake for it, and if it sleeps when the step comes, a wake-up for each command.
template <class Spell>
uint64_t wait_costs(Spell& spell, uint64_t& now, uint64_t commands, uint64_t step, unsigned work, uint32_t ended) {
    uint64_t awake = 0;
    bool asleep = !spell.begin(now, commands, ended);
    for (uint64_t t = 0; t < step; ++t) {
        if (work >> t & 1) {
            spell.worked(now);
            asleep = !spell.begin(now, commands, ended);
        }
        if (!asleep && !spell.on(now)) asleep = !spell.begin(now, commands, ended);
        awake += !asleep;
        ++now;
    }
    spell.worked(now);
    return awake + (asleep && step ? commands * spell.cost : 0);
}

template <class Spell>
bool never_twice_the_best(uint64_t& cases) {
    for (uint64_t cost : {1, 2, 3})
        for (uint64_t commands : {1, 2, 3})
            for (uint64_t step = 0; step <= 12; ++step)
                for (unsigned work = 0; work < 1u << step; ++work) {
                    Spell spell;
                    spell.cost = cost;
                    uint64_t now = 1000;
                    // Two waits in a row: the first must leave nothing behind for the second.
                    for (uint32_t ended : {0u, 1u}) {
                        ++cases;
                        if (wait_costs(spell, now, commands, step, work, ended) > 2 * std::min(step, commands * cost))
                            return false;
                    }
                }
    return true;
}
}  // namespace

int main() {
    uint64_t cases = 0, control = 0;
    require(never_twice_the_best<AwakeSpell>(cases), "a wait costs more than twice the best choice");
    require(!never_twice_the_best<Restarting>(control), "the control that starts anew was not caught");

    AwakeSpell spell;
    require(!spell.begin(1, 5, 0), "awake without knowing what a wake-up costs");
    spell.woken(4000);
    require(spell.cost == 4000, "the first wake-up is the measure");
    require(!spell.begin(1, 0, 0), "awake although nobody waits");
    require(spell.begin(100, 3, 0) && spell.on(100 + 11999) && !spell.on(100 + 12000), "a wake-up for each command");
    require(!spell.begin(100 + 12000, 3, 0) && !spell.begin(200 + 12000, 3, 0), "sleeps when the time is used up");
    require(spell.begin(300 + 12000, 3, 1), "the next wait has its own time");
    spell.worked(300 + 12000 + 5000);
    require(spell.begin(50000, 3, 1) && !spell.on(50000 + 7000) && spell.on(50000 + 6999), "keeps what is left");
    spell.worked(50001);
    require(!spell.begin(60000, 0, 1) && spell.begin(70000, 1, 1), "a wait after a time without any");

    AwakeSpell usual;
    for (int i = 0; i < 100; ++i) usual.woken(i & 1 ? 3000 : 5000);
    require(usual.cost > 3000 && usual.cost < 5000, "the usual cost");
    const uint64_t before = usual.cost;
    usual.woken(20'000'000);
    require(usual.cost <= before + before / 8 + 1, "one late wake-up counts as twice the usual at most");
    for (int i = 0; i < 100; ++i) usual.woken(500);
    require(usual.cost < 600, "follows a machine that has become faster");
    std::printf("PASS v13-awake: %llu waits, never more than twice the best choice; the control fails\n",
                static_cast<unsigned long long>(cases));
}
