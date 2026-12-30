// Published monitoring statistics. All producer work runs on the shard owner;
// INFO takes one snapshot per shard and database, without waiting or retrying.
#include "../core/server.h"

namespace tomo {
__attribute__((noipa)) bool /* TOMO_TOOL_BIND storesize_published_route */
storesize_published_route() {
    return true;
}

// One owner-batch call. Keeping the complete body out of hot translation units
// prevents the publication code from consuming their inlining budgets.
void Shard::publish_size() noexcept {
    store_.publish_retained_bytes();
    TOMO_EXBATCH_TWIN(legacy, 1);
    {
        // Single owner: an unchanged statistic needs no producer store into the
        // header sampled by INFO/DBSIZE. Keep the all-owned-shards batch walk:
        // expiry, retries and transaction cleanup can change more than its last shard.
        const auto size = store_.size();
        if (const auto was = published_size_.load(std::memory_order_relaxed); was != size) {
            published_size_.store(size, std::memory_order_relaxed);
            if (size < was) store_.follow_population();
        }
        const auto bytes = store_.object_bytes();
        if (published_dataset_bytes_.load(std::memory_order_relaxed) != bytes)
            published_dataset_bytes_.store(bytes, std::memory_order_relaxed);
        const auto expires = store_.expire_count();
        if (const auto was = published_expires_.load(std::memory_order_relaxed); was != expires) {
            published_expires_.store(expires, std::memory_order_relaxed);
            if (expires < was) store_.follow_population();
        }
        store_.publish_database_counts();
        const auto evicted = owner_load(stats_.evicted);
        if (published_evicted_.load(std::memory_order_relaxed) != evicted)
            published_evicted_.store(evicted, std::memory_order_relaxed);
    }
    store_.lease_published();
    return;
legacy:
    published_size_.store(store_.size(), std::memory_order_relaxed);
    published_dataset_bytes_.store(store_.object_bytes(), std::memory_order_relaxed);
    published_expires_.store(store_.expire_count(), std::memory_order_relaxed);
    store_.publish_database_counts();
    published_evicted_.store(owner_load(stats_.evicted), std::memory_order_relaxed);
}

// State is defined beside the two cold FlatStore clear paths so their resets
// need no new call edge in command or AOF translation units. The valcost counter
// extends this owner-managed sidecar's first line; the publication counters occupy a
// separate trailing cache line in this cold block. The containing FlatStore layout
// stays fixed.
static_assert(offsetof(StoreSizeState, external_inplace) == 8);
static_assert(offsetof(StoreSizeState, word_publish_incr) == 64);
static_assert(alignof(StoreSizeState) == 64);
static_assert(sizeof(StoreSizeState) == 192);

// A row needs 32 + 32 + 95 bits. Publish one atomic selector, with
// nonvolatile rows inline. A volatile row lives in an immutable slot until
// every INFO that acquired it has copied it. No shared_ptr lock, allocation,
// reader retry or dependency on whether the read-local lane is armed.
//
// Each database can name one slot. Each worker can be copying at most one
// more, across ALL databases on this shard. That leaves at least one spare
// even if every other worker stopped in the middle of INFO.
struct KeyspacePublication {
    static constexpr unsigned databases = kSingleDatabase ? 1 : UINT8_MAX + 1;
    static constexpr unsigned capacity = databases + kMaxThreads + 1;
    // Low word = keys. Next bits = slot + 1, or zero for no expiries.
    // The remaining bits count acquisitions of this publication modulo M.
    static constexpr unsigned shift = 32 + std::bit_width(capacity);
    static constexpr uint64_t ticket = uint64_t{1} << shift;
    static constexpr uint32_t mask = UINT64_MAX >> shift;
    static_assert(mask >= kMaxThreads && capacity <= UINT16_MAX);
    static_assert(std::atomic<uint64_t>::is_always_lock_free);

    struct Slot {
        uint64_t low;
        uint32_t high, expires;
        uint32_t issued = 0;                // owner only, cumulative
        std::atomic<uint32_t> returned{0};  // readers, cumulative

