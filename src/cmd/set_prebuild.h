// A remote SET crosses a different boundary from owner string construction
// and lending. The producer cannot tell whether admission or in-place reuse
// will win on the owner. Demand evidence covering all three outcomes.
#pragma once
#include "../store/kvobj.h"
#include <span>

namespace tomo::prebuild {
struct Cost {
    uint64_t owner, producer, remote_free, error;
    bool wins() const {
        if (!owner || !producer || !remote_free || producer >= owner) return false;
        const auto saved = owner - producer;
        return remote_free < saved && error < saved - remote_free;
    }
};
struct Route {
    uint32_t producer = 0, owner = 0;
    size_t header = 0, payload = 0;
    Cost insert{}, overwrite{}, refused{};
    // Only the initial row spans all remote placements and SET options.
    // Measured rows are exact and price the plain SET header only.
    uint32_t seed_min_bytes = 0;

    bool covers(uint32_t bytes) const {
        if (seed_min_bytes) return bytes >= seed_min_bytes;
        return producer != owner && payload == good_size(bytes) &&
               insert.wins() && overwrite.wins() && refused.wins();
    }
};

// A fixed seed. Measured prices would have to replace the entire table, and a
// route without a price or with a worse one would have to stay on the owner.
inline constexpr Route initial[] = {{.seed_min_bytes = 8193}};
inline constinit std::span<const Route> routes{initial};

inline bool supported_size(uint32_t bytes) {
    if (!bytes) return false;
    for (const auto& r : routes)
        if (r.covers(bytes)) return true;
    return false;
}
inline bool eligible(Slice key, Slice value, uint32_t producer, uint32_t owner, bool options) {
    if (!value.n || producer == owner) return false;
    for (const auto& r : routes) {
        if (!r.covers(value.n)) continue;
        if (!r.seed_min_bytes &&
            (options || r.producer != producer || r.owner != owner ||
             r.header != good_size(kvobj_alloc_size(key.identity(), value.n, false, Enc::Extern))))
            continue;
        return !string_embeds(value.n);  // the value has a block of its own, which can come ready-made
    }
    return false;
}
}  // namespace tomo::prebuild
