#include "src/core/ex_weave_gate.h"
#include <cstdio>
#include <cstdlib>
static void require(bool b, const char* msg) {
    if (!b) { std::fprintf(stderr, "FAIL weave gate: %s\n", msg); std::exit(1); }
}
int main() {
    tomo::ExWeaveGate gate;
    auto train = [&](unsigned batches, uint64_t off, uint64_t on, bool noise = false) {
        for (unsigned i = 0; i < batches; ++i) {
            bool probe;
            bool selected = gate.choose(probe);
            uint64_t cost = selected ? on : off;
            if (noise) cost += (i * 17 % 31); // Below the hysteresis margin.
            gate.observe(selected, probe, cost);
        }
    };
    train(8192, 1000, 700);
    require(gate.mode && gate.switches[1] == 1, "probes converge to ON");
    train(8192, 500, 800);
    require(!gate.mode && gate.switches[0] == 1, "changed costs converge to OFF");
    train(8192, 1100, 600);
    require(gate.mode && gate.switches[1] == 2, "cost change reconverges to ON");
    // 60 seconds at 1k batches/sec: no switches within the 5% margin.
    train(60000, 1000, 1000, true);
    require(!gate.mode && gate.switches[0] == 2 && gate.switches[1] == 2, "no benefit expires ON");
    train(8192, 1000, 900);
    require(gate.mode, "steady ten percent enters ON");
    auto switches = gate.switches[0];
    train(16384, 1000, 900);
    require(gate.mode && gate.switches[0] == switches, "steady ten percent never flaps");
    train(2048, 1000, 1000);
    require(!gate.mode, "faded benefit expires within 32 probes");
    tomo::ExWeaveGate sampling;
    unsigned samples = 0, probes = 0;
    for (unsigned i = 0; i < 512; ++i) if (sampling.sample()) {
        ++samples;
        bool probe;
        sampling.choose(probe);
        probes += probe;
    }
    require(samples == 64 && probes == 1, "OFF samples eighth batches including probes");
    auto old = gate.cost[0];
    for (unsigned i = 0; i < 64; ++i) gate.observe(false, true, 1000001);
    require(gate.cost[0] == old && gate.outliers == 64, "outliers discarded");
    tomo::ExWeaveGate visits;
    for (unsigned phase = 0; phase < 3; ++phase) {
        for (unsigned i = 0; i < 40000; ++i) {
            // Change only the arrival/continuation mix, never per-item cost.
            const unsigned items = (i % (phase + 2)) ? 6 : 8;
            if (!visits.sample()) continue;
            bool probe;
            const bool on = visits.choose(probe);
            visits.observe_batch(on, probe, items * (on ? 700 : 1000), items);
        }
        require(visits.mode && visits.switches[1] == 1 && !visits.switches[0],
                "arrival continuation mix alone cannot flip mode");
    }
    for (unsigned i = 0; i < 2048; ++i) {
        bool probe;
        const bool on = visits.choose(probe);
        visits.observe(on, probe, 1000);
    }
    require(!visits.mode, "thirty percent benefit fading to zero expires within 32 probes");
    tomo::ExWeaveGate mixed;
    for (unsigned phase = 0; phase < 2; ++phase) {
        for (unsigned i = 0; i < 16384; ++i) {
            bool probe;
            const bool on = mixed.choose(probe);
            const unsigned keys = (i & 1) ? 32 : 1; // arrivals or keyless continuation work items
            const uint64_t per_key = phase ? (on ? 1000 : 700) : (on ? 700 : 1000);
            mixed.observe_batch(on, probe, per_key * keys, keys);
        }
        require(mixed.mode == !phase, "1-key and 32-key tasks converge at equal cost per key");
    }
    for (unsigned i = 0; i < 8192; ++i) {
        bool probe;
        const bool on = mixed.choose(probe);
        const unsigned keys = (i & 1) ? 32 : 1; // arrivals or keyless continuation work items
        mixed.observe_batch(on, probe, 1000 * keys, keys);
    }
    require(!mixed.mode && mixed.switches[1] == 1 && mixed.switches[0] == 1,
            "different task sizes do not flip equal per-key modes");
    std::puts("PASS weave feedback gate");
}