        unsigned __int128 sum() const { return (static_cast<unsigned __int128>(high) << 64) | low; }
    };
    Slot slots[capacity];
    uint16_t spare[capacity];
    unsigned available = capacity;

    KeyspacePublication() {
        for (unsigned i = 0; i < capacity; ++i) spare[i] = i;
    }
    static unsigned index(uint64_t word) { return (word & (ticket - 1)) >> 32; }

    // SC orders acquisitions, closure, returns and the reuse check even
    // across counter wrap. Only outstanding copies matter, bounded by the
    // worker count < M. A final return releases all preceding copies via
    // the RMW release sequence. Usually the last retired slot is free.
    unsigned take() noexcept {
        for (unsigned n = available; n; --n) {
            const unsigned i = spare[n - 1];
            auto& slot = slots[i];
            if ((slot.returned.load() & mask) == slot.issued) {
                spare[n - 1] = spare[--available];
                return i;
            }
        }
        std::abort();  // more simultaneous copies than workers
    }

    void publish(std::atomic<uint64_t>& head, const KeyspaceStats& row) noexcept {
        const auto before = head.load(std::memory_order_relaxed);
        const unsigned old = index(before);
        if (static_cast<uint32_t>(before) == row.keys) {
            if (!old && !row.expires) return;
            if (old && slots[old - 1].expires == row.expires &&
                slots[old - 1].sum() == row.deadlines)
                return;
        }
        uint64_t next = row.keys;
        if (row.expires) {
            const unsigned i = take();
            auto& slot = slots[i];
            slot.low = static_cast<uint64_t>(row.deadlines);
            slot.high = row.deadlines >> 64;
            slot.expires = row.expires;
            next |= uint64_t{i + 1} << 32;
        }
        if (!old) {
            head.store(next, std::memory_order_release);
            return;
        }
        const auto closed = head.exchange(next);
        auto& slot = slots[old - 1];
        slot.issued = (slot.issued + (closed >> shift)) & mask;
        spare[available++] = old - 1;
    }

    static uint64_t acquire(std::atomic<uint64_t>& head) noexcept {
        // Select and pin with a single observation, even across FLUSH.
        // Inline rows have no slot to release. Their tickets are discarded
        // by the next publication and cannot carry into the low bits.
        return head.fetch_add(ticket);
    }
    KeyspaceStats copy(uint64_t word) noexcept {
        KeyspaceStats row{static_cast<uint32_t>(word)};
        if (const auto id = index(word)) {
            auto& slot = slots[id - 1];
            row.expires = slot.expires;
            row.deadlines = slot.sum();
            slot.returned.fetch_add(1);
        }
        return row;
    }
};

struct SingleStoreSizeState : StoreReclaimState {
    KeyspacePublication rows;
};
struct StoreSizePublished {
    // DBSIZE and RANDOMKEY only need the existing packed counts.
    std::atomic<uint64_t> counts{0};
    std::atomic<uint64_t> keyspace{0};
};
struct MultiStoreSizeState : StoreReclaimState {
    alignas(64) StoreSizePublished published[256];
    // Producer-only rows are on separate cache lines from observer-read rows.
    alignas(64) std::array<KeyspaceStats, 256> owner{};
    std::array<uint64_t, 4> dirty{};
    alignas(64) KeyspacePublication rows;
    // Keys indexed per database (db_index.h). Owner only. `aside` holds the indexes that are out of
    // use and are taken down leaf by leaf; beside the first databases, for one line per key event.
    // `flushed` holds those of the databases that a flush has detached, until their keys are gone.
    alignas(64) DbIndex* aside = nullptr;
    std::array<DbIndex*, 256> where{};
    DbIndex* flushed = nullptr;

