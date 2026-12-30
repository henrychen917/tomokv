// Diagnostic only. Each physical worker keeps its own block position
// across tenures. The issuer spends a clock only after winning admission.
#pragma once
#include <cerrno>
#include <cstdlib>
#include <atomic>
#include <bit>
#include <cstdint>
#include <mutex>
#include <sys/random.h>
#include <time.h>
#include "../core/genthread_pipeline.h"

namespace tomo {
class ParkSample {
    static constexpr unsigned block = kGenthreadExBatchOps;
    static_assert(std::has_single_bit(block));
    // The top byte is the regular Wake tag. The next 24 bits identify
    // the selected generation and the low word carries the submit time.
    // Keep full times locally across clock wrap and never reuse an ID.
    static constexpr uint64_t last = (uint64_t{1} << 24) - 1;
    uint64_t generation_ = 0, armed_ns_ = 0, sent_ns_ = 0, ticket_ = 0;
    unsigned remaining_ = 0, selected_ = 0;
    std::atomic<uint64_t> offer_{0};
    std::mutex lock_;
    static void maximum(std::atomic<uint64_t>& counter, uint64_t n) {
        if (counter.load(std::memory_order_relaxed) < n)
            counter.store(n, std::memory_order_relaxed);
    }
public:
    std::atomic<uint64_t> selected{0}, matched{0}, ambiguous{0}, missing{0};
    std::atomic<uint64_t> raw_max_ns{0}, episode_max_ns{0}, previous_ns{0}, latest_ns{0};

    static uint64_t clock_ns() {
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return ts.tv_sec * 1000000000ull + ts.tv_nsec;
    }
    bool begin(uint64_t stamp) {
        if (!remaining_) {
            unsigned offset;
            ssize_t n;
            do n = getrandom(&offset, sizeof(offset), 0); while (n < 0 && errno == EINTR);
            if (n != sizeof(offset)) std::abort();
            remaining_ = block;
            selected_ = offset & (block - 1);
        }
        if (--remaining_ != selected_ || generation_ == last) return false;
        std::lock_guard lock(lock_);
        armed_ns_ = stamp;
        sent_ns_ = ticket_ = 0;
        selected.store(++generation_, std::memory_order_relaxed);
        offer_.store(generation_ << 32, std::memory_order_release);
        return true;
    }
    uint64_t offer() const { return offer_.load(std::memory_order_acquire); }
    template<class Clock>
    uint64_t submit(uint64_t id, Clock clock) {
        if (!id) return 0;
        std::lock_guard lock(lock_);
        if (id != offer()) return 0;
        offer_.store(0, std::memory_order_release);
        sent_ns_ = clock();
        return ticket_ = id | uint32_t(sent_ns_);
    }
    // Called only for selected parks. A mixed batch cannot establish
    // causality. Preserve its raw upper bound separately from valid pairs.
    void finish(uint64_t returned, uint64_t ticket, bool mixed) {
        std::lock_guard lock(lock_);
        offer_.store(0, std::memory_order_release);
        maximum(episode_max_ns, returned - armed_ns_);
        if (!ticket_ || returned < sent_ns_) {
            ++missing;
            return;
        }
        uint64_t cost = returned - sent_ns_;
        maximum(raw_max_ns, cost);
        if (mixed || ticket != ticket_) {
            ++ambiguous;
            return;
        }
        previous_ns.store(latest_ns.load());
        latest_ns.store(cost);
        ++matched;
    }
};
}  // namespace tomo
