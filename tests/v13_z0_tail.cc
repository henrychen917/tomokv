// Drive the real search and price loop with synthetic costs: only the largest value tried wins, or
// none does. What is measured there holds for all larger values up to UINT32_MAX, beyond any trial.
#include "src/net/zc_calibrate.h"
#include <cassert>
using namespace tomo;
using namespace tomo::zc;

int main() {
    for (bool win : {true, false}) {
        Receipt r{-1};
        r.upper = UINT32_MAX;
        SocketTrial wire(r, 3, kRobWindow, 4096);
        uint64_t tick = 1;
        unsigned calls = 0;
        uint32_t size = 0;
        auto clock = [&] {
            // Every four runs are a copy, two loans and a copy. Two calls per run: start and finish.
            const unsigned run = calls / 2 % 4;
            const bool copy = run == 0 || run == 3;
            return tick += calls++ % 2 && copy == (win && size == 3) ? 3 : 1;
        };
        r.effective = crossover(1, 3, [&](uint32_t n) {
            size = n;
            return study::price(wire, r, 64, 1, n, Arm::Loan, clock, [] { return true; }).pays();
        });
        r.tested = 3;
        std::printf("win=%d tested=%u effective=%u status=%s\n", win, r.tested, r.effective, r.status());
        if (r.failure || r.effective != (win ? 3u : 0u)) return 1;
        Generation live;
        assert(live.apply(r, false) && !live.lend(2) && live.lend(UINT32_MAX) == win);
    }
}