    ~MultiStoreSizeState() {
        for (DbIndex* index : where) delete index;
        while (aside) delete std::exchange(aside, aside->aside);
        while (flushed) delete std::exchange(flushed, flushed->aside);
    }
    // The index of one database, from the first key on or with slots still to see.
    void open(unsigned db, uint32_t seen, uint32_t seen_source) {
        where[db] = new (std::nothrow) DbIndex;
        if (!where[db]) return;
        where[db]->seen[0] = seen;
        where[db]->seen[1] = seen_source;
        index_partial = index_partial || !where[db]->complete();
    }
    void count_partial() {
        index_partial = false;
        for (const DbIndex* index : where) index_partial |= index && !index->complete();
    }
    // The flush of a database takes its index along: it knows where the detached keys are.
    void flush(unsigned db) {
        DbIndex*& index = where[db];
        if (!index->complete() || !index->size()) return set_aside(index);
        index->database = static_cast<uint8_t>(db);
        index->aside = flushed;
        flushed = std::exchange(index, nullptr);
        index_flushed = true;
    }
    // Out of use at once. A large one is taken down by the next keys that come or go and by the
    // reclaim of flushed keys, a leaf each: a SET must not free thousands of them.
    void set_aside(DbIndex*& index) {
        DbIndex* const old = std::exchange(index, nullptr);
        if (!old->release_leaf()) {
            delete old;
            return;
        }
        old->aside = aside;
        aside = old;
    }
    void release_leaf() {
        if (!aside || aside->release_leaf()) return;
        delete std::exchange(aside, aside->aside);
    }
};
using StoreSizeStorage =
    std::conditional_t<kSingleDatabase, SingleStoreSizeState, MultiStoreSizeState>;

void FlatStore::destroy_storesize() { delete static_cast<StoreSizeStorage*>(storesize_state()); }

bool FlatStore::init_storesize() {
    StoreReclaimState* state = new (std::nothrow) StoreSizeStorage;
    std::memcpy(reader_owner_gap_ + 4, &state, sizeof(state));
    return state != nullptr;
}

// DB0's calendar already accounts every deadline change. No per-key
// statistics work, division, clock beat or probe of the resident table.
void FlatStore::publish_keyspace_sample() const noexcept {
    if constexpr (kSingleDatabase) {
        auto& state = *static_cast<SingleStoreSizeState*>(storesize_state());
        state.rows.publish(state.keyspace, {size(), expire_count(), expires_.key_deadline_sum()});
    }
}

// The owner census counts nonempty hash objects with field TTLs. Publish
// only the conservative attention flag here: ordinary monitoring remains a
// counter read, and the existing census remains the exact source when needed.
void FlatStore::publish_field_ttl_attention() const noexcept {
    auto& published = storesize_state()->field_ttl_attention;
    const bool value = field_expire_count() != 0;
    if (published.load(std::memory_order_relaxed) != value)
        published.store(value, std::memory_order_relaxed);
}

bool FlatStore::published_field_ttl_attention() const noexcept {
    return storesize_state()->field_ttl_attention.load(std::memory_order_relaxed);
}

bool storesize_field_census(const Server& server) {
    for (uint32_t sid = 0; sid < server.nshards(); ++sid)
        if (server.shard(sid).store().published_field_ttl_attention()) return true;
    return false;
}

KeyspaceStats FlatStore::published_keyspace(uint8_t physical) const noexcept {
    if constexpr (kSingleDatabase) {
        auto& state = *static_cast<SingleStoreSizeState*>(storesize_state());
        return state.rows.copy(KeyspacePublication::acquire(state.keyspace));
    } else {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        return state.rows.copy(KeyspacePublication::acquire(state.published[physical].keyspace));
    }
}

uint32_t FlatStore::owner_database_keys(uint8_t physical) const {
    if constexpr (kSingleDatabase)
        return physical == 0 ? size() : 0;
    else
        return static_cast<const MultiStoreSizeState*>(storesize_state())->owner[physical].keys;
}

uint64_t FlatStore::published_database_counts(uint8_t physical) const {
    if constexpr (kSingleDatabase)
        return 0;
    else
        return static_cast<const MultiStoreSizeState*>(storesize_state())
            ->published[physical]
            .counts.load(std::memory_order_relaxed);
}

void FlatStore::/* TOMO_TOOL_BIND storesize_replace */ storesize_replace(const KvObj* before,
                                                                         const KvObj* after, int t,
                                                                         uint32_t slot) {
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        // Same database, no deadline on either side. Preserve the debit
        // check below on an inconsistent row and the usual publication edge.
        if (before && after && !before->has_ttl_slot() && !after->has_ttl_slot()) {
            const auto db = before->key_namespace();
            if (after->key_namespace() == db && state.owner[db].keys) {
                state.dirty[db / 64] |= uint64_t{1} << (db % 64);
                return;
            }
        }
        const auto account = [&](const KvObj* object, bool add) {
            const auto db = object->key_namespace();
            auto& row = state.owner[db];
            if (add)
                ++row.keys;
            else {
                TOMO_ASSERT(row.keys);
                --row.keys;
            }
            const int64_t at = object->expire_at_ms();
            if (at >= 0) {
                if (add) {
                    ++row.expires;
                    row.deadlines += static_cast<uint64_t>(at);
                } else {
                    TOMO_ASSERT(row.expires && row.deadlines >= static_cast<uint64_t>(at));
                    --row.expires;
                    row.deadlines -= static_cast<uint64_t>(at);
                }
            }
            state.dirty[db / 64] |= uint64_t{1} << (db % 64);
        };
        if (before && after) {
            account(before, false);
            account(after, true);
            return;
        }
        // A key came or went. The index of its database follows here and in storesize_clear: these
        // are the places that keep the exact counts.
        const KvObj* const object = after ? after : before;
        account(object, after != nullptr);
        const auto db = object->key_namespace();
        const uint32_t keys = state.owner[db].keys;
        if (state.where[db] || state.aside || (after ? keys == 1 : !dense_database(keys)))
            index_key(object, after != nullptr, t, slot);
    }
}

