#pragma once
#include <cstdint>
#include <limits>
#include "../base/geometry.h"
namespace tomo {
// Legacy cursors occupy bits 0..32 and 56..63. Tagging avoids ambiguity.
struct ScanCursor {
    static constexpr uint64_t tag = uint64_t{1} << 55;
    static constexpr uint64_t position_mask = (uint64_t{1} << 47) - 1;
    static constexpr uint64_t max_position = (uint64_t{1} << 33) - 1;
    // FlatStore capacities and home indices are uint32_t (two tables during rehash).
    static_assert(position_mask >= uint64_t{std::numeric_limits<uint32_t>::max()} * 2 + 1);
    uint32_t shard = 0, start = 0;
    uint64_t position = 0;
    bool spread = false;
    static constexpr ScanCursor decode(uint64_t value) {
        const bool tagged = value & tag;
        return {uint32_t(value >> 56), tagged ? uint32_t((value >> 47) & 255) : 0,
                value & (tagged ? position_mask : ((uint64_t{1} << 56) - 1)), tagged};
    }
    bool valid(uint32_t shards) const {
        return shard < shards && start < shards && position <= max_position;
    }
    constexpr uint64_t encode() const {
        return (uint64_t{shard} << 56) | position |
               (spread ? tag | (uint64_t{start} << 47) : 0);
    }
    uint64_t next(uint64_t inner, uint32_t shards) {
        position = inner;
        if (!inner) {
            shard = (shard + 1) % shards;
            if (shard == start) return 0;
        }
        return encode();
    }
};
static_assert([] {
    constexpr auto last = kMaxShards - 1;
    constexpr auto c = ScanCursor::decode(ScanCursor{last, last, ScanCursor::max_position, true}.encode());
    return c.shard == last && c.start == last && c.position == ScanCursor::max_position;
}());
inline uint32_t scan_spread_start(uint64_t sequence, uint32_t worker, uint32_t shards) {
    return (sequence + worker) % shards;
}
} // namespace tomo
