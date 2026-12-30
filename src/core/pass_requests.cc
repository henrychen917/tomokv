// Keep the cursor walk and cold live/after-join formatting out of the IO callers.
#include "io_loop.h"

namespace tomo {
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 32>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 32, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 32>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 32, true>(Client*);
template uint32_t IoLoop::visit_active_rotating<false, false, true>();
template uint32_t IoLoop::visit_active_rotating<true, false, true>();
template uint32_t IoLoop::visit_active_rotating<false, true, true>();
template uint32_t IoLoop::visit_active_rotating<true, true, true>();

std::string pass_requests_report(uint32_t tid, bool json, uint64_t enters) {
    const auto* s = pass_request_states[tid].get();
    if (!s) return {};
    char text[1024];
    auto v = [](const auto& n) { return static_cast<unsigned long long>(n.load(std::memory_order_relaxed)); };
    const auto requests = v(s->requests), passes = v(s->passes);
    const double per_pass = passes ? double(requests) / passes : 0;
    const double passes_per = requests ? double(passes) / requests : 0;
    // Ring counters are plain issuer-owned words. Only after-join reports
    // can read them, so live INFO omits this ratio.
    char joined[96] = {};
    if (enters != UINT64_MAX)
        std::snprintf(joined, sizeof(joined), json ? "\"enters_per_request\":%.6f," :
                      "enters_per_request=%.6f,", requests ? double(enters) / requests : 0);
    if (json)
        std::snprintf(text, sizeof(text),
            "\"pass_requests\":{\"passes\":%llu,\"requests\":%llu,\"tasks\":%llu,\"q\":%u,"
            "\"arena_bytes\":%llu,\"passes_per_request\":%.6f,%s"
            "\"requests_per_pass\":%.6f,\"capped\":%llu,\"deferred\":%llu,\"peak\":%llu,\"under_way\":%llu,\"most_under_way\":%llu,\"standstills\":%llu,"
            "\"wait_visits\":%llu,\"fresh_visits\":%llu,\"looks\":%llu,\"copies\":%llu,\"copied_bytes\":%llu,\"owned_bytes\":%llu},",
            passes, requests, v(s->tasks), s->allowance, (unsigned long long)s->arena_bytes,
            passes_per, joined, per_pass, v(s->caps), v(s->deferred),
            v(s->peak), v(s->under_way_now), (unsigned long long)std::max(s->allowance, s->bound) * s->price, v(s->standstills_now), v(s->waiters), v(s->visits), v(s->looked), v(s->copies), v(s->copied_bytes), v(s->owned_bytes));
    else
        std::snprintf(text, sizeof(text),
            "pass_requests_thread_%u:passes=%llu,requests=%llu,tasks=%llu,q=%u,"
            "arena_bytes=%llu,passes_per_request=%.6f,%srequests_per_pass=%.6f,"
            "capped=%llu,deferred=%llu,peak=%llu,under_way=%llu,most_under_way=%llu,standstills=%llu,wait_visits=%llu,fresh_visits=%llu,looks=%llu,"
            "copies=%llu,copied_bytes=%llu,owned_bytes=%llu\r\n",
            tid, passes, requests, v(s->tasks), s->allowance, (unsigned long long)s->arena_bytes,
            passes_per, joined, per_pass, v(s->caps), v(s->deferred),
            v(s->peak), v(s->under_way_now), (unsigned long long)std::max(s->allowance, s->bound) * s->price, v(s->standstills_now), v(s->waiters), v(s->visits), v(s->looked), v(s->copies), v(s->copied_bytes), v(s->owned_bytes));
    return text;
}
}  // namespace tomo
