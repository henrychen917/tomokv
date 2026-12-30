// A page keeps the probe chains it started with. The collection pins the rows themselves
// (including a sorted set's nodes). Here a slot only has to remember which row it named,
// which home that row belonged to, and whether a probe stopped here.
#pragma once
#include "pinned_rows.h"
#include <cstdlib>
#include <memory>

namespace tomo {

struct ScanSlot {
    static constexpr uintptr_t empty = UINTPTR_MAX, tomb = empty - 1;
    uintptr_t row;
    uint32_t hash;
};

// One per physical array, created only by a scan that pauses. It follows the array when
// the front table falls behind. Once the writer retires the array, its last reader owns it.
struct ScanIndex {
    PinnedRows<ScanSlot> versions;
    std::unique_ptr<void, decltype(&std::free)> retired{nullptr, &std::free};
};

struct RetireIndex {
    std::shared_ptr<ScanIndex> index;
    void operator()(void* p) {
        if (index) {
            index->retired.reset(p);
            index.reset();
        } else {
            std::free(p);
        }
    }
};

}  // namespace tomo
