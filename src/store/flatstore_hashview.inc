// Members of FlatStore. The cache is made at boot, before any reader exists; its directory grows
// with the views, its notes with the hashes that are read (HashViewCache::grow_slots, grow_notes). The sidecar destructor frees live views; dropped views
// belong solely to QSBR. Directory, immutable reader slots and the owner's notes have separate
// allocations. Charge their individual classes when testing available room.
static size_t hash_view_directory_bytes(uint32_t slots) {
    return good_size(sizeof(HashViewCache)) + HashViewCache::directory_bytes(slots) +
           HashViewCache::candidate_bytes(slots);
}
// `ceiling` is the shard's share of memory for everything, `limit` the most this cache may hold.
bool prepare_read_local_hash_views(uint32_t slots, uint64_t ceiling = UINT64_MAX,
                                   uint64_t limit = UINT64_MAX) {
    if (!slots) return true;
    auto* state = read_local_store_state();
    if (!state || state->hash_views_owner) return false;
    auto* cache = HashViewCache::create(slots);
    if (!cache) return false;
    cache->ceiling = ceiling;
    cache->limit = std::min(limit, HashViewCache::kMostBytes);
    cache->directory.store(hash_view_directory_bytes(slots), std::memory_order_relaxed);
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
    const auto directory = cache->view_directory();
    const uint32_t home = HashViewCache::index(hash, directory.mask);
    for (uint32_t way = 0; way < HashViewCache::kWays; ++way) {
        const uint64_t word = directory.slots[home ^ way].load(std::memory_order_acquire);
        if ((word ^ hash) & ~HashViewCache::kPtrMask) continue;
        auto* view = HashViewCache::pointer(word);
        if (view && view->key_hash == hash) return view;
    }
    return nullptr;
}
bool hash_view_present(uint64_t hash) const {
    const auto* cache = read_local_store_state_armed().hash_views;
    if (!cache) return false;
    // Parse has no view lifetime. Do not dereference the pointer, even for identity.
    const auto directory = cache->view_directory();
    const uint32_t home = HashViewCache::index(hash, directory.mask);
    for (uint32_t way = 0; way < HashViewCache::kWays; ++way) {
        const uint64_t word = directory.slots[home ^ way].load(std::memory_order_relaxed);
        if ((word & HashViewCache::kPtrMask) &&
            (word & ~HashViewCache::kPtrMask) == (hash & ~HashViewCache::kPtrMask)) return true;
    }
    return false;
}
// Admission always includes the physical charge. For victim selection
// alone, also ask whether the owner would still be over budget after
// grace. A directory stays allocated even after the last
// view is freed. Never promise its bytes as a future refund.
enum class ViewCharge { Physical, AfterGrace };
uint64_t hash_view_charge(ViewCharge charge) const {
    const auto* cache = hash_view_cache_stats();
    if (!cache) return 0;
    const auto usage = cache->usage();
    // A committed grant swaps reserved bytes for physical bytes in this
    // same sample. Grace only refunds the unlinked physical arrays.
    const auto physical = charge == ViewCharge::AfterGrace ? cache->directory.load(std::memory_order_relaxed) + usage.live
                                                           : usage.physical;
    return physical + usage.reserved;
}
// A view is optional. Under a memory limit it may take what this store's lease and the server's
// budget have free right now; the owner's next turn then leases what it took.
uint64_t hash_view_room(const HashViewCache& cache) const {
    const auto used = charged_bytes();
    const auto cap = maxmemory_enabled_ ? std::min(cache.ceiling, memory_reach()) : cache.ceiling;
    return cap - std::min(cap, used);
}
bool hash_view_may_add(const HashViewCache& cache, uint64_t bytes) const {
    const auto usage = cache.usage();
    return usage.physical + usage.reserved + bytes <= cache.limit && bytes <= hash_view_room(cache);
}
// Owner only. More hashes are read here than there are places for notes. A hash that is forgotten
// before it is read again never gets a view. So the notes grow, up to a place for each two lines of
// the limit: the smallest view takes one and its places most of another, so more are of no use.
bool hash_view_more_notes(HashViewCache& cache) {
    return 2 * (uint64_t{cache.notes_mask} + 1) * 128 <= cache.limit &&
           hash_view_may_add(cache, cache.notes_growth()) && cache.grow_notes();
}
// Owner only. A view of `size` bytes needs the room of others.
bool hash_view_full(const HashViewCache& cache, uint64_t size) const {
    const auto usage = cache.usage();
    return cache.directory.load(std::memory_order_relaxed) + usage.live + usage.reserved + size > cache.limit;
}
// Owner only. Finds a place for a view of `size` bytes, or returns false. Three things can be in
// the way. The directory is half full: it doubles, if the limit has room for both. The hash's line
// is full: a view on it that nobody read since the last look gives way. The limit is reached:
// the hand goes round the whole directory and takes such views, wherever they are. It stops at the
// first view that was read, so a round takes as many paid reads as there are views in use, and
// "nobody read it" means nobody in all that time. `work` is what the reader has paid, in bytes,
// and the hand reads no more memory than that. It goes on from there the next time, so views that
// are no longer read cannot hold the limit for ever.
bool hash_view_make_room(HashViewCache& cache, uint64_t hash, uint32_t size, uint64_t work) {
    constexpr uint64_t kLine = 64;
    auto directory = cache.view_directory();
    const uint64_t slots = uint64_t{directory.mask} + 1;
    if (2 * (uint64_t{cache.live.load(std::memory_order_relaxed)} + 1) > slots &&
        hash_view_may_add(cache, cache.slots_growth() + size) && cache.grow_slots())
        directory = cache.view_directory();
    auto view_at = [&](uint32_t i) {
        return HashViewCache::pointer(directory.slots[i].load(std::memory_order_relaxed));
    };
    auto passed_over = [&](uint32_t i) {
        const bool used = cache.used(i);
        if (auto* view = view_at(i); !view->looked_at) {
            view->looked_at = 1;
            ++cache.tried;
            cache.proved += used;
        }
        if (used) {
            cache.mark_used(i, false);
            return false;
        }
        hash_view_drop_slot(cache, i, HashViewDrop::Clock);
        return true;
    };
    const uint32_t home = HashViewCache::index(hash, directory.mask);
    bool place = false;
    for (uint32_t way = 0; way < HashViewCache::kWays && !place; ++way) place = !view_at(home ^ way);
    for (uint32_t way = 0; way < HashViewCache::kWays && !place; ++way) place = passed_over(home ^ way);
    if (!place) return false;
    while (hash_view_full(cache, size) && cache.live.load(std::memory_order_relaxed)) {
        cache.hand = (cache.hand + 1) & directory.mask;
        if (!cache.hand) {
            cache.tried /= 2;
            cache.proved /= 2;
        }
        uint64_t cost = sizeof(HashViewCache::Slot);
        if (view_at(cache.hand)) {
            cost += kLine;
            if (!passed_over(cache.hand)) break;
        }
        if (work < cost) break;
        work -= cost;
    }
    return true;
}
// The owner serializes builds and all other debits on this shard. A grace
// return racing the sample can only leave more room. Recheck on new demand.
bool hash_view_reserve(HashViewCache::Grant& grant, uint32_t size) const {
    auto& cache = grant.cache;
    grant.room = hash_view_room(cache);
    const auto usage = cache.usage();
    const uint64_t held = usage.physical + usage.reserved;
    if (cache.failed_size && cache.failed_key == grant.hash &&
        size >= cache.failed_size && grant.room <= cache.failed_room) return false;
    if (size > grant.room || held + size > cache.limit ||
        (cache.draining && held > cache.directory.load(std::memory_order_relaxed))) {
        cache.count(HashViewCounter::RefusedBudget);
        if (size > grant.room) {
            cache.failed_key = grant.hash;
            cache.failed_size = size;
            cache.failed_room = grant.room;
        }
        return false;
    }
    grant.size = size;
    cache.charges.fetch_add(size / HashViewCache::kUnit * HashViewCache::reserve_unit, std::memory_order_release);
    return true;
}
// Used by owner admission, CONFIG and cron before considering any key.
// A pinned copy remains charged until its reclaim callback runs.
// True when there were any.
bool hash_view_shed() {
    auto* cache = hash_view_cache_owner();
    if (!cache) return false;
    const bool draft = std::exchange(cache->draft, nullptr) != nullptr;
    if (!cache->live.load(std::memory_order_relaxed)) return draft;
    cache->draining = true;
    cache->shed.fetch_add(cache->usage().live, std::memory_order_relaxed);
    hash_view_clear_all();
    return true;
}
static void read_local_reclaim_hash_view(void* context, void* payload, size_t allocation) {
    free_sized(payload, allocation);
    static_cast<HashViewCache*>(context)->free_array(allocation);
}
void hash_view_drop_slot(HashViewCache& cache, uint32_t index, HashViewDrop reason) {
    auto& slot = cache.view_directory().slots[index];
    auto* view = HashViewCache::pointer(slot.load(std::memory_order_relaxed));
    if (!view) return;
    const uint32_t allocation = view->allocation;
    slot.store(0, std::memory_order_release);
    cache.unlink_array(allocation);
    cache.live.fetch_sub(1, std::memory_order_relaxed);
    cache.bytes.fetch_sub(allocation, std::memory_order_relaxed);
    cache.count(reason == HashViewDrop::Write ? HashViewCounter::DroppedWrite :
                reason == HashViewDrop::Retire ? HashViewCounter::DroppedRetire :
                reason == HashViewDrop::Atomic ? HashViewCounter::DroppedAtomic :
                                                 HashViewCounter::EvictedClock);
    read_local_store_state_armed().retire_sink.retire(
        &cache, view, allocation, &FlatStore::read_local_reclaim_hash_view);
}
void hash_view_drop(uint64_t hash, HashViewDrop reason) {
    auto* cache = read_local_store_state_armed().hash_views_owner;
    if (!cache) return;
    cache->drop_draft(hash);
    if (!cache->live.load(std::memory_order_relaxed)) return;
    const uint32_t index = cache->find(hash);
    if (index != HashViewCache::kNone) hash_view_drop_slot(*cache, index, reason);
}
void hash_view_publish(HashViewCache::Grant& grant, HashReadView* view) {
    auto& cache = grant.cache;
    const auto directory = cache.view_directory();
    const uint32_t home = HashViewCache::index(view->key_hash, directory.mask);
    uint32_t way = 0;
    while (way + 1 < HashViewCache::kWays && directory.slots[home ^ way].load(std::memory_order_relaxed)) ++way;
    auto& slot = directory.slots[home ^ way];
    if (slot.load(std::memory_order_relaxed) || grant.size != view->allocation ||
        grant.hash != view->key_hash) std::abort();
    grant.commit();
    cache.bytes.fetch_add(view->allocation, std::memory_order_relaxed);
    cache.live.fetch_add(1, std::memory_order_relaxed);
    slot.store(HashViewCache::word(view), std::memory_order_release);
}
void hash_view_clear_all() {
    // Armed clear and flush run on the owner with the sidecar installed.
    atomic_trim_spares(0);
    auto* cache = read_local_store_state_armed().hash_views_owner;
    if (!cache) return;
    cache->draft.reset();
    if (!cache->live.load(std::memory_order_relaxed)) return;
    const uint32_t mask = cache->view_directory().mask;
    for (uint32_t i = 0; i <= mask; ++i)
        hash_view_drop_slot(*cache, i, HashViewDrop::Retire);
    std::fill_n(cache->candidate.get(), size_t{cache->notes_mask} + 1, HashViewCache::Candidate{});
}
void hash_view_on_retire(const KvObj* object, const KvObj* replacement) {
#ifndef TOMO_RLHASH_FAULT_NO_RETIRE_DROP
    auto* cache = read_local_store_state_armed().hash_views_owner;
    if (!cache || !object->is_type(Type::Hash)) return;
    if (cache->draft && cache->draft->source == object) cache->draft.reset();
    if (!cache->live.load(std::memory_order_relaxed)) return;
    const uint32_t index = cache->find(hash_key(object->key()));
    if (index == HashViewCache::kNone) return;
    const auto* view = HashViewCache::pointer(
        cache->view_directory().slots[index].load(std::memory_order_relaxed));
    if (view->source != object) return;
    // A small hash is written as a new object.
    const bool rewritten = replacement && replacement->is_type(Type::Hash);
    hash_view_drop_slot(*cache, index, rewritten ? HashViewDrop::Write : HashViewDrop::Retire);
#else
    (void)object;
    (void)replacement;
#endif
}