// `object` came into slot `slot` of table `t`, or leaves it; the count of its database says so
// already. The word of a key that leaves can still be in the slot.
[[gnu::noinline]] void FlatStore::index_key(const KvObj* object, bool created, int t,
                                            uint32_t slot) {
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        state.release_leaf();
        const auto db = object->key_namespace();
        DbIndex*& index = state.where[db];
        const uint32_t keys = state.owner[db].keys;
        if (created) {
            if (index && dense_database(keys)) return state.set_aside(index);
            // Nothing came before the first key, so its index has seen everything.
            if (!index && keys == 1) state.open(db, DbIndex::kAll, DbIndex::kAll);
        }
        if (index && slot < index->seen[t]) {
            const uint32_t position = scan_position(hash_key(object->key()));
            if (!(created ? index->add(position) : index->remove(position))) {
                // No memory for an entry, or more keys at one position than a leaf holds: the
                // table serves from now on. A key that leaves always has its entry.
                TOMO_ASSERT(created);
                return state.set_aside(index);
            }
        }
        if (index && !keys) index->seen[0] = index->seen[1] = DbIndex::kAll;
        if (!created && keys && !(index && index->complete()) && !dense_database(keys))
            see_slots(db, kRehashSlotsPerOp, object);
        TOMO_ASSERT(!index || !index->complete() || index->size() == keys);
    }
}

