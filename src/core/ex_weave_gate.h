// Owner-private feedback state; INFO reads only the atomic snapshot in Server.
#pragma once
#include <cstdint>

namespace tomo {
struct ExWeaveGate {
    uint64_t cost[2] = {};
    uint64_t probes = 0, switches[2] = {}, outliers = 0;
    uint32_t batches = 0, evidence = 0;
    bool mode = false;

    // OFF samples one batch in eight; every 64th sample is a probe.
    // The first sample is immediate so fresh owners acquire a baseline.
    bool sample() { return mode || ((samples++ & 7u) == 0); }
    uint32_t samples = 0;

    bool choose(bool& probe) {
#ifdef TOMO_EX_WEAVE_NO_PROBES
        probe = false;
#else
        probe = (++batches % 64) == 0;
#endif
        if (probe) ++probes;
        return mode != probe;
    }
    void observe_batch(bool on, bool probe, uint64_t cycles, uint32_t items) {
        if (items) observe(on, probe, cycles / items);
    }
    void observe(bool on, bool probe, uint64_t cycles) {
        uint64_t& avg = cost[on];
        // Reject preemption and pathological pauses, without poisoning the baseline.
        if (!cycles || cycles > 1000000 || (avg && cycles > avg * 8)) {
            ++outliers;
            return;
        }
        avg = avg ? (avg * 7 + cycles) / 8 : cycles;
        if (!probe || !cost[mode] || !cost[!mode]) return;
        // Admission needs 5% benefit for 64 probes. Retention needs 3%:
        // eight consecutive probes without it expire a cold-data decision.
        const bool change = mode ? cost[1] * 100 >= cost[0] * 97
                                 : cost[1] * 100 < cost[0] * 95;
        if (change) {
            if (++evidence == (mode ? 8u : 64u)) {
                mode = !mode;
                ++switches[mode];
                evidence = 0;
            }
        } else evidence = 0;
    }
};
} // namespace tomo
