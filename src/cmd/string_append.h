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
    const uint32_t length = old.n + suffix.n;  // command already checked the limit
    const auto inplace = shard.store().try_external_patch(hash, key, suffix, old.n, length, true);
    if (inplace == FlatStore::OverwriteResult::Updated) return XshardStringStoreResult::Stored;
    if (inplace == FlatStore::OverwriteResult::MaxmemoryOom)
        return XshardStringStoreResult::Maxmemory;
    const int64_t deadline = shard.store().deadline(hash, &previous);
    KvObj* replacement = nullptr;
    if (length <= kEmbedCap && shard.store().embed_budget_percent() != 25) {
        // Bounded private bytes; the owner constructs using the same policy as SET.
        char bytes[kEmbedCap];
        if (old.n) std::memcpy(bytes, old.p, old.n);
        if (suffix.n) std::memcpy(bytes + old.n, suffix.p, suffix.n);
        replacement = shard.store().make_set_string(
            key, Slice(bytes, length), deadline, previous.has_ttl_slot());
        if (!replacement) return XshardStringStoreResult::Oom;
    } else {
        replacement =
            kvobj_new_string(key, Slice("", 0), deadline, previous.has_ttl_slot(), true);
        if (!replacement) return XshardStringStoreResult::Oom;
        if (length) {
            void* bytes = alloc_raw(good_size(length));
            if (!bytes) {
                kvobj_free(replacement);
                return XshardStringStoreResult::Oom;
            }
            if (old.n) std::memcpy(bytes, old.p, old.n);
            if (suffix.n) std::memcpy(static_cast<char*>(bytes) + old.n, suffix.p, suffix.n);
            replacement->init_nonraw_length(length);
            replacement->flags |= KvObjFlags::OwnsExtern;
            std::memcpy(replacement->val_ptr(), &bytes, sizeof(bytes));
        }
    }
    replacement->set_eviction_meta(previous.eviction_meta());
    const auto result = notify ? shard.store_insert<true>(hash, replacement)
                               : shard.store_insert<false>(hash, replacement);
    if (result == FlatStore::InsertResult::Inserted) return XshardStringStoreResult::Stored;
    shard.store().discard_set_value(replacement);
    return result == FlatStore::InsertResult::MaxmemoryOom ? XshardStringStoreResult::Maxmemory
                                                           : XshardStringStoreResult::InsertFailed;
}
}  // namespace tomo