// Go on with the pass that shows an index the slots it has not seen, by at least `slots` of them.
// The current table comes first: of the source of a migration the moves show the rest for nothing.
void FlatStore::see_slots(uint8_t physical, uint64_t slots, const KvObj* leaving) {
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        DbIndex*& index = state.where[physical];
        if (!index) state.open(physical, 0, tab_[1] ? 0 : DbIndex::kAll);
        while (index && !index->complete() && slots) {
            const int t = index->seen[0] == DbIndex::kAll;
            // The migration has emptied the slots before its cursor.
            const uint32_t from = t ? std::max(index->seen[1], rehash_pos_) : index->seen[0];
            const uint32_t end = std::min(from + kRehashSlotsPerOp, cap_[t]);
            for (uint32_t i = from; i < end; ++i)
                if (const KvObj* o = ptr_of(tab_[t][i])) __builtin_prefetch(o, 0, 1);
            for (uint32_t i = from; i < end; ++i) {
                const KvObj* const o = visible_ptr(t, i, tab_[t][i]);
                if (!o || o == leaving || o->key_namespace() != physical) continue;
                if (!index->add(scan_position(hash_key(o->key())))) return state.set_aside(index);
            }
            index->seen[t] = end == cap_[t] ? DbIndex::kAll : end;
            slots -= std::min<uint64_t>(slots, kRehashSlotsPerOp);
        }
        TOMO_ASSERT(!index || !index->complete() || index->size() == state.owner[physical].keys);
        state.count_partial();
    }
}

// A migration moved a key from the slot at its cursor into `slot` of the current table.
void FlatStore::index_moved(uint64_t hash, const KvObj* object, uint32_t slot) {
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        DbIndex*& index = state.where[object->key_namespace()];
        if (!index) return;
        const bool had = rehash_pos_ < index->seen[1], has = slot < index->seen[0];
        if (had == has) return;
        if (!(has ? index->add(scan_position(hash)) : index->remove(scan_position(hash)))) {
            TOMO_ASSERT(has);
            state.set_aside(index);
        }
    }
}

// The current table is to be replaced by one of `cap` slots: by a migration, whose moves show every
// key to the indexes that have not seen it, or by a copy, which shows them slot by slot.
// The databases that are sparse in the new table get their index here.
void FlatStore::index_tables(uint32_t cap, bool by_copy) {
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        for (unsigned db = 0; db < 256; ++db) {
            DbIndex* const index = state.where[db];
            const uint32_t keys = state.owner[db].keys;
            if (!index && keys && !table_fits(keys, cap))
                state.open(db, 0, tab_[1] ? 0 : DbIndex::kAll);
        }
        for (DbIndex* index : state.where)
            if (index && !by_copy) index->seen[1] = std::exchange(index->seen[0], DbIndex::kAll);
        state.count_partial();
    }
}

// A copy has passed these slots of the current table.
void FlatStore::index_copied(uint32_t from, uint32_t end) {
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        for (uint32_t i = from; i < end; ++i) {
            const KvObj* const o = visible_ptr(0, i, tab_[0][i]);
            if (!o) continue;
            DbIndex*& index = state.where[o->key_namespace()];
            if (index && index->seen[0] >= from && i >= index->seen[0] &&
                !index->add(scan_position(hash_key(o->key()))))
                state.set_aside(index);
        }
        for (DbIndex* index : state.where)
            if (index && index->seen[0] >= from && index->seen[0] < end) index->seen[0] = end;
    }
}
// The copy takes the place of the table. An index that began behind the copy's start has not seen all of
// it; a walk through the table, or the next key that leaves, begins it again.
void FlatStore::index_copy_done() {
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        for (DbIndex*& index : state.where) {
            if (!index) continue;
            if (index->seen[0] < cap_[0])
                state.set_aside(index);
            else
                index->seen[0] = DbIndex::kAll;
        }
        state.count_partial();
    }
}

void FlatStore::index_source_gone() {
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        for (unsigned db = 0; db < 256; ++db) {
            DbIndex* const index = state.where[db];
            if (!index) continue;
            index->seen[1] = DbIndex::kAll;
            TOMO_ASSERT(!index->complete() || index->size() == state.owner[db].keys);
        }
        state.count_partial();
    }
}

size_t FlatStore::database_index_bytes() const {
    size_t total = 0;
    if constexpr (!kSingleDatabase) {
        const auto& state = *static_cast<const MultiStoreSizeState*>(storesize_state());
        for (const DbIndex* index : state.where) total += index ? index->bytes() : 0;
        for (const DbIndex* list : {state.aside, state.flushed})
            for (const DbIndex* index = list; index; index = index->aside) total += index->bytes();
    }
    return total;
}

