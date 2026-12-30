// The production cleanup scan, interrupted between any two loads. Two readers,
// two commits and two sweeps in every order. A reader may spend arbitrarily
// many steps with a provisional cut lower than the one it will confirm.
#include "src/core/cleanup_floor.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <set>

namespace {
using tomo::CleanupFloor;
constexpr std::array<unsigned, 2> workers{1, 0};
struct Reader {
    unsigned step = 0;
    uint64_t cut = 0, slot = UINT64_MAX;
    auto operator<=>(const Reader&) const = default;
};
struct State {
    std::array<Reader, 2> readers{};
    uint64_t now = 0, passed = 0;
    unsigned scans = 0, loads = 0;
    uint64_t cutoff = UINT64_MAX, floor = UINT64_MAX;
    unsigned position = 0;
    std::array<uint64_t, workers.size()+1> observed{};
    auto operator<=>(const State&) const = default;
};
std::set<State> reached;
unsigned hits, changed, incomplete;

void need(bool ok, const char* why) {
    if (!ok) {
        std::fprintf(stderr, "FAIL cleanup floor: %s\n", why);
        std::exit(1);
    }
}

// Replay earlier reads of a partial scan and supply exactly one new load.
// If the header asks for another, ignore its tentative result and let the
// model schedule that step. The header only writes its private result.
struct Scan {
    State& next;
    mutable unsigned calls = 0;
    struct Slot {
        const Scan& scan;
        unsigned io;
        uint64_t load(std::memory_order order) const {
            need(order == std::memory_order_seq_cst, "slot must join the confirmation order");
            auto& s = scan.next;
            const auto n = scan.calls++;
            if (n < s.loads) return s.observed[n];
            if (n > s.loads) return UINT64_MAX;
            need(n < s.observed.size(), "one witness and at most one complete scan");
            return s.observed[n] = s.readers[io].slot;
        }
    };
    Slot operator[](unsigned io) const { return {*this, io}; }
};

void visit(const State& s) {
    if (!reached.insert(s).second) return;
    for (const auto& r : s.readers)
        if (r.step == 3 || r.step == 4)
            need(s.passed <= r.cut, "sweep passed a confirmed read");
    if (s.now < 2) {
        auto next = s;
        ++next.now;
        visit(next);
    }
    for (unsigned i : workers) {
        auto next = s;
        auto& r = next.readers[i];
        switch (r.step++) {
            case 0: r.cut = s.now; break;           // draw
            case 1: r.slot = r.cut + 1; break;      // publish before confirmation
            case 2: r.cut = s.now; break;           // confirm
            case 3: r.slot = r.cut + 1; break;      // raise the provisional slot
            case 4: r.slot = UINT64_MAX; break;     // retire
            default: continue;
        }
        visit(next);
    }
    if (s.scans == 2) return;
    auto next = s;
    if (s.cutoff == UINT64_MAX) {
        next.cutoff = s.now;
    } else {
        Scan scan{next};
        CleanupFloor saved{s.floor, s.position};
        const auto floor = saved.sample(s.cutoff, workers, scan);
        ++next.loads;
        if (scan.calls > next.loads) {
            ++incomplete;
            visit(next);
            return;
        }
        if (s.floor != UINT64_MAX && next.observed[0] == s.floor) {
            need(scan.calls == 1 && floor == s.floor, "unchanged floor needs one load");
            ++hits;
        } else {
            need(scan.calls >= workers.size(), "a changed floor needs a complete scan");
            const auto end = next.observed.begin() + next.loads;
            need(floor == *std::min_element(end-workers.size(), end),
                 "a rescan uses exactly the new minimum");
            if (s.floor != UINT64_MAX) ++changed;
        }
        next.passed = std::max(s.passed, std::min(s.cutoff, floor-1));
        next.floor = saved.floor;
        next.position = saved.position;
        next.loads = 0;
        next.observed = {};
        next.cutoff = UINT64_MAX;
        ++next.scans;
    }
    visit(next);
}
}  // namespace

int main() {
    visit({});
    need(hits && changed && incomplete, "both outcomes and interrupted scans reached");
    std::printf("cleanup floor PASS: %zu states, %u unchanged, %u changed\n",
                reached.size(), hits, changed);
}
