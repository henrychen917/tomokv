// Owner-private quantum policy; injectable clocks keep tests deterministic.
#pragma once
#include <algorithm>
#include <cstdint>
#include <type_traits>
#include "round.h"
#include "slice_target.h"
namespace tomo {
// The account between paused commands and everything else that an owner does. The two take turns of
// equal length: with one number, "as long as the others", neither side waits more than twice as long
// as it would alone, on any machine and for any mixture. (With --reorder 1 the others may get more, by
// what both sides make of their time: time_share.h.) The turns need not be equal one by one:
//   - a turn that is not worth a slice yet is carried over (short passes: a slice shorter than one
//     gather costs more to start than it does), and
//   - a slice that took longer than its turn is paid back: the others go first until they are even.
// While nothing else waits there is no account: what paused work does then takes nothing from anybody.
struct LongYieldAccount {
    int64_t owed = 0;
    // `since`: how long the others were served since the last call. `slice`: the time of one slice.
    // `part`: with --reorder 1 the turns of the others may be so many times as long (time_share.h).
    // The length of the guaranteed turn; 0: not yet, the others go on.
    uint64_t turn(uint64_t since, uint64_t slice, bool competing, float part = 1) {
        const auto time = std::min<uint64_t>(since, INT64_MAX / 4);
        owed += part > 1 ? int64_t(double(time) / part) : int64_t(time);
        if (!competing) return uint64_t(std::max<int64_t>(owed, 0));
        return owed > 0 && uint64_t(owed) >= slice ? uint64_t(owed) : 0;
    }
    void settle(uint64_t served, bool competing) {
        owed = competing ? owed - int64_t(std::min<uint64_t>(served, INT64_MAX / 4)) : 0;
    }
};
// How long an owner may go on after its turn while it sees nothing else waiting. It does not see
// everything from here: an epoll owner has to look at its sockets, and timers, expiry and the clock of
// the commands move only with a pass. So it goes on for as long as B looks take together (B: the width of
// a gather, over which every fixed cost of an owner is spread): looking up then costs one part in B, on a
// fast machine and on a slow one. A look is a pass that found nothing; one that found something was work
// for others and says nothing about it. Not the shortest one ever: it may be far shorter than what a look
// costs, and then every slice pays for a pass. And one that was interrupted counts twice at most.
struct LongYieldQuiet {
    uint64_t looks = 0;  // the last B, a sum that forgets one part in B with every one
    uint64_t look() const { return looks / rounds::width; }
    // Before the first look: a pass counts up to the time of one gather.
    uint64_t span(uint64_t since, bool found, uint64_t gather, uint64_t tick) {
        if (!looks)
            looks = rounds::multiply<uint64_t>(std::max(gather ? std::min(since, gather) : since, tick), rounds::width);
        else if (!found)
            looks = rounds::add<uint64_t>(looks - look(), std::clamp(since, tick, std::max(2 * look(), tick)));
        return looks;
    }
};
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
// 2=C (S guaranteed, then opportunistic up to max(S,Q)).
// S is the time the owner spent on everything else since paused work was last served. Under rule C
// paused work gets as much (with --reorder 1 its part of that, time_share.h), however long a pass is. A fixed
// quantum per pass instead (the former min(S,Q)) is a share that goes to zero behind long units:
// 50 us per pass of 15 ms kept a 26 ms BITCOUNT waiting for seconds. Q is what an owner with
// shorter passes may still add while nothing else waits. A slice inside the guarantee is given what
// is left of it (the argument of `slice`), so a long guarantee is a few long slices, not thousands.
struct LongYieldNoReady { bool operator()() const { return false; } };
template<class Clock, class Slice, class Pending, class Ready = LongYieldNoReady,
         class Spare = LongYieldNoReady>
LongYieldService long_yield_service(uint64_t since_ns, uint64_t quantum_ns,
                                   Clock clock, Slice slice, Pending pending, Ready ready = {},
                                   uint32_t rule = 1, Spare spare = {}, uint64_t tick = 1) {
    LongYieldService result;
    const uint64_t start = clock();
    const uint64_t budget =
#ifdef TOMO_LONG_YIELD_OLD_POLICY
        std::min(since_ns, quantum_ns);
#else
        std::max(since_ns, quantum_ns);
#endif
    [[maybe_unused]] const uint64_t guaranteed = rule == 0 ? budget :
#ifdef TOMO_LONG_YIELD_QUANTUM_CONTROL
        (rule == 2 ? std::min(since_ns, quantum_ns) : 0);  // negative control: the fixed quantum
#else
        (rule == 2 ? since_ns : 0);
#endif
    uint64_t last = start;
    while (pending()) {
        // A slice begins where the one before it ended: what lies between, the look at the inbox, is a
        // part of its time.
        const auto before = result.slices ? last : clock();
        if (before < last) std::abort();
        const auto gap = before-last;
        result.elapsed += std::min(UINT64_MAX-result.elapsed,gap);
#ifndef TOMO_LONG_YIELD_READY_CONTROL
        if (result.slices && rule != 0 &&
#ifndef TOMO_LONG_YIELD_C_NO_GUARANTEE
            (rule == 1 || result.elapsed >= guaranteed) &&
#endif
            ready()) { result.gave_way = 1; break; }
#endif
        // Only the held scheduler can spend otherwise idle time. Recheck
        // before EACH extra whole unit, including after a budget overshoot.
        if (result.slices && result.elapsed >= budget && !spare()) {
            result.timed = 1;
            break;
        }
        [[maybe_unused]] const auto left = guaranteed - std::min(result.elapsed,guaranteed);
        bool went;
        if constexpr (std::is_invocable_v<Slice,uint64_t,uint64_t>) went = slice(left,before);
        else if constexpr (std::is_invocable_v<Slice,uint64_t>) went = slice(left);
        else went = slice();
        if (!went) break; // frozen or stopped
        last = clock();
        if (last < before) std::abort();
        const auto debit = std::max(tick,last-before);
        result.elapsed += std::min(UINT64_MAX-result.elapsed,debit);
        ++result.slices;
    }
    if (!pending()) result.drained = 1;
    result.elapsed = std::max(result.elapsed,clock()-start);
    return result;
}
} // namespace tomo
