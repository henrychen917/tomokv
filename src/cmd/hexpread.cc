// Entry points of hash reads that must leave the hash as it stands: under an undecided atomic
// unit, during a snapshot capture or a write pause, or while a lapsed field is held for a
// cross-owner unit. They choose the version and build the view; the reply is written by the
// readers of t_hash.cc (hash_view_reply), the same code that answers every other hash read.
// Ordinary accesses keep t_hash.cc's eager reaping, notifications and accounting.
#include "t_hash_ttl.h"
#include "command.h"
#include "long_reply.h"
#include "long_yield.h"
#include "../core/shard.h"
#include "../exec/op.h"
#include <ctime>

namespace tomo {

bool HashReplyView::field_live(Slice field) const {
    const int64_t at = ttls->get(field);
    if (at > now_ms) store->judged_alive(object, at - 1);
    return at < 0 || at > now_ms;
}

uint64_t HashReplyView::random(uint64_t seed, uint64_t bound) {
    // Do not update the parked hash's PRNG. Only this reply's generator advances.
    if (!random_state) {
        timespec ts{};
        ::clock_gettime(CLOCK_MONOTONIC, &ts);
        random_state = seed ^ static_cast<uint64_t>(ts.tv_nsec) ^ static_cast<uint64_t>(ts.tv_sec);
        if (!random_state) random_state = 0x9e3779b97f4a7c15ULL;
    }
    random_state ^= random_state >> 12;
    random_state ^= random_state << 25;
    random_state ^= random_state >> 27;
    const uint64_t value = random_state * 0x2545f4914f6cdd1dULL;
    return static_cast<uint64_t>((static_cast<unsigned __int128>(value) * bound) >> 64);
}

namespace {
// The view costs one load: nothing is counted or walked until a reader asks for it, and a
// reader of one field never does.
HashReplyView hash_reply_view(Shard& shard, KvObj* object) {
    HashReplyView view;
    HashFieldTtl** slot = hash_ttl_slot(object);
    view.ttls = slot ? *slot : nullptr;
    view.now_ms = shard.now_ms();
    view.store = &shard.store();
    view.object = object;
    return view;
}
}  // namespace

bool hash_parked_reply(Shard& shard, Op& op) {
    // Resolve without touching the physical candidate. Safe reads return to the ordinary lookup.
    KvObj* object =
        shard.store().atomic_resolve(op.hash, op.key(), shard.store().atomic_read_epoch());
    if (!object || !object->is_type(Type::Hash)) return false;
    if (shard.store().atomic_read_owns_value(op.hash, op.key(), object)) return false;
    HashReplyView view = hash_reply_view(shard, object);
    shard.note_keyspace_read(object);
    return hash_view_reply(op, object, view);
}

// A read of the owned physical hash while its shard is being captured. The lookup has
// already booked the keyspace hit; filter lapsed fields without reaping. False: not answered.
bool hash_capture_reply(Shard& shard, Op& op, KvObj* object) {
    HashReplyView view = hash_reply_view(shard, object);
    return hash_view_reply(op, object, view);
}

}  // namespace tomo
