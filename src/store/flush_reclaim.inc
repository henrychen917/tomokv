// Included by flush.cc. One generation of detached words at a time. New
// values never wait for those words. A subsequent range can be installed
// and decided while this owner finishes withdrawing the previous words.
void FlatStore::begin_flush(int ns, bool sync) {
#if TOMO_STRICT_BUILD
    strict_mark_epoch();
#endif
    auto& state = *storesize_state();
    state.flush_sync = sync;
    state.frozen_before_flush = snapshot_active_;
    if (!flush_removes(ns)) return;
    if (copying() && TOMO_COPY_RULE(DropAtFlush)) drop_copy();  // the colors of its slots would not turn with those of the table
    expires_.detach(ns);
    field_expires_.detach(ns);
    if (kSingleDatabase || ns < 0) field_ttl_index_incomplete_ = false;
    refresh_field_ttl_gate();
    if (read_local_enabled_) foreign_read_poison_open();
    uint32_t count = 0;
    for (int t = 0; t < 2; ++t) {
        if (!tab_[t]) continue;
        auto& index = flush_index(t);
        index.detach(ns);
        count += index.remaining;
    }
    TOMO_ASSERT(count && count == (ns < 0 ? size() : owner_database_keys(ns)));
    set_retired_slots(count);
    if constexpr (kSingleDatabase) state.expiry_cursor = 0;
    else storesize_clear(ns, true);
}

void FlatStore::detach_flush(int ns, bool sync) {
    if (flush_busy()) std::abort();
    begin_flush(ns, sync);
}

void FlatStore::preserve_post(uint64_t hash, Slice key, uint64_t& work) {
    // The latest physical suffix occurrence already filed its deadlines.
    // This includes provisional filings during an atomic installation.
    expires_.preserve(hash, key);
    field_expires_.preserve(hash, key);
    refresh_field_ttl_gate();
    // Only probe names from the installed suffix. The first parked slot
    // may be non-null even if the last occurrence deleted the resident.
    for (int t = 0; t < 2; ++t) {
        if (!tab_[t]) continue;
        uint32_t i = slot_start(t, hash);
        for (;; i = (i + 1) & mask_[t]) {
            ++work;
            const auto word = tab_[t][i];
            if (!word) break;
            auto* object = ptr_of(word);
            if (!object || tag_of_word(word) != tag_of(hash) || !object->key().key_eq(key))
                continue;
            const auto ns = object->key_namespace();
            TOMO_ASSERT(slot_hidden(t, i, object));
            if constexpr (!kSingleDatabase)
                if (storesize_state()->index_flushed) flushed_key_gone(object);
            flush_index(t).unlink(i, ns, true);
            flush_index(t).attach(i, ns);
            if constexpr (!kSingleDatabase) storesize_replace(nullptr, object, t, i);
            set_retired_slots(retired_slots() - 1);
            if (!retired_slots() && read_local_enabled_) foreign_read_poison_close();
            return;
        }
    }
}

// Each withdrawn word has its own grace stamp. Never infer that a raw
// pointer is safe to destroy from a failed foreign validation. SYNC waits
// only for this cut's own callbacks and payloads: work of the owners, which
// ends. It does not wait for a value that a reply has on loan. Those bytes
// are immutable, the registry frees them with the last release, and that
// release comes when a client has read its reply or has gone. A client that
// read nothing held FLUSHALL for as long as it liked, and behind the flush
// every later flush and every save, which gave up after ten seconds.
void FlatStore::retire_flush_object(KvObj* object) {
    const bool sync = storesize_state()->flush_sync;
    if (sync) ++storesize_state()->flush_pending;
    const auto bytes = kvobj_charged_size(object);
    auto retire = [&]<bool wait>() {
        auto finish = [](void* owner, void* payload, size_t charge) {
            auto& store = *static_cast<FlatStore*>(owner);
            auto* value = static_cast<KvObj*>(payload);
            auto* fence = wait ? &store.storesize_state()->flush_pending : nullptr;
            store.pending_bytes_ -= charge;
            if (needs_destruction(value)) return store.queue_destroy(value, fence);
            if (store.outstanding_borrows_ && value->is_type(Type::String) && !value->is_int()) {
                const auto at = store.borrow_find(value->str_data());
                if (at != kNoBorrow) {
                    store.borrows_[at].retired = value;
                    store.pending_bytes_ += charge;
                    if (fence) --*fence;
                    return;
                }
            }
            kvobj_free(value);
            if (fence) --*fence;
        };
        pending_bytes_ += bytes;
        if (!read_local_enabled_) return finish(this, object, bytes);
        hash_view_on_retire(object, nullptr);
        read_local_store_state_armed().retire_sink.retire(this, object, bytes, finish);
    };
    if (sync) retire.template operator()<true>();
    else retire.template operator()<false>();
}

