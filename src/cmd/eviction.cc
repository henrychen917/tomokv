// Periodic owner-side maxmemory enforcement, including idle CONFIG SET.
// Kept out of the header so its victim search cannot affect command inlining.
#include "../store/flatstore.h"
#include "client_pause.h"

namespace tomo {
// The steps of memory_evict (store/memory_budget.h) for a store above its lease: the budget and
// a look at the whole server come before any key.
struct FlatStore::TurnEviction {
    FlatStore& store;
    uint64_t* tour;
    MemoryLease& lease = store.storesize_state()->lease;
    bool covered() { return store.lease_cover(); }
    bool look_due() { return lease.budget && lease.look_due(); }
    MemoryVerdict lend(uint64_t rest, MemoryVerdict most) {
        return store.lease_lend(store.charged_bytes(), rest, {}, most);
    }
    bool evict_one() {
        uint64_t left = store.capacity();
        auto* victim = store.choose_victim<false>(tour ? tour : &left);
        return victim && store.evict_selected(victim);
    }
};

uint32_t FlatStore::evict_over_limit(uint64_t* tour) {
    if (!eviction_due()) return 0;
    note_deficit(0, charged_bytes());
    hash_view_shed();
    if (!has_evictable() || client_pause_expiry_held() ||
        charged_bytes(ViewCharge::AfterGrace) <= maxmemory_limit_ ||
        (atomic_pending_ && atomic_pending_->group_installing))
        return 0;
    TurnEviction step{*this, tour};
    const bool evicted = memory_evict(step);
    // A store that paid its part of a debt was above its lease until now: say when it is under.
    if (evicted && !eviction_due()) (void)lease_cover();
    return evicted;
}

}  // namespace tomo
