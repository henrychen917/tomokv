// Boot-only parse/dispatch budget. CQ draining is NEVER budgeted. Sidecar storage
// exists only when enabled; owned copies let parked input return provided buffers.
#pragma once
#include <algorithm>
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
    bool engaged = false, capped = false, rotating = false;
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
    explicit PassRequestWindow() {
        if (state) {
            // Only transitions write the latch; the ordinary uncapped path adds no store.
            if (state->rotating != state->capped) state->rotating = state->capped;
            state->used = 0;
            state->capped = false;
        }
    }
    ~PassRequestWindow() { if (state) state->finish(); }
};
// The ordinary specialization is the original indexed walk: no cursor loads,
// accounting, or wrap tests in its per-client body. Only a previously capped
// pass selects the rotating specialization. The first such pass starts at zero;
// subsequent passes resume after the last connection that actually spent budget.
template <bool Rotate> struct PassRequestTraversal {
    PassRequestTraversal(PassRequests*, size_t) {}
    size_t start() const { return 0; }
    bool valid(size_t& idx, size_t size) { return idx < size; }
    uint64_t before(size_t) const { return 0; }
    void charged(size_t, uint64_t, bool) {}
    void erased(size_t&, size_t) {}
};
template <> struct PassRequestTraversal<true> {
    PassRequests& state;
    size_t split, suffix_end = SIZE_MAX, before_size = 0;
    bool prefix = false;
    PassRequestTraversal(PassRequests* s, size_t size)
        : state(*s), split(size ? s->cursor % size : 0) {}
    size_t start() const { return split; }
    bool valid(size_t& idx, size_t size) {
        if (idx < size && idx < (prefix ? split : suffix_end)) return true;
        if (prefix) return false;
        prefix = true;
        idx = 0;
        return idx < size && idx < split;
    }
    uint64_t before(size_t size) { before_size = size; return state.used; }
    void charged(size_t idx, uint64_t before, bool still_here) {
        // Deferring the unserved suffix must NOT overwrite this boundary.
        if (state.used != before) state.cursor = idx + still_here;
    }
    void erased(size_t& idx, size_t) {
        if (state.cursor == idx + 1) state.cursor = idx;
        // Use the pre-visit tail, not the net size: close_client may remove
        // this client and append it again, leaving the size unchanged. Retried
        // clients belong to the visited tail. Keep that tail out of both walks,
        // including when a later erase swaps it back into the current slot.
        size_t& end = prefix ? split : suffix_end;
        const bool visited_tail = before_size > end;
        end = std::min(end, before_size - 1);
        if (visited_tail) ++idx;
    }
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