// The key of one database at one place in the order of a walk that a flush has detached, by the run
// of slots that starts at its home. Two at one place have an entry each, so either will do.
KvObj* FlatStore::find_detached(uint8_t database, uint32_t position, int& t, uint32_t& slot) const {
    const uint32_t home = static_cast<uint32_t>(scan_position_cursor(position));
    for (t = 0; t < 2; ++t) {
        if (!tab_[t]) continue;
        const auto& index = flush_index(t);
        slot = home & mask_[t];
        for (uint32_t probes = 0; probes <= cap_[t] && tab_[t][slot]; ++probes) {
            // The slot's bit comes before the look at the object, which costs a miss: it excludes
            // the keys of every database that has not this one's old color.
            KvObj* const object = ptr_of(tab_[t][slot]);
            if (object && index.hidden(slot, database) && object->key_namespace() == database &&
                scan_position(hash_key(object->key())) == position)
                return object;
            slot = (slot + 1) & mask_[t];
        }
    }
    return nullptr;
}

// The next detached key that can be withdrawn. Null: none in this line of slots, ask again.
//
// The one database of a single-database image has a map of them. With several databases, the index
// of a flushed database names its keys, and each costs one look at its home. A database that has no
// index is dense, and its keys come up slot by slot: that costs a walk through the table, as every
// command that goes through the keys of such a database does. A capture that predates the flush
// still owns the source table, and it walks that table itself; until it ends the current table
// is searched slot by slot for all.
KvObj* FlatStore::next_detached(int& t, uint32_t& slot) {
    const auto& state = *storesize_state();
    const bool frozen = snapshot_active_ && state.frozen_before_flush;
    t = tab_[1] && flush_index(1).remaining && !frozen ? 1 : 0;
    TOMO_ASSERT(flush_index(t).remaining);
    // Generic, so that each database image compiles its own half only.
    const auto look = [&](auto& index) -> KvObj* {
        if constexpr (kSingleDatabase) {
            slot = index.next_detached();
            return ptr_of(tab_[t][slot]);
        } else if (state.index_flushed && !frozen) {
            const DbIndex& keys = *flushed_index();
            KvObj* const found = find_detached(keys.database, keys.last(), t, slot);
            if (!found) std::abort();
            return found;
        } else {
            // A migration can bring a detached key to a slot behind the search. So the search goes
            // round while any are left; the last round begins when the migration has ended.
            uint32_t& at = index.swept;
            const uint32_t first = t ? rehash_pos_ : 0;
            if (at < first || at >= cap_[t]) at = first;
            const uint32_t end = std::min(at - at % kRehashSlotsPerOp + kRehashSlotsPerOp, cap_[t]);
            if (at % kRehashSlotsPerOp == 0)
                for (uint32_t i = at; i < end; ++i)
                    if (const KvObj* o = ptr_of(tab_[t][i])) __builtin_prefetch(o, 0, 1);
            for (; at < end; ++at) {
                KvObj* const object = ptr_of(tab_[t][at]);
                if (!object || !slot_hidden(t, at, object)) continue;
                slot = at;
                return object;
            }
            return nullptr;
        }
    };
    KvObj* const object = look(flush_index(t));
    if (object && !slot_hidden(t, slot, object)) std::abort();
    return object;
}

bool FlatStore::reclaim_slot() {
    if constexpr (!kSingleDatabase) release_index_leaf();
    // Reserve only preallocated entries. The resident is already charged
    // and an earlier quota reduction cannot veto its physical release.
    const auto available = [&](const KvObj* object) {
        if (!read_local_enabled_) return true;
        auto& sink = read_local_store_state_armed().retire_sink;
        if (!sink.block_cache || !sink.block_cache->preflight)
            return !sink.available || sink.available(sink.context);
        const unsigned slots = 1 + unsigned(object->is_type(Type::Hash));
        return sink.block_cache->preflight(sink.context, slots, 0, false);
    };
    auto& state = *storesize_state();
    if (state.flush_post_count) {
        auto* object = state.flush_post[state.flush_post_count - 1];
        if (!available(object)) return false;
        pending_bytes_ -= kvobj_size(object);
        if (!--state.flush_post_count) {
            pending_bytes_ -= malloc_usable_size(state.flush_post);
            std::free(state.flush_post);
            state.flush_post = nullptr;
        }
        retire_flush_object(object);
        return true;
    }
    int t;
    uint32_t i;
    auto* object = next_detached(t, i);
    if (!object) return true;
    if (!available(object)) return false;
    if constexpr (!kSingleDatabase)
        if (state.index_flushed) flushed_key_gone(object);
    flush_index(t).unlink(i, object->key_namespace(), true);
    if (read_local_enabled_) read_local_slot_store(&tab_[t][i], kTombBit);
    else tab_[t][i] = kTombBit;
    --live_[t];
    ++tombs_[t];
    set_retired_slots(retired_slots() - 1);
    obj_bytes_ -= kvobj_charged_size(object);
    if (__builtin_expect(maxmemory_enabled_, false)) use_left(object);
    if (object->expire_at_ms() >= 0 || object->is_type(Type::Hash)) {
        const auto key = object->key();
        const auto hash = hash_key(key);
        expires_.withdraw(hash, key);
        field_expires_.withdraw(hash, key);
    }
    retire_flush_object(object);
    if (!retired_slots()) {
        if (read_local_enabled_) foreign_read_poison_close();
        maybe_start_shrink();  // the slots of the flushed keys counted until now
    }
    return true;
}
