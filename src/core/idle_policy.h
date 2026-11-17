// Owner-written idle diagnostics, kept outside the locked worker layouts.
#pragma once
#include <atomic>
#include <cstdint>
namespace tomo {
struct alignas(64) IdleStats {
    std::atomic<uint64_t> parks{0}, empty_passes{0}, spin_passes{0}, shortened{0};
    static void note(std::atomic<uint64_t>& counter) {
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
};
inline constexpr uint32_t kExSpinBudget = 2048;
// Called only after a pass found no work; park after 64 consecutive empty passes.
// Reaching the limit still requires the caller's audit and arm/recheck protocol.
inline bool idle_spin_again(uint32_t& passes, IdleStats& stats) {
    IdleStats::note(stats.empty_passes);
#ifdef TOMO_IDLE_SPIN_PRE
    const uint32_t limit = kExSpinBudget;
#else
    const uint32_t limit = 64;
#endif
    if (++passes < limit) {
        IdleStats::note(stats.spin_passes);
        return true;
    }
    if (limit < kExSpinBudget) IdleStats::note(stats.shortened);
    passes = 0;
    return false;
}
}  // namespace tomo
