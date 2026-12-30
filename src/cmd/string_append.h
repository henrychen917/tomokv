#pragma once
#include "string_mutation.h"

namespace tomo {
// APPEND reuses eligible unarmed external blocks. Otherwise keep immutable
// replacement, filling the final external allocation exactly once.
[[gnu::noinline]] inline XshardStringStoreResult store_appended_string(Shard& shard, Slice key,
                                                                       uint64_t hash,
                                                                       const KvObj& previous,
                                                                       Slice old, Slice suffix,
                                                                       bool notify) {
    uint32_t length;
    if (__builtin_add_overflow(old.n, suffix.n, &length)) return XshardStringStoreResult::Oom;
    const auto inplace = shard.store().try_external_patch(hash, key, suffix, old.n, length, true);
    if (inplace == FlatStore::OverwriteResult::Updated) return XshardStringStoreResult::Stored;
    if (inplace == FlatStore::OverwriteResult::MaxmemoryOom)
        return XshardStringStoreResult::Maxmemory;
    const int64_t deadline = shard.store().deadline(hash, &previous);
    // Raw at any length, as Redis reports it, and the next APPEND can go on in the same block.
    KvObj* replacement = kvobj_new_raw_string(key, length, deadline, previous.has_ttl_slot());
    if (!replacement) return XshardStringStoreResult::Oom;
    auto* bytes = static_cast<char*>(replacement->external_ptr());
    if (old.n) std::memcpy(bytes, old.p, old.n);
    if (suffix.n) std::memcpy(bytes + old.n, suffix.p, suffix.n);
    shard.store().record_string_build(replacement);
    replacement->set_eviction_meta(shard.store().eviction_score(&previous));
    const auto result = notify ? shard.store_insert<true>(hash, replacement)
                               : shard.store_insert<false>(hash, replacement);
    if (result == FlatStore::InsertResult::Inserted) return XshardStringStoreResult::Stored;
    shard.store().discard_set_value(replacement);
    return result == FlatStore::InsertResult::MaxmemoryOom ? XshardStringStoreResult::Maxmemory
                                                           : XshardStringStoreResult::InsertFailed;
}
}  // namespace tomo
