// Dense worker IDs index two mask words. OS CPU numbers never index those masks.
// Shard IDs occupy the top byte of a SCAN cursor, including shard 255.
#pragma once
#include <cstdint>
namespace tomo {
inline constexpr uint32_t kMaxThreads = 2 * 8 * sizeof(uint64_t);
inline constexpr uint32_t kMaxShards = UINT8_MAX + 1u;
// The most commands that one connection can have in flight: its window, see net/rob.h.
inline constexpr uint32_t kRobWindow = 64;
}  // namespace tomo
