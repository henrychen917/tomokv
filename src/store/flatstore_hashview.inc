// Members of FlatStore. Allocation happens once at boot, before any reader exists.
// The sidecar destructor frees live views; dropped views belong solely to QSBR.
bool prepare_read_local_hash_views(uint32_t slots) {
    if (!slots) return true;
    auto* state = read_local_store_state();
    if (!state || state->hash_views_owner) return false;
    auto* cache = HashViewCache::create(slots);
    if (!cache) return false;
    state->hash_views_owner = cache;
    state->hash_views = cache;
    return true;
}

HashViewCache* hash_view_cache_owner() {
    auto* state = read_local_store_state();
    return state ? state->hash_views_owner : nullptr;
}
const HashViewCache* hash_view_cache_stats() const {
    const auto* state = read_local_store_state();
    return state ? state->hash_views : nullptr;
}
HashReadView* hash_view_acquire(uint64_t hash) const {
    const auto* cache = read_local_store_state_armed().hash_views;
    if (!cache) return nullptr;
    return HashViewCache::pointer(cache->slots[cache->index(hash)].load(std::memory_order_acquire));
}
bool hash_view_present(uint64_t hash) const {
    const auto* cache = read_local_store_state_armed().hash_views;
    if (!cache) return false;
    // Parse has no view lifetime. Do not dereference the pointer, even for identity.
    const uint64_t word = cache->slots[cache->index(hash)].load(std::memory_order_relaxed);
    return (word & HashViewCache::kPtrMask) &&
           (word & ~HashViewCache::kPtrMask) == (hash & ~HashViewCache::kPtrMask);
}
bool hash_view_over_maxmemory() const {
    return maxmemory_enabled_ && accounted_bytes() > maxmemory_limit_;
}
static void read_local_reclaim_hash_view(void*, void* payload, size_t allocation) {
    free_sized(payload, allocation);
}
void hash_view_drop_slot(HashViewCache& cache, uint32_t index, HashViewDrop reason) {
    auto& slot = cache.slots[index];
    auto* view = HashViewCache::pointer(slot.load(std::memory_order_relaxed));
    if (!view) return;
    const uint32_t allocation = view->allocation;
    slot.store(0, std::memory_order_release);
    cache.live.fetch_sub(1, std::memory_order_relaxed);
    cache.bytes.fetch_sub(allocation, std::memory_order_relaxed);
    cache.count(reason == HashViewDrop::Write ? HashViewCounter::DroppedWrite :
                reason == HashViewDrop::Retire ? HashViewCounter::DroppedRetire :
                reason == HashViewDrop::Atomic ? HashViewCounter::DroppedAtomic :
                                                 HashViewCounter::EvictedClock);
    read_local_store_state_armed().retire_sink.retire(
        this, view, allocation, &FlatStore::read_local_reclaim_hash_view);
}
void hash_view_drop(uint64_t hash, HashViewDrop reason) {
    auto* cache = read_local_store_state_armed().hash_views_owner;
    if (!cache || !cache->live.load(std::memory_order_relaxed)) return;
    const uint32_t index = cache->index(hash);
    auto* view = HashViewCache::pointer(cache->slots[index].load(std::memory_order_relaxed));
    if (view && view->key_hash == hash) hash_view_drop_slot(*cache, index, reason);
}
void hash_view_publish(HashViewCache& cache, HashReadView* view) {
    auto& slot = cache.slots[cache.index(view->key_hash)];
    if (slot.load(std::memory_order_relaxed)) std::abort();
    cache.bytes.fetch_add(view->allocation, std::memory_order_relaxed);
    cache.live.fetch_add(1, std::memory_order_relaxed);
    slot.store(HashViewCache::word(view), std::memory_order_release);
}
void hash_view_clear_all() {
    auto* cache = read_local_store_state_armed().hash_views_owner;
    if (!cache || !cache->live.load(std::memory_order_relaxed)) return;
    for (uint32_t i = 0; i <= cache->mask; ++i)
        hash_view_drop_slot(*cache, i, HashViewDrop::Retire);
    std::memset(cache->candidate.get(), 0, (cache->mask + 1) * sizeof(uint32_t));
}
void hash_view_on_retire(const KvObj* object) {
#ifndef TOMO_RLHASH_FAULT_NO_RETIRE_DROP
    auto* cache = read_local_store_state_armed().hash_views_owner;
    if (!cache || !cache->live.load(std::memory_order_relaxed) || !object->is_type(Type::Hash))
        return;
    const uint32_t index = cache->index(hash_key(object->key()));
    auto* view = HashViewCache::pointer(cache->slots[index].load(std::memory_order_relaxed));
    if (view && view->source == object) hash_view_drop_slot(*cache, index, HashViewDrop::Retire);
#else
    (void)object;
#endif
}
