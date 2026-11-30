// Boot-only parse/dispatch budget. CQ draining is NEVER budgeted. Sidecar storage
// exists only when enabled; owned copies let parked input return provided buffers.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace tomo {
struct PassRequests {
    int setting = 0;
    bool engaged = false, capped = false;
    uint64_t used = 0, cursor = 0;
    unsigned low_passes = 0;
    std::atomic<uint64_t> passes{0}, requests{0}, caps{0}, deferred{0}, engages{0}, disengages{0};
    std::atomic<uint64_t> peak{0}, active{0}, copies{0}, copied_bytes{0}, owned_bytes{0};
    // Keys combine the request's group bit with its 24-bit FIFO slice index.
    std::unordered_map<uint32_t, std::vector<char>> parked;
    std::unordered_map<const void*, uint64_t> held;
    static void bump(std::atomic<uint64_t>& n, uint64_t by = 1) {
        n.store(n.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
    }
    uint64_t limit() const { return setting > 0 ? setting : engaged ? 256 : 0; }
    bool full() {
        if (!limit() || used < limit()) return false;
        capped = true;
        bump(deferred);  // head-request deferrals, including a retry in another visit/pass
        return true;
    }
    void finish() {
        bump(passes);
        bump(requests, used);
        if (capped) bump(caps);
        if (used > peak.load(std::memory_order_relaxed)) peak.store(used, std::memory_order_relaxed);
        if (setting != -1) return;
        if (!engaged && used > 512) {
            engaged = true;
            low_passes = 0;
            bump(engages);
        } else if (engaged) {
            low_passes = used < 256 ? low_passes + 1 : 0;
            if (low_passes >= 32) {
                engaged = false;
                low_passes = 0;
                bump(disengages);
            }
        }
        active.store(engaged, std::memory_order_relaxed);
    }
    uint64_t queued(const void* client) const {
        auto it = held.find(client);
        return it == held.end() ? 0 : it->second;
    }
    void consume(const void* client, uint64_t n) {
        if (!n) return;
        auto it = held.find(client);
        if (it == held.end() || it->second < n) std::abort();
        it->second -= n;
        if (!it->second) held.erase(it);
        owned_bytes.store(owned_bytes.load(std::memory_order_relaxed) - n, std::memory_order_relaxed);
    }
};
inline std::array<std::unique_ptr<PassRequests>, 128> pass_request_states;
inline thread_local PassRequests* pass_requests_local = nullptr;
struct PassRequestWindow {
    PassRequests* state = pass_requests_local;
    explicit PassRequestWindow() { if (state) { state->used = 0; state->capped = false; } }
    ~PassRequestWindow() { if (state) state->finish(); }
};
// The restricted busy-script service must always receive SCRIPT/FUNCTION KILL.
// Its bounded service is outside the ordinary pass budget; restore on return.
struct PassRequestSuspend {
    PassRequests* saved = pass_requests_local;
    PassRequestSuspend() { pass_requests_local = nullptr; }
    ~PassRequestSuspend() { pass_requests_local = saved; }
};
// Charge only frames published into the ROB. Refused dispatches, empty lines and
// partial frames consume no budget. A synchronous close never reclaims this ROB.
template <class Rob> struct PassRequestCharge {
    PassRequests* state;
    const Rob& rob;
    uint64_t start;
    PassRequestCharge(PassRequests* s, const Rob& r) : state(s), rob(r), start(r.dispatch_id()) {}
    ~PassRequestCharge() { if (state && rob.dispatch_id() != start) ++state->used; }
};
inline std::string pass_requests_report(uint32_t tid, bool json = false) {
    const auto* s = pass_request_states[tid].get();
    if (!s) return {};
    char text[1024];
    auto v = [](const auto& n) { return static_cast<unsigned long long>(n.load(std::memory_order_relaxed)); };
    if (json)
        std::snprintf(text, sizeof(text), "\"pass_requests\":{\"passes\":%llu,\"requests\":%llu,\"capped\":%llu,\"deferred\":%llu,\"engages\":%llu,\"disengages\":%llu,\"active\":%llu,\"peak\":%llu,\"copies\":%llu,\"copied_bytes\":%llu,\"owned_bytes\":%llu},",
            v(s->passes), v(s->requests), v(s->caps), v(s->deferred), v(s->engages), v(s->disengages), v(s->active), v(s->peak), v(s->copies), v(s->copied_bytes), v(s->owned_bytes));
    else
        std::snprintf(text, sizeof(text), "pass_requests_thread_%u:passes=%llu,requests=%llu,capped=%llu,deferred=%llu,engages=%llu,disengages=%llu,active=%llu,peak=%llu,copies=%llu,copied_bytes=%llu,owned_bytes=%llu\r\n",
            tid, v(s->passes), v(s->requests), v(s->caps), v(s->deferred), v(s->engages), v(s->disengages), v(s->active), v(s->peak), v(s->copies), v(s->copied_bytes), v(s->owned_bytes));
    return text;
}
}  // namespace tomo
