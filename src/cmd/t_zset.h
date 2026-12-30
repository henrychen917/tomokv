#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "../base/slice.h"

namespace tomo {

class Shard;
struct KvObj;

struct ZsetEntry {
    std::string member;
    double score = 0;
};

enum class ZsetOwnerResult : uint8_t {
    Ok,
    Missing,
    WrongType,
    Oom,
    Maxmemory,
    InsertFailed,
};

// Share CD13's cold adapter while retaining its local lambda identity and ordinary ZSET
// code generation. An exported setter changes GCC's inlining of unrelated ZSET bodies.
#define TOMO_ZSET_COPY_EVICTION_META(new_object, old_metadata)                 \
    [](KvObj * replacement, uint8_t meta) __attribute__((noinline, flatten)) { \
        replacement->set_eviction_meta(meta);                                  \
    }                                                                          \
    (new_object, old_metadata)

// The pinned Redis 7.4.10 oracle (f103d127b) rejects every negative LIMIT offset,
// for both compact and expanded zsets. Older 7.4 builds accidentally counted backwards
// in the skiplist path; preserving that quirk made cgaps seed 28 store a member where
// the oracle deleted the destination. Rank ranges still accept negative indices, and a
// negative LIMIT count still means unbounded: only this offset is invalid.
// Keep the encoding argument for the shared local/scatter callers; it cannot change
// the result. `available` counts entries inside the range, in either iteration order.
inline bool zset_resolve_limit_offset(int64_t offset, uint64_t available, bool /*expanded*/,
                                      uint64_t& resolved) {
    if (offset < 0) return false;
    resolved = static_cast<uint64_t>(offset);
    return resolved < available;
}

// Point queries borrow the owner's already resolved object for one call.
// GEOADD validates every coordinate before handing its scores to ZADD.
class Op;
struct ZsetScoreMember {
    double score;
    Slice member;
};
bool zset_member_score(KvObj* object, Slice member, double& score);
// The ranks of the members of an expanded set with min <= score < end; false: there are none.
bool zset_rank_span(KvObj* object, double min, double end, uint64_t& rank, uint64_t& count);
void zset_geoadd(Shard& shard, Op& op, const std::vector<ZsetScoreMember>& pairs, bool nx, bool xx,
                 bool ch, bool notify);

// Range queries and STORE still materialize an ordered result.
ZsetOwnerResult zset_copy_entries(KvObj* object, std::vector<ZsetEntry>& entries);
ZsetOwnerResult zset_owner_read(Shard& shard, Slice key, uint64_t hash, bool notify,
                                bool read_stats, std::vector<ZsetEntry>& entries,
                                int64_t& expire_at_ms, bool* reserve_ttl_slot = nullptr);
ZsetOwnerResult zset_owner_replace(Shard& shard, Slice key, uint64_t hash, bool notify,
                                   const std::vector<ZsetEntry>& entries, int64_t expire_at_ms,
                                   uint8_t eviction_meta, bool expanded,
                                   bool reserve_ttl_slot = false);

// SORT converts a zset source to the expanded encoding on the oracle and never converts back:
// SORT, SORT_RO and even a BY-nosort SORT all do it, because sorting wants indexed access. It
// produces no reply of its own, but OBJECT ENCODING exposes this change to clients.
//
// The key is looked up LIVE and in place: callers must not hand in a pointer they already hold,
// because on the scatter path that pointer can be an MVCC-tracked version rather than the store's
// current entry, and because externalising an embedded zset replaces the object. Call this BEFORE
// taking the pointer the command will read. Owner-thread only. Allocation failure leaves the key
// compact and is not reported: the encoding is a fidelity detail, never a reason to fail a read.
void zset_sort_promote(Shard& shard, uint64_t hash, Slice key, bool notify);

}  // namespace tomo
