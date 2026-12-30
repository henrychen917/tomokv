// Deterministic time and cost receipts only. Never run the startup probe here.
#include "src/net/zc_calibrate.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <new>
#include <utility>
#include <vector>

using namespace tomo::zc;

int main() {
    // The search from the largest value downwards finds the least winning size to a quarter of it, and
    // never one that loses.
    constexpr uint32_t end = 212896;
    for (uint32_t last : {end, 1u << 22, 65439u, 3232u, 64u})
        for (uint32_t least : {64u, 128u})
            for (uint32_t truth = 1; truth <= last && least <= last; truth += 1 + truth / 7) {
                unsigned asked = 0;
                const auto found = crossover(least, last, [&](uint32_t n) { return ++asked, n >= truth; });
                assert(found >= truth && found >= least && asked <= crossover_sizes(least, last));
                assert(found <= std::max(truth, least) * 5 / 4 + 3);
            }
    assert(!crossover(64, end, [](uint32_t) { return false; }));
    assert(!crossover(64, 63, [](uint32_t) { return true; }));
    assert(crossover(64, end, [](uint32_t n) { return n == end; }) == end);

    // The price of one size: copies of 100 ns against loans of `loan` ns per reply.
    std::array<Situation, 8> all;
    for (unsigned i = 0; i < 8; ++i) all[i] = {i & 1 ? 64u : 1u, bool(i & 2), bool(i & 4)};
    unsigned rounds;
    auto judge = [&](unsigned loan, auto&& disturbance, unsigned most = 50) {
        unsigned runs = 0;
        const auto p = price(all, 1, [&](const Situation& s, bool lend, unsigned) -> uint64_t {
            return (lend ? loan : 100) * s.depth + disturbance(runs++);
        }, [&] { return runs < most * 32; });
        assert(runs % 32 == 0);
        rounds = runs / 32;
        return p;
    };
    const auto quiet = [](unsigned) { return 0u; };
    auto p = judge(80, quiet);
    assert(p.pays() && p.gain == 160 && rounds == 2);
    p = judge(120, quiet);
    assert(!p.pays() && p.clear() && p.gain == -160 && rounds == 2);
    p = judge(100, quiet);
    assert(!p.pays() && !p.clear() && rounds == 50);  // no difference: as long as there is time
    // Whatever disturbs some runs, or all of the first rounds, only costs further rounds.
    p = judge(80, [](unsigned run) { return run % 3 ? 0u : 5000u; });
    assert(p.pays() && p.gain == 160 && rounds > 2 && rounds < 8);
    p = judge(120, [](unsigned run) { return run < 160 ? 1000u + 77 * (run % 13) : 0u; });
    assert(!p.pays() && p.clear() && p.gain == -160);
    // Some places are slow for one of both ways. Two series never share a place, so that is seen as
    // uncertainty until a better one comes, and is not taken for the machine.
    for (bool slow_loans : {false, true})
        for (unsigned first = 0; first < 4; ++first) {
            unsigned most = 0;
            const auto q = price(all, 1, [&](const Situation& s, bool lend, unsigned place) -> uint64_t {
                most = std::max(most, place);
                const bool slow = place % 4 == first && lend == slow_loans;
                return ((lend ? 90 : 100) + (slow ? 200 : 0)) * s.depth;
            }, [] { return true; });
            assert(q.pays() && q.gain == 80 && most % 2 == 1);
        }
    // A run that fails ends it, with no answer.
    assert(!price(all, 1, [](const Situation&, bool lend, unsigned) { return uint64_t(!lend); },
                  [] { return true; }).clear());

    unsigned probes = 0;
    auto measure = [&](Receipt& r) { ++probes; r.effective = 1536; };
    auto clock = [tick=0ull]() mutable { return ++tick; };
    Generation live;
    auto off = prepare(0, measure, clock);
    assert(!off.effective && !off.elapsed && !off.peak && !probes);
    assert(live.apply(off, false) && !live.lend(UINT32_MAX));
    for (int64_t n : {int64_t(1), int64_t(1536), int64_t(UINT32_MAX)}) {
        auto fixed = prepare(n, measure, clock);
        assert(!probes && fixed.request == n && fixed.effective == n && !fixed.peak);
        assert(live.apply(fixed, false));
        assert(!live.lend(n-1) && live.lend(n));
        assert(!live.lend(n, true, false) && !live.lend(n, false, true));
    }
    assert(!live.apply(prepare(-2, measure, clock), false));
    assert(!live.apply(prepare(int64_t(UINT32_MAX)+1, measure, clock), false));
    assert(live.apply(off, false));
    const auto gen = live.number;
    auto failed = prepare(-1, [](Receipt& r) {
        r.peak = 8192;
        throw std::bad_alloc();
    }, clock);
    assert(failed.failure && failed.peak == 8192 && failed.elapsed && !failed.effective);
    assert(!live.apply(failed, false) && live.number == gen && !live.lend(1536));
    auto requested = prepare(-1, measure, clock);
    assert(probes == 1 && requested.elapsed && live.number == gen);
    assert(live.apply(requested, false) && live.number == gen + 1);
    assert(live.lend(1536) && !live.lend(1535));
    // One pre-existing loan. Stop granting before completing the off change.
    assert(!live.apply(off, true) && !live.lend(1536) && live.number == gen + 1);
    assert(!live.apply(requested, false));
    assert(live.apply(off, false) && live.number == gen + 2 && !live.lend(UINT32_MAX));
    std::puts("PASS B5 search, price, signed requests, failure, TLS/RL and drain");
}
