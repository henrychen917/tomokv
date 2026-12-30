// Held-back commands get their turn: docs/design/long-reads.md, over the real account.
//
// One owner. A pass of the others takes up to S, then long work may get a turn (LongYieldAccount). Within a turn
// it begins a held read or goes on with a paused one, whichever kind had less time (r7::HeldSides). In a pass a
// held read may have to begin because a write behind it cannot wait: that time counts for neither side. Every
// sequence of pass lengths and unit lengths of small sizes is tried, with everybody waiting all the time:
//   half       the turns and the others differ by one gather or one unit after every pass
//   a turn     comes as soon as the last overrun is paid back and one gather is owed
//   both       beginning and going on differ by one turn or one unit
//   in order   a held read has begun after four times the beginning before it, and a constant
// None of these grows with the length of the run. Then the rules that this replaced, and each rule left out: in
// every one of them something does.
#include "src/core/reorder_held.h"
#include "src/core/long_yield_budget.h"
#include <cstdio>

using namespace tomo;
namespace {
int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
    failures += !ok;
}

constexpr int64_t T = 4;                       // the time of one gather, and of the shortest slice
constexpr int64_t passes[] = {1, T, 6 * T};    // a pass of the others: short, one gather, long
constexpr int64_t units[] = {1, T, 5 * T};     // beginning a held read: a small one, one slice, one that cannot pause
constexpr int64_t S = 6 * T, U = 5 * T;        // the longest of each

struct Rules {
    bool pay_back = true;   // a turn that took longer is paid back
    bool carry = true;      // a turn that is not worth a slice yet is carried over
    bool sides = true;      // beginning and going on: who had less time. Else beginning always first
    bool apart = true;      // what had to begin in a pass counts for nobody. Else it is time of the others
    int64_t quantum = 0;    // the rule before: at most so much per pass, whatever a pass takes
};
struct Bounds { int64_t half = 0, sides = 0, late = 0, order = 0; };

struct Owner {
    LongYieldAccount account;
    r7::HeldSides sides;
    int64_t others = 0, begun = 0, went_on = 0, waited = 0;

    void step(int64_t pass, int64_t unit, const Rules& rules, Bounds& worst) {
        const int64_t forced = unit == U ? U : 0;  // beside the longest reads one has to begin in every pass
        others += pass;
        waited += pass;
        auto length = int64_t(account.turn(uint64_t(pass + (rules.apart ? 0 : forced)), uint64_t(T), true));
        if (rules.quantum) length = std::min(pass, rules.quantum);
        if (!length && !rules.carry) account = {};
        int64_t served = 0;
        const auto before = begun;
        while (served < length) {
            const bool begin = !rules.sides || sides.begins(true, true);
            // Who goes on gets what is left of the turn, and no slice is shorter than one gather.
            const auto took = begin ? unit : std::max(T, length - served);
            sides.took(begin, uint64_t(took));
            (begin ? begun : went_on) += took;
            served += took;
        }
        if (served) {
            waited = 0;
            if (rules.pay_back) account.settle(uint64_t(served), true);
            else account = {};
        }
        worst.half = std::max(worst.half, std::abs(others - begun - went_on));
        worst.sides = std::max(worst.sides, std::abs(begun - went_on));
        worst.late = std::max(worst.late, waited);
        if (begun > before) worst.order = std::max(worst.order, others + begun + went_on - 4 * begun);
    }
};

// Every sequence of `depth` passes and units, and after each of them every single one of these `more` times again.
void explore(unsigned depth, unsigned more, const Rules& rules, const Owner& owner, Bounds& worst) {
    for (auto pass : passes)
        for (auto unit : units) {
            auto next = owner;
            if (depth) {
                next.step(pass, unit, rules, worst);
                explore(depth - 1, more, rules, next, worst);
            } else {
                for (unsigned i = 0; i < more; ++i) next.step(pass, unit, rules, worst);
            }
        }
}
Bounds explore(unsigned depth, unsigned more, const Rules& rules = {}) {
    Bounds worst;
    explore(depth, more, rules, {}, worst);
    return worst;
}
void control(const Rules& rules, int64_t Bounds::* of, const char* what) {
    check(explore(2, 800, rules).*of >= 3 * (explore(2, 200, rules).*of), what);
}
}

int main() {
    const auto now = explore(5, 200), later = explore(2, 5000);
    std::printf("one gather %ld, passes up to %ld, units up to %ld: half %ld, both %ld, a turn %ld, in order %ld\n",
                T, S, U, now.half, now.sides, now.late, now.order);
    check(now.half <= std::max(T, U), "long work and the others get equal time, whatever passes and units take");
    check(now.late <= U + T, "a turn comes as soon as the last overrun is paid back and one gather is owed");
    check(now.sides <= std::max(T + S, U), "beginning and going on get equal time");
    check(now.order <= 3 * (T + S), "a held read has begun after four times the beginning before it, and a constant");
    check(later.half <= now.half && later.sides <= now.sides && later.late <= now.late && later.order <= now.order,
          "and 5000 passes are no worse than 200");

    LongYieldAccount alone;
    check(alone.turn(1, T, false) == 1 && (alone.settle(1000, false), !alone.owed) && !alone.turn(0, T, false) && !alone.owed,
          "with nobody waiting long work goes on, and owes nothing");
    r7::HeldSides one;
    one.took(true, 1000);
    const bool whole = one.begins(true, false) && !one.begins(false, true) && !one.begins(true, true);
    one.turn(false);
    check(whole && one.begins(true, true), "one kind alone takes the whole turn, and owes nothing afterwards");

    control({.quantum = T}, &Bounds::half, "control: a fixed amount per pass falls behind for ever");
    control({.pay_back = false}, &Bounds::half, "control: long units that are not paid back take more than half for ever");
    control({.carry = false}, &Bounds::half, "control: short passes that are not carried over never add up to a turn");
    control({.sides = false}, &Bounds::sides, "control: beginning always first, and what has begun is never finished");
    control({.apart = false}, &Bounds::half, "control: reads that had to begin counted as time of the others take more than half for ever");
    return failures != 0;
}
