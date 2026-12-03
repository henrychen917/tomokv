// Armed-only IO hints. No owner state or executing Op metadata is read here.
#pragma once
#include "wb_rule.h"
namespace tomo::wb_rule {
// Only instantiated on a marked connection. Retire clears the slots even when
// serving exits through suppressed replies, TLS failure or a partial send.
struct HeldRetireMarks {
    Client& client;
    uint64_t head;
    explicit HeldRetireMarks(Client& c) : client(c), head(c.rob().flush_id()) {}
    ~HeldRetireMarks() {
        const uint64_t count = client.rob().flush_id() - head;
        if (count >= 64) client.reorder_long_slots() = 0;
        else if (count) {
            const uint64_t bits = (uint64_t{1} << count) - 1;
            const unsigned shift = head & 63;
            const uint64_t rotated = shift ? (bits << shift) | (bits >> (64 - shift)) : bits;
            client.reorder_long_slots() &= ~rotated;
        }
    }
};
#ifdef TOMO_HELD_UNIT
inline bool held_wb_remove = false;
#endif
inline bool held_defer(Client& c, const Settings& cfg, Reason* reason, const PassClock& clock = {}) {
    // Policy 2 checks the first-hole hint in its incremental walk. Do not
    // re-walk an already acquired prefix in the generated marked envelope.
    if (cfg.policy == 2) return defer(c, cfg, reason, clock);
#ifdef TOMO_HELD_UNIT
    if (!held_wb_remove) {
#endif
    // A hint suffices: serving complete replies in ROB order is safe even if the
    // owner already admitted the hinted task. Never inspect its held queue.
    const auto& rob = c.rob();
    const auto head = rob.flush_id();
    const unsigned n = rob.in_flight();
    for (unsigned prefix = 0; prefix < n; ++prefix) {
        if (rob.at(head + prefix).state.load(std::memory_order_acquire) == OpState::Done)
            continue;
        if (prefix && (c.reorder_long_slots() & (uint64_t{1} << ((head + prefix) & 63)))) {
#ifdef TOMO_EXEC1S_WB
            if (!staged_bytes(c) && multi_wb_prefix_hold(c)) break;
#endif
            *reason = Reason::Held;
            return false;
        }
        break;  // Only the FIRST hole matters; a later mark cannot release it.
    }
#ifdef TOMO_HELD_UNIT
    }
#endif
    return defer(c, cfg, reason, clock);
}
}  // namespace tomo::wb_rule
