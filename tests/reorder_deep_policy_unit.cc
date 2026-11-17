#include "src/core/reorder_held.h"
#include <cstdio>
namespace r7 = tomo::r7;
void require(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL %s\n", message); std::exit(1); }
}
int main() {
    constexpr auto tick = r7::kHeldDeepStepNs / 100;
    r7::HeldOwner policy;
    policy.size = 256;
    for (unsigned i = 0; i < 5; ++i)
        require(policy.deep_multiplier((1000 + i * 100) * tick) == std::min(i + 1, 4u),
            "deep time ramp bounds multiplier");
    policy.size = 31;
    policy.deep_multiplier(1500 * tick);
    policy.size = 256;
    require(policy.deep_multiplier(1599 * tick) == 4,
        "deep short dip retains level");
    policy.size = 31; policy.deep_multiplier(1600 * tick);
    policy.deep_multiplier(1700 * tick);
    require(policy.deep_level == 3, "deep shallow T decays one level");
    policy.deep_multiplier(1900 * tick);
    require(policy.deep_level == 1, "deep quiet 3T decays to one");
    policy.size = 256;
    require(policy.deep_multiplier(2000 * tick) == 1 &&
        policy.deep_multiplier(2099 * tick) == 1,
        "deep burst after quiet starts at one");
    require(policy.counts[r7::DeepStepsUp] == 3 && policy.counts[r7::DeepStepsDown] == 3,
        "deep step counters count transitions");
    uint64_t residence = 0;
    for (unsigned i = 0; i < 4; ++i) residence += policy.counts[r7::DeepLevel1Ns + i];
    require(residence == 1099 * tick, "deep residence partitions observed time");
    // Partial up progress carries over short gaps; partial down restarts.
    r7::HeldOwner train; train.size = 256;
    train.deep_multiplier(1000 * tick);
    train.size = 0; train.deep_multiplier(1060 * tick);
    train.size = 256; train.deep_multiplier(1110 * tick);
    require(train.deep_multiplier(1150 * tick) == 2, "deep train carries partial up progress");
    train.size = 0; train.deep_multiplier(1160 * tick);
    train.size = 256; train.deep_multiplier(1220 * tick);
    train.size = 0; train.deep_multiplier(1230 * tick);
    train.deep_multiplier(1290 * tick);
    require(train.deep_level == 2, "deep partial down restarts across deep visit");
    train.deep_multiplier(1330 * tick);
    require(train.deep_level == 1 && train.deep_up_ns == 0,
        "deep downward step clears partial up progress");
    r7::HeldOwner quiet; quiet.size = 256;
    quiet.deep_multiplier(1000 * tick);
    quiet.size = 0; quiet.deep_multiplier(1060 * tick);
    quiet.size = 256; quiet.deep_multiplier(1360 * tick);
    require(quiet.deep_multiplier(1459 * tick) == 1,
        "deep quiet at level one clears partial up progress");
    policy.size = 32;
    require(policy.deep_multiplier(9999 * tick) == 1, "deep multiplier respects depth");
    policy.size = 0; policy.end_deep(10000 * tick); policy.publish();
    require(policy.snapshot[r7::DeepStepsDown].load() == 3,
        "deep counters use cold snapshots");
    std::puts("PASS held deep policy");
}
