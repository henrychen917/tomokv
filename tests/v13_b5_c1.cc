// Characterize the inherited GET/MGET seam without instantiating a server.
// Compile the actual Shard setter and F3 gather cutover.
#include "src/core/shard.h"
#include <cassert>
#include <cstdio>

struct ValueSlot {
    // As in src/cmd/scatter_engine.inc:
    static constexpr uint32_t kInline = sizeof(const char*);
    // (tests/source_excerpts.py compares)
};

int main() {
    tomo::Shard shard;
    shard.set_zc_min(0);
    const auto off = shard.zc_min();
    shard.set_zc_min(UINT32_MAX);
    bool alias = off == shard.zc_min();
    shard.set_zc_min(ValueSlot::kInline * 2);
    // As in src/cmd/scatter_engine.inc:
    const uint32_t cutover = shard.zc_min();
    // (tests/source_excerpts.py compares)
    std::printf("off=%u max_alias=%d GET=%u MGET=%u\n", off, alias, shard.zc_min(), cutover);
    return alias || cutover != shard.zc_min();
}
