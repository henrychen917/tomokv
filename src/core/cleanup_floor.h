#pragma once
#include <atomic>
#include <cstdint>

namespace tomo {

// Owner only, for cleanup after the commit cutoff has been sampled. A previous
// scan certified every ticket below floor. An unchanged slot says that a new
// scan could not advance that bound. See docs/design/versions.md.
struct CleanupFloor {
    uint64_t floor = UINT64_MAX;
    uint32_t position = 0;

    template<class Workers, class Slots>
    uint64_t sample(uint64_t cutoff, const Workers& workers, const Slots& slots) {
        const auto read = [&](uint32_t i) {
            return slots[workers[i]].load(std::memory_order_seq_cst);
        };
        if (floor != UINT64_MAX && position < workers.size() && read(position) == floor)
            return floor;

        uint64_t lowest = UINT64_MAX;
        uint32_t at = 0;
        for (uint32_t i = 0; i < workers.size(); ++i) {
            const auto value = read(i);
            if (value < lowest) {
                lowest = value;
                at = i;
            }
        }
        // A reader can observe a commit newer than our cutoff during the
        // scan. That scan did not certify the gap, even if its minimum stays.
        floor = lowest && lowest - 1 <= cutoff ? lowest : UINT64_MAX;
        position = at;
        return lowest;
    }
};

}  // namespace tomo
