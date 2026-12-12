// multi_admin.cc -- cold transaction-only INFO census; keep its store walkers out of dispatch TUs.
#include "multidb.h"
#include "t_hash_ttl.h"
#include "../core/shard.h"

namespace tomo {
void multi_database_stats(Shard& shard, DatabaseStatsTable& stats, uint64_t cut,
                          uint64_t origin_conn_id) {
    auto& store = shard.store();
    store.atomic_set_read_context(cut, origin_conn_id);
    const auto account = [&](KvObj* object) {
        auto& row = stats[object->key_namespace()];
        ++row.keys;
        // Count hashes, not fields, from the image visible at this command's
        // transaction cut. The store's field-expiry gate is only a shard-wide
        // hint and can retain stale index entries or an allocation-failure bit.
        if (object->is_type(Type::Hash)) {
            const auto* slot = hash_ttl_slot(object);
            row.subexpiry += slot && *slot && !(*slot)->empty();
        }
        const int64_t deadline = object->expire_at_ms();
        if (deadline >= 0) {
            ++row.expires;
            row.ttl += std::max<int64_t>(0, deadline - shard.now_ms());
        }
    };
#if TOMO_STRICT_BUILD
    // STRICT11INFO: the census from the owner's counters when they are the walk's answer. With no
    // key deadline (expire_count) and no hash field TTL (field_expire_count) on this owner, every
    // physical key no record names adds exactly one key to its database's row and nothing else, so
    // the walk equals each database's physical key count (owner_database_keys), minus each
    // record-named key's physical object, plus its visible version accounted in full
    // (atomic_census_records). O(records) instead of O(keys): the walk held this owner (and, in a
    // claimed attempt, every writer of the shard) for the whole table and recorded every key for
    // validation. Validation is unchanged: a broad reader's certificate covers membership, TTL and
    // field-TTL counts. A linked FLUSH range record keeps the walk.
    if (store.expire_count() == 0 && store.field_expire_count() == 0) {
        uint32_t dropped[256] = {};
        if (store.atomic_census_records(
                cut, [&](KvObj* physical) { ++dropped[physical->key_namespace()]; },
                [&](KvObj* visible) { account(visible); })) {
            for (unsigned db = 0; db < stats.size(); ++db)
                stats[db].keys += store.owner_database_keys(static_cast<uint8_t>(db)) - dropped[db];
            store.atomic_clear_read_epoch();
            return;
        }
    }
#endif
    store.for_each([&](KvObj* object) {
        const Slice key = object->key();
        const uint64_t hash = FlatStore::hash_key(key);
        if (!store.atomic_physical_key_visible(hash, key, cut)) return;
        KvObj* visible = store.atomic_resolve(hash, key, cut);
        account(visible ? visible : object);
    });
    store.atomic_for_each_side_key(
        cut, [&](Slice key) { account(store.atomic_resolve(FlatStore::hash_key(key), key, cut)); });
    store.atomic_clear_read_epoch();
}
}  // namespace tomo
