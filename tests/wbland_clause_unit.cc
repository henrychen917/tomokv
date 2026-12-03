// Reuse every REF clause/read-order witness with a runtime policy read.
#include "src/core/wb_rule.h"
namespace tomo::wb_rule {
template <class C>
bool wbland_clause(C& c, const Settings& cfg, Reason* reason = nullptr,
                   const PassClock& clock = {}) {
    volatile int policy = cfg.policy;
    auto runtime = cfg;
    runtime.policy = static_cast<uint8_t>(policy);
    return defer(c, runtime, reason, clock);
}
template <class C>
bool wbland_clause(C& c, int policy = 1, unsigned small_pipe = kSmallPipe,
                   int32_t complete_wait_us = -1, const PassClock& clock = {}) {
    return wbland_clause(c, Settings{static_cast<uint8_t>(policy),
                                    static_cast<uint8_t>(small_pipe), complete_wait_us},
                         nullptr, clock);
}
}
#define defer wbland_clause
#include "wb_rule_unit.cc"
