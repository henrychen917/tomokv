// Physical storage, including free lists and retired arenas still named by owners.
// One row per issuing worker. EXEC's private pools contribute to the same row.
// INFO samples counters only, never a live pool or a pointer in a fragment.
#pragma once
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace tomo {
struct alignas(64) ScatterMemory {
    struct Class {
        std::atomic<uint64_t> blocks{0}, allocations{0};
        void acquire() {
            blocks.fetch_add(1, std::memory_order_relaxed);
            allocations.fetch_add(1, std::memory_order_relaxed);
        }
        void release() { blocks.fetch_sub(1, std::memory_order_relaxed); }
    };
    // The layout and argument count are uint32_t. Doubling rounds the last
    // representable request to 2^32. A group can pack many uint32_t values.
    static constexpr unsigned arena_classes = std::numeric_limits<uint32_t>::digits + 1;
    static constexpr unsigned gather_classes = std::numeric_limits<size_t>::digits;
    Class arena[arena_classes], gather[gather_classes];
    std::atomic<uint64_t> deferred_bytes{0};
};
}  // namespace tomo
