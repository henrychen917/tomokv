// Owner-only pressure samples. INFO reads just the relaxed counters. One
// registration bounds all growth on this issuer, even after boot fallback.
#pragma once
#include <utility>
#include "recv_multishot.h"
#include "recv_blocks.h"
#include <memory>
#include <string>

namespace tomo {
struct RecvRingControl {
    RecvBufferRing alternate;
    unsigned char reserved[sizeof(unsigned)]{};  // keep current and issuer counters aligned
    unsigned current = 0;
    int retiring = -1;
    uint64_t requests[2]{};
    uint64_t slices[2]{};
    std::atomic<uint64_t> size{0}, grows{0}, shrinks{0}, retired{0}, failures{0};
    std::atomic<uint64_t> shorts{}, bridges{}, pending{}, returns{}, audits{}, registrations{};
    std::atomic<uint64_t> stalled{}, pages_added{}, pages_released{}, peak_demand{};

    uint64_t epoch = 1, turn = 1;
    uint32_t active = 0, distinct = 0, population = 1;
    uint32_t demand = 0, peak = 0, previous = 0, goal = 1;
    bool history = false, retry_cancel = false;
    // Every step down gives pages back, which stops all workers for an instant, and a step that was
    // wrong ends requests for want of a buffer besides. How far the arrivals of a pass vary depends
    // on the load. So a step that has to be taken back doubles the number of quiet populations
    // before the next: under a steady load the size settles, and after a lasting drop it follows.
    uint64_t calm = 0, patience = 1;
    bool stepped_down = false;

    void short_arrival() {
        if (retiring < 0) ++demand;
        RecvMultishotCounters::bump(shorts);
    }
    // A bridge belongs to the demand record in which it was posted. Its
    // terminal CQE cannot add a second arrival to a later pass. A real
    // audit ends the record, leaving the old physical charge outstanding.
    void post(uint64_t& stamp) {
        if (stamp) std::abort();
        stamp = epoch;
        ++active;
        ++demand;
        RecvMultishotCounters::bump(bridges);
        RecvMultishotCounters::bump(pending);
    }
    void settle(uint64_t& stamp, bool short_read) {
        if (!stamp) return;
        if (std::exchange(stamp, 0) == epoch) --active;
        if (short_read) RecvMultishotCounters::bump(shorts);
        RecvMultishotCounters::bump(pending, -1);
    }

    void release(RecvBufferRing& pool, uint16_t bid) {
        const auto live = size.load(std::memory_order_relaxed);
        // A step back up can overtake a slow shrink. Do not discard
        // the very pages this pass has already shown it needs.
        if (!pool.release_if_idle(bid, live > goal && demand <= goal)) return;
        RecvMultishotCounters::bump(returns);
        if (pool.returned_once(bid, turn)) ++distinct;
        if (!pool.provided(bid)) {
            size.store(live - 1, std::memory_order_relaxed);
            RecvMultishotCounters::bump(pages_released);
        }
    }
    // At most one doubling in an IO pass. Downsizing needs two complete
    // populations. Pages already published retire on their own returns.
    void pass(RecvBufferRing& pool, uint32_t bound) {
        const uint32_t live = size.load(std::memory_order_relaxed);
        const uint32_t pinned = pool.pinned();
        stalled.store(pinned, std::memory_order_relaxed);
        peak = std::max(peak, demand);
        if (peak > peak_demand.load(std::memory_order_relaxed))
            peak_demand.store(peak, std::memory_order_relaxed);
        demand = active + pinned;
        if (!live || retiring >= 0) return;
        const uint32_t need = std::min(bound, std::bit_ceil(std::max({1u, previous, peak})));
        const bool complete = distinct >= population && !active;
        if (need > live) {
            if (std::exchange(stepped_down, false)) patience *= 2;
            calm = 0;
            goal = std::min(need, 2 * live);
            const uint32_t n = pool.grow(goal - live);
            if (live + n < goal) RecvMultishotCounters::bump(failures);
            if (n) {
                // An unfinished generation cannot be completed by a single
                // old bid after a ramp with outstanding direct requests.
                // Carry its peak and start counting the new population.
                if (!complete) {
                    ++turn;
                    distinct = 0;
                    population = live + n;
                }
                size.store(live + n, std::memory_order_relaxed);
                RecvMultishotCounters::bump(grows);
                RecvMultishotCounters::bump(pages_added, n);
            }
        } else if (complete && history && need <= live / 2 && goal >= live) {
            if (++calm >= patience) {
                goal = live / 2;
                calm = 0;
                stepped_down = true;
                RecvMultishotCounters::bump(shrinks);
            }
        } else {
            if (need > goal) {
                goal = need;
                if (std::exchange(stepped_down, false)) patience *= 2;
            }
            if (complete) calm = 0;
        }
        if (complete) {
            previous = peak;
            history = true;
            peak = distinct = 0;
            ++turn;
            population = size.load(std::memory_order_relaxed);
        }
    }
    void idle() {
        if (retiring >= 0) return;
        ++epoch;
        ++turn;
        active = distinct = demand = peak = previous = 0;
        history = stepped_down = false;
        calm = 0;
        patience = 1;
        population = goal = 1;
        RecvMultishotCounters::bump(audits);
        if (size.load(std::memory_order_relaxed) > 1) retiring = current;
    }
    // Queue exit also fences requests for which teardown did not
    // dispatch the terminal CQE. No worker can publish again after join.
    void shutdown() {
        alternate.release();
        RecvMultishotCounters::bump(pages_released, size.exchange(0));
        pending.store(0, std::memory_order_relaxed);
        stalled.store(0, std::memory_order_relaxed);
    }
    bool can_retire() const {
        return retiring >= 0 && requests[retiring] == 0 && slices[retiring] == 0;
    }
};
inline std::array<std::unique_ptr<RecvRingControl>, kMaxThreads> recv_ring_controls;
inline std::string recv_ring_report(uint32_t tid, bool json = false) {
    const auto& input = receive_stats[tid];
    const auto* s = recv_ring_controls[tid].get();
    std::string out;
    auto field = [&](const char* key, const auto& counter, uint64_t scale = 1) {
        const auto value = std::to_string(counter.load(std::memory_order_relaxed) * scale);
        if (json) out += "\"" + std::string(key) + "\":" + value + ",";
        else out += std::string(key) + "=" + value + ",";
    };
    const auto begin = [&](const char* name) {
        if (json) out += "\"" + std::string(name) + "\":{";
        else out += std::string(name) + "_thread_" + std::to_string(tid) + ":";
    };
    const auto finish = [&] {
        out.pop_back();
        out += json ? "}," : "\r\n";
    };
    begin("recv_blocks");
    field("allocated_bytes", input.allocated);
    field("pinned_bytes", input.pinned);
    field("spare_bytes", input.spare);
    field("switches", input.switched);
    field("copied_bytes", input.copied);
    field("trims", input.trims);
    field("growth", input.growth);
    finish();
    if (!s) return out;
    begin("recv_ring");
    field("size", s->size);
    field("grows", s->grows);
    field("shrinks", s->shrinks);
    field("retired", s->retired);
    field("failures", s->failures);
    field("shorts", s->shorts);
    field("bridges", s->bridges);
    field("pending", s->pending);
    field("returns", s->returns);
    field("registrations", s->registrations);
    field("audits", s->audits);
    field("pages_added", s->pages_added);
    field("pages_released", s->pages_released);
    field("peak_demand", s->peak_demand);
    field("circulating_bytes", s->size, kRbufInitial);
    finish();
    return out;
}
}  // namespace tomo
