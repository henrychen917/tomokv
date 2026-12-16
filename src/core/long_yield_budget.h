// Owner-private quantum policy; injectable clocks keep tests deterministic.
#pragma once
#include <algorithm>
#include <cstdint>
namespace tomo {
// Restart at admission or a freeze boundary, excluding inactive wall time.
inline void long_yield_restart(uint64_t& service_end, uint64_t now) {
#ifndef TOMO_LONG_YIELD_STALE_CONTROL
    service_end = now;
#else
    if (!service_end) service_end = now;
#endif
}
inline bool long_yield_freeze(uint64_t& service_end, bool& was_frozen,
                              uint64_t now, bool frozen) {
    if (frozen || was_frozen) long_yield_restart(service_end, now);
    was_frozen = frozen;
    return frozen;
}
struct LongYieldService {
    uint64_t slices = 0, timed = 0, drained = 0, elapsed = 0, gave_way = 0;
};
// Rule is a service-entry snapshot: 0=A (full budget), 1=B (one slice),
// 2=C (min(S,Q) guaranteed, then opportunistic up to max(S,Q)).
struct LongYieldNoReady { bool operator()() const { return false; } };
template<class Clock, class Slice, class Pending, class Ready = LongYieldNoReady,
         class Spare = LongYieldNoReady>
LongYieldService long_yield_service(uint64_t since_ns, uint64_t quantum_ns,
                                   Clock clock, Slice slice, Pending pending, Ready ready = {},
                                   uint32_t rule = 1, Spare spare = {}) {
    LongYieldService result;
    const uint64_t start = clock();
    const uint64_t budget =
#ifdef TOMO_LONG_YIELD_OLD_POLICY
        std::min(since_ns, quantum_ns);
#else
        std::max(since_ns, quantum_ns);
#endif
    [[maybe_unused]] const uint64_t guaranteed = rule == 0 ? budget :
        (rule == 2 ? std::min(since_ns, quantum_ns) : 0);
    while (pending()) {
#ifndef TOMO_LONG_YIELD_READY_CONTROL
        if (result.slices && rule != 0 &&
#ifndef TOMO_LONG_YIELD_C_NO_GUARANTEE
            (rule == 1 || clock() - start >= guaranteed) &&
#endif
            ready()) { result.gave_way = 1; break; }
#endif
        // Only the held scheduler can spend otherwise idle time. Recheck
        // before EACH extra whole unit, including after a budget overshoot.
        if (result.slices && clock() - start >= budget && !spare()) {
            result.timed = 1;
            break;
        }
        if (!slice()) break; // snapshot freeze or shutdown: no work counted
        ++result.slices;
    }
    if (!pending()) result.drained = 1;
    result.elapsed = clock() - start;
    return result;
}
} // namespace tomo
