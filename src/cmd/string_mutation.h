#pragma once
#include "xshard.h"
#include "../core/shard.h"

namespace tomo {
// Redis dbUnshareStringValue produces a raw string even for a no-op bitmap write.
// Replace immutable records through the ordinary store/QSBR publication path.
[[gnu::noinline]] inline XshardStringStoreResult store_mutable_string(
    Shard& shard, Slice key, uint64_t hash, Slice old, uint32_t length, int64_t deadline,
    bool reserve_ttl, bool notify, uint32_t offset, Slice patch) {
    if (old.n > length || uint64_t(offset) + patch.n > length)
        return XshardStringStoreResult::InsertFailed;
    KvObj* previous = shard.store().find_no_touch(hash, key);
    const uint8_t meta = previous ? shard.store().eviction_score(previous) : 0;
    // The command explicitly requests Redis's unshared raw encoding.
    KvObj* replacement = kvobj_new_raw_string(key, length, deadline, reserve_ttl);
    if (!replacement) return XshardStringStoreResult::Oom;
    // The payload is an unpublished raw block: the old bytes, zeros up to the change, the change.
    // Written here, each byte is written once and nothing else holds the value meanwhile.
    auto* bytes = static_cast<char*>(replacement->external_ptr());
    if (old.n) std::memcpy(bytes, old.p, old.n);
    if (offset > old.n) std::memset(bytes + old.n, 0, offset - old.n);
    if (patch.n) std::memcpy(bytes + offset, patch.p, patch.n);
    const uint32_t written = std::max(old.n, offset + patch.n);
    if (written < length) std::memset(bytes + written, 0, length - written);
    replacement->set_eviction_meta(meta);
    const auto result = notify ? shard.store_insert<true>(hash, replacement)
                               : shard.store_insert<false>(hash, replacement);
    if (result == FlatStore::InsertResult::Inserted) return XshardStringStoreResult::Stored;
    shard.store().discard_set_value(replacement);
    return result == FlatStore::InsertResult::MaxmemoryOom ? XshardStringStoreResult::Maxmemory
                                                           : XshardStringStoreResult::InsertFailed;
}
}  // namespace tomo