void FlatStore::release_index_leaf() {
    if constexpr (!kSingleDatabase)
        static_cast<MultiStoreSizeState*>(storesize_state())->release_leaf();
}

const DbIndex* FlatStore::flushed_index() const {
    if constexpr (kSingleDatabase)
        return nullptr;
    else
        return static_cast<const MultiStoreSizeState*>(storesize_state())->flushed;
}

// A detached key is withdrawn, or turns out to have come after the cut (preserve_post).
void FlatStore::flushed_key_gone(const KvObj* object) {
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        DbIndex** at = &state.flushed;
        while (*at && (*at)->database != object->key_namespace()) at = &(*at)->aside;
        DbIndex* const index = *at;
        if (!index) return;  // a dense database
        const bool known = index->remove(scan_position(hash_key(object->key())));
        TOMO_ASSERT(known);
        if (index->size()) return;
        *at = index->aside;
        delete index;
        state.index_flushed = state.flushed != nullptr;
    }
}

DbIndex* FlatStore::database_index(uint8_t physical) const {
    if constexpr (kSingleDatabase)
        return nullptr;
    else
        return static_cast<const MultiStoreSizeState*>(storesize_state())->where[physical];
}

void FlatStore::/* TOMO_TOOL_BIND storesize_deadline */ storesize_deadline(const KvObj* object,
                                                                           int64_t deadline) {
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        const auto db = object->key_namespace();
        auto& row = state.owner[db];
        const int64_t old = object->expire_at_ms();
        if (old >= 0) {
            TOMO_ASSERT(row.expires && row.deadlines >= static_cast<uint64_t>(old));
            --row.expires;
            row.deadlines -= static_cast<uint64_t>(old);
        }
        if (deadline >= 0) {
            ++row.expires;
            row.deadlines += static_cast<uint64_t>(deadline);
        }
        state.dirty[db / 64] |= uint64_t{1} << (db % 64);
    }
}

// `detached`: the keys stay in their slots for the reclaim. Else they are all gone, also those of
// a flush that was still being reclaimed.
void FlatStore::storesize_clear(int physical, bool detached) {
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        while (!detached && state.flushed) {
            DbIndex* index = std::exchange(state.flushed, state.flushed->aside);
            state.set_aside(index);
        }
        state.index_flushed = state.flushed != nullptr;
        const unsigned end = physical < 0 ? 256 : unsigned(physical + 1);
        for (unsigned db = physical < 0 ? 0 : unsigned(physical); db < end; ++db) {
            if (state.where[db]) detached ? state.flush(db) : state.set_aside(state.where[db]);
            auto& row = state.owner[db];
            if (!row.keys && !row.expires) continue;
            row = {};
            state.dirty[db / 64] |= uint64_t{1} << (db % 64);
        }
    }
}

void FlatStore::publish_database_counts() const noexcept {
    publish_field_ttl_attention();
    auto& bytes = storesize_state()->expiry_bytes;
    const auto current = calendar_bytes();
    if (current != bytes.load(std::memory_order_relaxed))
        bytes.store(current, std::memory_order_relaxed);
    if constexpr (kSingleDatabase) publish_keyspace_sample();
    if constexpr (!kSingleDatabase) {
        auto& state = *static_cast<MultiStoreSizeState*>(storesize_state());
        for (unsigned word = 0; word < 4; ++word) {
            uint64_t bits = state.dirty[word];
            state.dirty[word] = 0;
            while (bits) {
                const unsigned db = 64 * word + __builtin_ctzll(bits);
                bits &= bits - 1;
                const auto& row = state.owner[db];
                const uint64_t packed = row.keys | (uint64_t{row.expires} << 32);
                auto& pub = state.published[db];
                state.rows.publish(pub.keyspace, row);
                if (pub.counts.load(std::memory_order_relaxed) != packed)
                    pub.counts.store(packed, std::memory_order_relaxed);
            }
        }
    }
}

}  // namespace tomo
