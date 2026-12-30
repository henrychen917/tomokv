// FlatStore's private storage, snapshot, read-local and reclamation helpers. Included by
// flatstore.h immediately after FlatStore, inside namespace tomo, in each using translation unit.
// Owner mutations release-publish armed slot/topology changes; foreign capture acquires and
// validates topology under a caller-provided QSBR lifetime. Retired allocations reach the
// owner's sink before reuse, while wire borrows can extend object lifetime beyond QSBR.
// Snapshot emission resumes at saved offsets under byte/chunk back-pressure. Capacity and
// retirement failures follow the declarations' contracts; helpers do not transfer shard ownership.
#pragma once

void FlatStore::note_deadline(const KvObj* value, int64_t deadline) const {
    const Slice key = value->key();
    if (!const_cast<FlatStore*>(this)->atomic_own_private(hash_key(key), key, LiveUntil::writer()))
        LiveUntil::note(deadline);
}

KvObj* FlatStore::expire_found(int t, uint64_t h, Slice key, int64_t at) {
#if TOMO_STRICT_BUILD
    strict_expired(cached_now_ms_);
    if (strict_expiry_pinned(h)) return nullptr;
#endif
    if (expiry_held(at)) return nullptr;
    if (snapshot_active_ && t == 1) return nullptr;
    key_left = true;
    if (client_pause_expiry_held()) return nullptr;
    // Logical expiry never needs reclamation. With a full armed ring, leave the object and
    // its deadline index resident for owner maintenance. Only the eventual physical delete
    // emits expiry/AOF/accounting effects; repeated reads cannot enqueue or wait for grace.
    if (read_local_enabled_ && !read_retirement_available(find_in(t, h, key))) return nullptr;
    // From here the delete is certain. Report it while the key, which may be the object's, exists.
    if (notify_binding_) notify_flat_store_reap(notify_binding_, key);
    (void)aof_.record_delete(key);
    erase_in(t, h, key);
    if (expired_counter_) owner_increment(*expired_counter_);
    return nullptr;
}

inline bool FlatStore::insert_into(int t, uint64_t h, KvObj* o, bool fresh) {
    // Fresh volatile values were registered by insert() before any old-table erase.
    if (__builtin_expect(read_local_enabled_, false)) return insert_into_read_local(t, h, o, fresh);
    const uint16_t tag = tag_of(h);
    const Slice key = o->key();
    uint32_t i = slot_start(t, h);
    int32_t first_tomb = -1;
    for (uint32_t probes = 0; probes <= cap_[t]; probes++) {
        const uint64_t w = tab_[t][i];
        if (w == 0) {
            if (first_tomb >= 0) {
                tab_[t][first_tomb] = make_word(tag, o);
                tombs_[t]--;
            } else {
                tab_[t][i] = make_word(tag, o);
            }
            const uint32_t slot = first_tomb >= 0 ? uint32_t(first_tomb) : i;
            flush_index(t).attach(slot, o->key_namespace());
            live_[t]++;
            if (fresh) {
                if constexpr (!kSingleDatabase) storesize_replace(nullptr, o, t, slot);
                obj_bytes_ += kvobj_charge(o);
            } else if constexpr (!kSingleDatabase) {
                if (storesize_state()->index_partial) index_moved(h, o, slot);
            }
            return true;
        }
        KvObj* cur = ptr_of(w);
        if (!cur) {
            if (first_tomb < 0) first_tomb = static_cast<int32_t>(i);
        }
        // Use key_mem_eq here to keep the byte comparison out of this register-heavy probe loop.
        // A full comparison follows a 15-bit tag match (replacement or collision); it compares
        // the same key bytes as key_eq. read_local_capture_in uses the same call-based policy.
        else if (tag_of_word(w) == tag && !slot_hidden(t, i, cur) && cur->key().key_mem_eq(key)) {
            if (fresh) displaced_expiries(h, cur, o);
            if (fresh && deadline_elapsed(h, cur, cached_now_ms_) && expired_counter_)
                owner_increment(*expired_counter_);
            if (fresh) {
                if constexpr (!kSingleDatabase) storesize_replace(cur, o);
                if (__builtin_expect(slots_watched_, false)) slot_changed(h, cur, o);
            }
            retire_obj(cur, o);  // replace in place; live_ unchanged
            tab_[t][i] = make_word(tag, o);
            if (fresh) obj_bytes_ += kvobj_charge(o);
            return true;
        }
        i = (i + 1) & mask_[t];
    }
    return false;  // unreachable while the load factor holds
}

inline void FlatStore::notify_emit(FlatNotifySink* sink, uint32_t cls, NotifyEventId event,
                                   Slice key) {
    if (sink && sink->enabled && sink->enabled(sink->context, cls) && sink->emit)
        sink->emit(sink->context, cls, event, key);
}

inline bool FlatStore::erase_in(int t, uint64_t h, Slice key, bool* was_expired,
                                const KvObj* replacement) {
    if (!replacement) key_left = true;
#if TOMO_STRICT_BUILD
    // Every physical erase, including reaps outside owner tasks.
    StrictMemberMark strict_mark(*this, h);
#endif
    if (__builtin_expect(read_local_enabled_, false))
        return erase_in_read_local(t, h, key, was_expired, replacement);
    if (!tab_[t]) return false;
    const uint16_t tag = tag_of(h);
    uint32_t i = slot_start(t, h);
    for (uint32_t probes = 0; probes <= cap_[t]; probes++) {
        const uint64_t w = tab_[t][i];
        if (w == 0) return false;
        KvObj* o = ptr_of(w);
        if (o && tag_of_word(w) == tag && !slot_hidden(t, i, o) && o->key().key_eq(key)) {
            flush_index(t).unlink(i, o->key_namespace());
            if (was_expired) {
                *was_expired = deadline_elapsed(h, o, cached_now_ms_);
            }
            if constexpr (!kSingleDatabase) storesize_replace(o, nullptr, t, i);
            if (__builtin_expect(slots_watched_, false)) slot_changed(h, o, nullptr);
            displaced_expiries(h, o, replacement);
            if (replacement)
                retire_obj(o, replacement);
            else
                retire_obj(o);
            tab_[t][i] = kTombBit;  // DEAD: non-zero, ptr == 0
            live_[t]--;
            tombs_[t]++;
            return true;
        }
        i = (i + 1) & mask_[t];
    }
    return false;
}

inline FlatStore::TtlResult FlatStore::rewrite_expire(uint64_t h, KvObj* old,
                                                      int64_t expire_at_ms) {
    if (__builtin_expect(read_local_enabled_, false))
        return rewrite_expire_read_local(h, old, expire_at_ms);
    // Register before building the replacement. A later failure withdraws it, so no stale
    // entry outlives the command.
    const bool registers = register_new_deadline(h, old, expire_at_ms);
    if (registers && !track_deadline(h, old->key(), expire_at_ms)) return TtlResult::Oom;
    KvObj* replacement = kvobj_reheader(old, expire_at_ms);
    if (old->is_type(Type::String) && !old->is_int()) record_string_build(replacement);
    if (!replacement) {
        if (registers) untrack_expire(h, old->key());
        return TtlResult::Oom;
    }
    if (maxmemory_enabled_) replacement->set_eviction_meta(eviction_score(old));

    const bool moves_collection =
        static_cast<Type>(old->type) != Type::String && static_cast<Enc>(old->enc) == Enc::Extern;
    if (moves_collection) {
        old->flags &= static_cast<uint8_t>(~KvObjFlags::OwnsExtern);
        replacement->flags |= KvObjFlags::OwnsExtern;
    }
    const InsertResult inserted = insert(h, replacement);
    if (inserted != InsertResult::Inserted) {
        if (moves_collection) {
            old->flags |= KvObjFlags::OwnsExtern;
            replacement->flags &= static_cast<uint8_t>(~KvObjFlags::OwnsExtern);
        }
        kvobj_free(replacement);
        if (registers) untrack_expire(h, old->key());
        return inserted == InsertResult::MaxmemoryOom ? TtlResult::MaxmemoryOom : TtlResult::Oom;
    }
    return TtlResult::Updated;
}

inline FlatStore::OverwriteResult FlatStore::try_overwrite_read_local(uint64_t, Slice, Slice) {
    // Published values stay immutable for the whole grace period.
    return OverwriteResult::NotPossible;
}

inline bool FlatStore::snapshot_mark_read_local(int32_t shard_id, int64_t cut_ms) {
    if (!snapshot_prepared_ || snapshot_active_ || rehashing()) return false;
    install_flush_index(flush_index(2), snapshot_new_cap_);
    tab_[1] = tab_[0];
    cap_[1] = cap_[0];
    mask_[1] = mask_[0];
    live_[1] = live_[0];
    tombs_[1] = tombs_[0];
    tab_[0] = snapshot_new_tab_;
    cap_[0] = snapshot_new_cap_;
    mask_[0] = snapshot_new_cap_ - 1;
    live_[0] = tombs_[0] = 0;
    snapshot_new_tab_ = nullptr;
    snapshot_new_cap_ = 0;
    snapshot_prepared_ = false;
    rehash_pos_ = 0;
    snapshot_active_ = true;
    snapshot_shard_id_ = shard_id;
    snapshot_cut_ms_ = cut_ms;
    snapshot_pos_ = 0;
    snapshot_sequence_ = 0;
    snapshot_failed_ = false;
    snapshot_finished_ = false;
    read_local_publish_topology();
    snapshot_build_ = make_snapshot_chunk(SnapshotFrameBegin);
    snapshot_ready_.clear();
    snapshot_record_ = {};
    return snapshot_build_ != nullptr;
}

inline FlatStore::SnapshotWriteResult FlatStore::snapshot_prepare_write_read_local(uint64_t h,
                                                                                   Slice key) {
    if (!snapshot_active_) return SnapshotWriteResult::Ready;
    if (snapshot_failed_) return SnapshotWriteResult::Error;
    if (find_in(0, h, key)) return capture_room();
    uint32_t slot = 0;
    KvObj* object = find_slot_in(1, h, key, slot);
    if (!object || slot < snapshot_pos_ || (tab_[1][slot] & kTombBit)) return capture_room();
    if (deadline_elapsed(h, object, snapshot_cut_ms_)) {
        read_local_slot_store(&tab_[1][slot], tab_[1][slot] | kTombBit);
        return capture_room();
    }
    const auto taken = snapshot_preimage(object, slot);
    return taken == SnapshotWriteResult::Ready ? capture_room() : taken;
}

inline uint32_t FlatStore::snapshot_progress_read_local(uint32_t byte_budget,
                                                        uint32_t slot_budget) {
    if (!snapshot_active_ || snapshot_failed_ || snapshot_paused()) return 0;
    uint32_t work = 0;
    while (byte_budget && !snapshot_paused() && !snapshot_failed_) {
        if (snapshot_record_.active) {
            const uint32_t before = byte_budget;
            snapshot_progress_record_read_local(byte_budget);
            work += before - byte_budget;
            if (snapshot_record_.active || !snapshot_ready_.empty()) break;
            continue;
        }
        if (snapshot_pos_ >= cap_[1]) {
            snapshot_finish_stream();
            break;
        }
        if (!slot_budget) break;
        const uint32_t slot = snapshot_pos_;
        const uint64_t word = tab_[1][slot];
        KvObj* object = snapshot_ptr(slot, word);
        slot_budget--;
        work++;
        if (!object) {
            snapshot_pos_++;
            continue;
        }
        if (word & kTombBit) {
            read_local_slot_store(&tab_[1][slot], word & ~kTombBit);
            snapshot_pos_++;
            continue;
        }
        if (deadline_elapsed(hash_key(object->key()), object, snapshot_cut_ms_)) {
            snapshot_pos_++;
            continue;
        }
        if (!snapshot_start_record(object, slot, false)) break;
    }
    return work;
}

// Owner-side armed serializer continuation; keep the record's borrowed object stable.
// A ready chunk or exhausted budget pauses at saved offsets. Invalid state, hook failure or
// allocation failure sets snapshot_failed_. Completion release-stores the pre-image mark or
// advances the owner cursor, without taking ownership of the serialized object.
inline void FlatStore::snapshot_progress_record_read_local(uint32_t& budget) {
    SnapshotRecordState& state = snapshot_record_;
    const KvObj* object = state.value.object;
    if (!state.active || !object) {
        snapshot_failed_ = true;
        return;
    }

    if (state.header_offset < kSnapshotRecordHeader) {
        const uint32_t emitted_bytes =
            snapshot_emit(state.header + state.header_offset,
                          kSnapshotRecordHeader - state.header_offset, budget);
        state.header_offset += emitted_bytes;
        if (state.header_offset != kSnapshotRecordHeader || snapshot_paused()) return;
    }
    if (state.key_offset < object->klen()) {
        const uint32_t emitted_bytes =
            snapshot_emit(reinterpret_cast<const uint8_t*>(object->key_ptr()) + state.key_offset,
                          object->klen() - state.key_offset, budget);
        state.key_offset += emitted_bytes;
        if (state.key_offset != object->klen() || snapshot_paused()) return;
    }
    while (state.value.offset < state.value.total && budget && !snapshot_paused()) {
        if (!snapshot_build_) snapshot_build_ = make_snapshot_chunk(0);
        if (!snapshot_build_) return;
        const size_t room = kSnapshotChunkBytes - snapshot_build_->bytes.size();
        const size_t capacity = std::min<size_t>(room, budget);
        const size_t old_size = snapshot_build_->bytes.size();
        try {
            snapshot_build_->bytes.resize(old_size + capacity);
        } catch (const std::bad_alloc&) {
            snapshot_failed_ = true;
            return;
        }
        size_t written = 0;
        const SnapshotHookStatus status = state.hooks.read_save(
            state.value, snapshot_build_->bytes.data() + old_size, capacity, written);
        if (status != SnapshotHookStatus::Ok || written > capacity ||
            (written == 0 && state.value.offset < state.value.total)) {
            snapshot_build_->bytes.resize(old_size);
            snapshot_failed_ = true;
            return;
        }
        snapshot_build_->bytes.resize(old_size + written);
        budget -= static_cast<uint32_t>(written);
        if (snapshot_build_->bytes.size() == kSnapshotChunkBytes) snapshot_seal(0);
    }
    if (state.value.offset != state.value.total || snapshot_paused()) return;

    const bool preimage = state.preimage;
    const uint32_t slot = state.slot;
    snapshot_record_ = {};
    if (preimage) {
        read_local_slot_store(&tab_[1][slot], tab_[1][slot] | kTombBit);
    } else {
        snapshot_pos_++;
    }
}

inline FlatStore::TtlResult FlatStore::set_expire_read_local(uint64_t h, Slice key,
                                                             int64_t expire_at_ms) {
    KvObj* old = find(h, key);
    if (!old) return TtlResult::Missing;
    return rewrite_expire_read_local(h, old, expire_at_ms);
}

inline FlatStore::TtlResult FlatStore::set_expire_notify_read_local(uint64_t h, Slice key,
                                                                    int64_t expire_at_ms,
                                                                    FlatNotifySink* sink) {
    KvObj* old = find_notify(h, key, sink);
    if (!old) return TtlResult::Missing;
    return rewrite_expire_read_local(h, old, expire_at_ms);
}

inline FlatStore::InsertResult FlatStore::insert_read_local(uint64_t h, KvObj* o,
                                                            bool moves_collection) {
    // Keep the slot found for admission. If admission needs no work, neither
    // expiry nor eviction can run below and the sole writer still owns
    // this exact slot and the credit it just checked. A foreign reader can
    // enter at any point, so even this case publishes a private replacement.
#if TOMO_STRICT_BUILD
    strict_mark_lookup(h);
#endif
    uint32_t slot = 0;
    const auto key = o->key();
    auto* prior = find_slot_in(0, h, key, slot);
    if (!prior && rehashing()) prior = find_in(1, h, key);
    if (prior) {
        if (!maxmemory_enabled_ && !moves_collection && !snapshot_active_ &&
            insert_room_at_rest() && !prior->has_ttl_slot() && !o->has_ttl_slot() &&
            ((prior->is_type(Type::String) && o->is_type(Type::String)) ||
             // Embedded hashes cannot own a field calendar. A first
             // HEXPIRE externalizes the hash before filing its deadline.
             (prior->is_type(Type::Hash) && o->is_type(Type::Hash) &&
              prior->encoding() == Enc::Compact && o->encoding() == Enc::Compact &&
              !field_expire_count() && !field_expires_.size()))) {
            // A point exchange has already matched the full key identity.
            // Equal string layouts therefore have the same resident charge.
            // Compute it once for preflight, retirement and installation.
#ifndef TOMO_RLWRITE_RECLAIM_READS
            const auto enc = prior->encoding();
            const auto& sink = read_local_store_state_armed().retire_sink;
            const bool equal_string =
                prior->is_type(Type::String) && o->is_type(Type::String) && enc == o->encoding() &&
                (enc == Enc::Int || enc == Enc::Raw ||
                 (enc == Enc::Extern && (prior->flags & KvObjFlags::OwnsExtern))) &&
                kvobj_string_length(prior) == kvobj_string_length(o) && sink.available &&
                sink.block_cache && sink.block_cache->preflight;
            size_t capacity = 0, external = 0;
            if (equal_string) {
                capacity =
                    good_size(kvobj_alloc_size(key.identity(), kvobj_string_length(o), false, enc));
                external = enc == Enc::Extern ? good_size(o->vlen) : 0;
                if (!sink.block_cache->preflight(sink.context, 1, capacity + external, false))
                    return InsertResult::Failed;
            } else
#endif
                if (!read_retirement_available(prior))
                return InsertResult::Failed;
#if TOMO_STRICT_BUILD
            strict_mark_lookup(h);  // same mark as prepare_insert's second lookup
#endif
            if constexpr (!kSingleDatabase) storesize_replace(prior, o);
            read_local_slot_store(&tab_[0][slot], make_word(tag_of(h), o));
#ifndef TOMO_RLWRITE_RECLAIM_READS
            if (equal_string) {
                obj_bytes_ -= capacity + external;
                retire_string_read_local(prior, capacity, external);
                obj_bytes_ += capacity + external;
                return InsertResult::Inserted;
            }
#endif
            retire_obj_read_local(prior, o);
            obj_bytes_ += kvobj_charge(o);
            return InsertResult::Inserted;
        }
        if (!read_retirement_available(prior, moves_collection)) return InsertResult::Failed;
    }
    if (!maybe_start_grow() && !atomic_find_physical(h, o->key())) return InsertResult::Failed;
    if (const auto ready = prepare_insert(h, o, moves_collection); ready != InsertResult::Inserted)
        return ready;
    const bool moves_from_old = rehashing() && find_in(1, h, o->key()) != nullptr;
    // This replacement withdraws its old slot first. Cover the temporary
    // absence with the same per-key publication as a scoped command.
    ForeignReadKeyGuard table_move(*this, h, moves_from_old);
    if (rehashing()) {
        bool expired = false;
        if (erase_in_read_local(1, h, o->key(), &expired, o) && expired && expired_counter_)
            owner_increment(*expired_counter_);
        if (!insert_into_read_local(0, h, o, true)) return InsertResult::Failed;
        copy_new(h, o);
        return InsertResult::Inserted;
    }
    return insert_into_read_local(0, h, o, true) ? InsertResult::Inserted : InsertResult::Failed;
}

inline bool FlatStore::erase_read_local(uint64_t h, Slice key) {
    if (rehashing() && !snapshot_active_) rehash_step();
    bool expired = false;
    if (erase_in_read_local(0, h, key, &expired)) {
        maybe_start_shrink();
        if (expired && expired_counter_) owner_increment(*expired_counter_);
        return !expired;
    }
    if (rehashing() && erase_in_read_local(1, h, key, &expired)) {
        maybe_start_shrink();
        if (expired && expired_counter_) owner_increment(*expired_counter_);
        return !expired;
    }
    return false;
}

inline void FlatStore::clear_read_local() {
    auto& state = read_local_store_state_armed();
    // An active pair already owns its source retirement. A prepared cut needs
    // its reservation at mark. In either case admit table 0 separately, or
    // keep its allocation and zero the slots if the replacement cannot fit.
    std::unique_ptr<ResizeRetirement> current;
    if (!rehashing() && !snapshot_prepared_) current = std::move(state.resize_retirement);
    FlushIndex next;
    uint64_t* fresh = slot_promises() ? nullptr : allocate_table(clear_capacity(), next);
    if (fresh && !prepare_resize_retirement(current)) {
        std::free(fresh);
        fresh = nullptr;
    }
    uint64_t* old_current = tab_[0];
    uint64_t* source = tab_[1];
    // A clear rewrites every answer without naming a key. Poison the per-key filter for its
    // duration so a multi-key local read straddling it sees every cell epoch move; the poison
    // opens before unlinking the descriptor and closes after republishing.
    ForeignReadPoisonGuard broad_change(*this);
    state.lookup.store(0, std::memory_order_release);
    hash_view_clear_all();
    expires_.clear();
    for (int t = 0; t < 2; t++) {
        if (!tab_[t]) continue;
        for (uint32_t i = 0; i < cap_[t]; i++) {
            if (KvObj* object = ptr_of(tab_[t][i])) {
                read_local_slot_store(&tab_[t][i], kTombBit);
                retire_obj_read_local(object);
            }
        }
        if (t == 0 && !fresh) {
            for (uint32_t i = 0; i < cap_[0]; i++) read_local_slot_store(&tab_[0][i], 0);
            live_[0] = tombs_[0] = 0;
            continue;
        }
        flush_index(t) = {};
        tab_[t] = nullptr;
        cap_[t] = uint32_t{0};
        mask_[t] = uint32_t{0};
        live_[t] = tombs_[t] = 0;
    }
    field_expires_.clear();
    field_ttl_gate_ = 0;
    field_ttl_index_incomplete_ = false;
    rehash_pos_ = 0;
    clear_uses();
    // The keyspace this cache was serving has gone. Nothing is about to ask for those blocks,
    // and the per-put ceiling would refuse new ones anyway (obj_bytes_ is now 0), so hand them
    // straight back rather than holding them until the next write pressure.
    read_local_cache_release_all();
    if (fresh) {
        flush_index(0) = std::move(next);
        install_empty_table_read_local(0, fresh, clear_capacity());
    } else
        read_local_publish_topology();
    if (source) read_local_retire_resize(source, std::move(state.resize_retirement));
    if (fresh) read_local_retire_resize(old_current, std::move(current));
}

inline void FlatStore::clear_during_snapshot_read_local() {
    ForeignReadPoisonGuard broad_change(*this);
    hash_view_clear_all();
    expires_.clear();
    for (int t = 0; t < 2; t++) {
        if (!tab_[t]) continue;
        for (uint32_t i = 0; i < cap_[t]; i++) {
            if (KvObj* object = ptr_of(tab_[t][i])) {
                read_local_slot_store(&tab_[t][i], kTombBit);
                retire_obj_read_local(object);
                live_[t]--;
                tombs_[t]++;
            }
        }
    }
    field_expires_.clear();
    field_ttl_gate_ = 0;
    field_ttl_index_incomplete_ = false;
    clear_uses();
    read_local_advance_generation();
}

inline void FlatStore::name_uses(int t, uint32_t from, uint32_t to) {
    auto& uses = storesize_state()->uses;
    const uint64_t* const words = tab_[t];
    for (uint32_t i = from; i < to; ++i)
        if (const KvObj* o = ptr_of(words[i])) __builtin_prefetch(o, 0, 1);
    for (uint32_t i = from; i < to; ++i)
        if (KvObj* o = ptr_of(words[i])) {
            const uint8_t carried = o->eviction_meta(), name = uses.visited(carried);
            if (name != carried) write_score(o, name);
        }
}

// The next slots of the walk over the keys for the names of the steps (use_steps.h). What it goes
// through was settled when it began: a key that has come into a table since carries a name of the present,
// and one that moves gets its own on the way (name_moving).
inline void FlatStore::walk_uses() {
    auto& state = *storesize_state();
    auto& walk = state.use_walk;
    if (!state.uses.walking()) {
        state.uses.begin_walk(cached_now_ms_, use_choice());
        begin_use_walk();
    }
    walk.stepped = true;
    while (walk.at < walk.all()) {
        const bool second = walk.at >= walk.slots[0];
        const uint64_t first = second ? walk.slots[0] : 0;
        const int t = walk.table[second] == tab_[0] ? 0 : walk.table[second] == tab_[1] ? 1 : -1;
        const uint64_t from = walk.at - first;
        if (t < 0 || from >= cap_[t]) {
            walk.at = first + walk.slots[second];
            continue;
        }
        const uint64_t to = std::min<uint64_t>(from + kSampleProbeAttempts, cap_[t]);
        name_uses(t, uint32_t(from), uint32_t(to));
        walk.at = first + to;
        return;
    }
    state.uses.end_walk(cached_now_ms_, use_choice());
    publish_uses();
    // Now there are names for what RESTORE has said meanwhile, if the key was not used since.
    for (const auto& [hash, instant] : std::exchange(state.scores_given, {}))
        for_each_of_hash(hash, [&](KvObj* o) {
            if (o->eviction_meta() == UseSteps::kUnrecorded) date_back(o, cached_now_ms_ - instant);
        });
}

inline void FlatStore::note_walk_time(uint64_t ns) {
    auto& state = *storesize_state();
    auto& walk = state.use_walk;
    walk.ns += ns;
    if (walk.at)
        state.uses.walk_takes(double(walk.ns) / 1e6 * double(walk.all()) / double(walk.at));
}

template <bool ProtectKey, class Protected>
inline KvObj* FlatStore::choose_victim(Protected protected_key, const SlotPromise* pass) {
#if TOMO_STRICT_BUILD
    if (strict_expiry_pinned_shard()) return nullptr;
#endif
    const bool vol = maxmemory_policy_is_volatile(maxmemory_policy_);
    if (!has_evictable()) return nullptr;
    // Then no key can go, whichever is looked at.
    if (!read_retirement_available()) return nullptr;
    KvObj* best = nullptr;
    KvObj* last_resort = nullptr;
    KvObj* seen[64];
    uint32_t seen_count = 0;
    uint64_t best_score = 0, examined = 0;
    // This predicate covers both the sample and the deterministic tour.
    // A promise protects the as yet unlinked prefix. EXEC claims, version
    // records and script intents can outlive the admitting owner pass.
    auto eligible = [&](KvObj* candidate) {
        if (!candidate || (vol && candidate->expire_at_ms() < 0)) return false;
        const Slice key = candidate->key();
        if constexpr (ProtectKey) {
            if constexpr (std::is_same_v<Protected, Slice>) {
                if (key.key_eq(protected_key)) return false;
            } else if (protected_key(key))
                return false;
        }
        const auto hash = hash_key(key);
#if TOMO_STRICT_BUILD
        if (strict_expiry_pinned(hash) || atomic_read_kept(hash)) return false;
#endif
        // The keys of a read-only EXEC are shielded by name. A key that it merely shares a counter
        // with (atomic_read_kept) may go.
        if ((pass && pass->protects(hash, key)) || atomic_key_reserved(hash, key) ||
            victim_shielded(hash) || !capture_done_with(hash, key) ||
            expires_.reserved(hash, key) || field_expires_.reserved(hash, key) ||
            !read_retirement_available(candidate))
            return false;
        if (lapsed_but_held(candidate)) {
            last_resort = candidate;
            return false;
        }
        return true;
    };
    for (uint32_t i = 0; i < maxmemory_samples_; ++i) {
        KvObj* candidate =
            vol ? random_volatile_candidate(examined) : random_allkeys_candidate(examined);
        if (!eligible(candidate)) continue;
        bool duplicate = false;
        for (uint32_t j = 0; j < seen_count; j++)
            if (seen[j] == candidate) {
                duplicate = true;
                break;
            }
        if (duplicate) continue;
        seen[seen_count++] = candidate;

        uint64_t score = 0;
        switch (maxmemory_policy_) {
            case MaxmemoryPolicy::AllKeysRandom:
            case MaxmemoryPolicy::VolatileRandom:
                score = next_random();
                break;
            case MaxmemoryPolicy::AllKeysLru:
            case MaxmemoryPolicy::VolatileLru: {
                // The older its step, the better. Within a step the draw decides.
                const uint64_t order = storesize_state()->uses.order(eviction_score(candidate));
                score = (((uint64_t{1} << 40) - order) << 20) | (next_random() >> 44);
                break;
            }
            case MaxmemoryPolicy::AllKeysLfu:
            case MaxmemoryPolicy::VolatileLfu: {
                uint8_t count = eviction_score(candidate);
                if (count) {
                    --count;
                    write_score(candidate, count);
                }
                score = (static_cast<uint64_t>(31 - count) << 56) |
                        (next_random() & ((1ULL << 56) - 1));
                break;
            }
            case MaxmemoryPolicy::VolatileTtl:
                score = std::numeric_limits<uint64_t>::max() -
                        static_cast<uint64_t>(deadline(0, candidate));
                break;
            case MaxmemoryPolicy::NoEviction:
                return nullptr;
        }
        if (!best || score > best_score) {
            best = candidate;
            best_score = score;
        }
    }
    // A missed sample proves nothing. Admission needs a complete answer,
    // periodic service resumes its bounded tour at the next owner visit.
    // The tour visits the keys that the policy draws from, so that no other key is in its way: for
    // a volatile policy the calendar's, and while a capture has freed few of them, the slots it
    // has freed, if they are fewer. What is left in the way are the keys that commands in flight
    // hold. Neither walk is longer than its population needs (follow_population).
    const bool by_deadline = vol && !(snapshot_active_ && victim_span() < expires_.slots());
    const uint64_t span = by_deadline ? expires_.slots() : victim_span();
    uint64_t left = ProtectKey ? span : std::min<uint64_t>(span, kGenthreadExBatchOps);
    // In the periodic specialization the argument is the remaining tour.
    if constexpr (!ProtectKey) left = std::min(left, *protected_key);
    const uint64_t offered = left;
    while (!best && left) {
        --left;
        ++examined;
        if (sample_cursor_ >= span) sample_cursor_ = 0;
        const auto pos = sample_cursor_++;
        KvObj* candidate;
        if (by_deadline)
            candidate = volatile_candidate(expires_.at(pos));
        else {
            const int table = pos >= cap_[0];
            const uint32_t slot = pos - (table ? cap_[0] : 0);
            candidate = visible_ptr(table, slot, tab_[table][slot]);
        }
        if (eligible(candidate)) {
            best = candidate;
            if (maxmemory_policy_is_lfu(maxmemory_policy_)) {
                const auto count = eviction_score(best);
                if (count) write_score(best, count - 1);
            }
        }
    }
    if constexpr (!ProtectKey) *protected_key -= offered - left;
    auto& visits = storesize_state()->victim_slots;
    visits.store(visits.load(std::memory_order_relaxed) + examined, std::memory_order_relaxed);
    if (!best) best = last_resort;
    if constexpr (ProtectKey)
        if (!best && snapshot_active_) storesize_state()->capture_spent = snapshot_pos_;
    if (best) {
        const bool expired = deadline_elapsed(hash_key(best->key()), best, cached_now_ms_);
        notify_flat_store_emit(this, expired ? NOTIFY_EXPIRED : NOTIFY_EVICTED,
                               expired ? NotifyEventId::Expired : NotifyEventId::Evicted,
                               best->key());
    }
    return best;
}
inline void FlatStore::install_empty_table_read_local(int t, uint64_t* table, uint32_t cap) {
    tab_[t] = table;
    cap_[t] = cap;
    mask_[t] = cap - 1;
    live_[t] = 0;
    tombs_[t] = 0;
    read_local_publish_topology();
}

inline bool FlatStore::insert_into_read_local(int t, uint64_t h, KvObj* o, bool track_expire) {
    // insert_read_local() pre-registers fresh volatile values; migrations retain their entry.
    const uint16_t tag = tag_of(h);
    const Slice key = o->key();
    uint32_t i = slot_start(t, h);
    int32_t first_tomb = -1;
    for (uint32_t probes = 0; probes <= cap_[t]; probes++) {
        const uint64_t w = tab_[t][i];
        if (w == 0) {
            if (first_tomb >= 0) {
                read_local_slot_store(&tab_[t][first_tomb], make_word(tag, o));
                tombs_[t]--;
            } else {
                read_local_slot_store(&tab_[t][i], make_word(tag, o));
            }
            const uint32_t slot = first_tomb >= 0 ? uint32_t(first_tomb) : i;
            flush_index(t).attach(slot, o->key_namespace());
            live_[t]++;
            if (track_expire) {
                obj_bytes_ += kvobj_charge(o);
                if constexpr (!kSingleDatabase) storesize_replace(nullptr, o, t, slot);
            } else if constexpr (!kSingleDatabase) {
                if (storesize_state()->index_partial) index_moved(h, o, slot);
            }
            return true;
        }
        KvObj* cur = ptr_of(w);
        if (!cur) {
            if (first_tomb < 0) first_tomb = static_cast<int32_t>(i);
        }
        // Match insert_into's call-based byte comparison to limit probe-loop register pressure.
        else if (tag_of_word(w) == tag && !slot_hidden(t, i, cur) && cur->key().key_mem_eq(key)) {
            if (track_expire) displaced_expiries(h, cur, o);
            if (track_expire && deadline_elapsed(h, cur, cached_now_ms_) && expired_counter_)
                owner_increment(*expired_counter_);
            // An acquiring reader that starts after the retirement stamp must no longer be
            // able to acquire the displaced pointer.
            if (track_expire) {
                if constexpr (!kSingleDatabase) storesize_replace(cur, o);
                if (__builtin_expect(slots_watched_, false)) slot_changed(h, cur, o);
            }
            read_local_slot_store(&tab_[t][i], make_word(tag, o));
            retire_obj_read_local(cur, o);
            if (track_expire) obj_bytes_ += kvobj_charge(o);
            return true;
        }
        i = (i + 1) & mask_[t];
    }
    return false;
}

inline bool FlatStore::erase_in_read_local(int t, uint64_t h, Slice key, bool* was_expired,
                                           const KvObj* replacement) {
    if (!tab_[t]) return false;
    const uint16_t tag = tag_of(h);
    uint32_t i = slot_start(t, h);
    for (uint32_t probes = 0; probes <= cap_[t]; probes++) {
        const uint64_t w = tab_[t][i];
        if (w == 0) return false;
        KvObj* o = ptr_of(w);
        if (o && tag_of_word(w) == tag && !slot_hidden(t, i, o) && o->key().key_eq(key)) {
            flush_index(t).unlink(i, o->key_namespace());
            if (was_expired) {
                *was_expired = deadline_elapsed(h, o, cached_now_ms_);
            }
            if constexpr (!kSingleDatabase) storesize_replace(o, nullptr, t, i);
            if (__builtin_expect(slots_watched_, false)) slot_changed(h, o, nullptr);
            displaced_expiries(h, o, replacement);
            read_local_slot_store(&tab_[t][i], kTombBit);
            retire_obj_read_local(o, replacement);
            live_[t]--;
            tombs_[t]++;
            return true;
        }
        i = (i + 1) & mask_[t];
    }
    return false;
}

// Claim suppression is owner-local; publication counters belong to this store.
// Snapshot serialization and all versioned/claimed paths retain immutable replacement.
inline FlatStore::OverwriteResult FlatStore::try_publish_int([[maybe_unused]] uint64_t h, KvObj* o,
                                                             int64_t value) {
#if TOMO_STRICT_BUILD
    strict_mark_key(h);
#endif
    // Store ownership, not the parser TLS guard, decides immutability.
    if (read_local_enabled_) return OverwriteResult::NotPossible;
    if (word_publish_suppressed || !o || !o->is_int() || atomic_has_records() || snapshot_active_)
        return OverwriteResult::NotPossible;
    if (!atomic_ensure_pending()) return OverwriteResult::NotPossible;
    if (maxmemory_enabled_) {
        if (!make_room_for(o->key(), kvobj_size(o))) return OverwriteResult::MaxmemoryOom;
        if (open_use_ != kNoSteps)
            touch(o);
        else if (!no_touch())
            write_score(o, kFirstFrequency);
    }
    o->set_int_value(value);
    ++storesize_state()->word_publish_incr;
    return OverwriteResult::Updated;
}

inline FlatStore::TtlResult FlatStore::try_publish_deadline(uint64_t h, KvObj* o, int64_t value) {
    if (read_local_enabled_ || word_publish_suppressed || !o->has_ttl_slot() ||
        atomic_has_records() || snapshot_active_)
        return TtlResult::NoChange;
    char* slot = o->tail() + o->klen_ext_bytes();
    if (!word_publish_aligned(slot)) {
        ++storesize_state()->word_publish_unaligned;
        return TtlResult::NoChange;
    }
    const bool registers = register_new_deadline(h, o, value);
    if (registers && !track_deadline(h, o->key(), value)) return TtlResult::Oom;
    if (maxmemory_enabled_ && !make_room_for(o->key(), kvobj_size(o))) {
        if (registers) untrack_expire(h, o->key());
        return TtlResult::MaxmemoryOom;
    }
    if constexpr (!kSingleDatabase) storesize_deadline(o, value);
    word_publish_store(slot, value);
    if (!registers) (void)track_expire(h, o);
    ++storesize_state()->word_publish_ttl;
    return TtlResult::Updated;
}

inline FlatStore::TtlResult FlatStore::rewrite_expire_read_local(uint64_t h, KvObj* old,
                                                                 int64_t expire_at_ms) {
    const bool moves_collection = !old->is_type(Type::String) && old->encoding() == Enc::Extern;
    if (!read_retirement_available(old, moves_collection)) return TtlResult::Oom;
    // As in rewrite_expire: register first, withdraw on a later failure.
    const bool registers = register_new_deadline(h, old, expire_at_ms);
    if (registers && !track_deadline(h, old->key(), expire_at_ms)) return TtlResult::Oom;
    KvObj* replacement = kvobj_reheader(old, expire_at_ms);
    if (old->is_type(Type::String) && !old->is_int()) record_string_build(replacement);
    if (!replacement) {
        if (registers) untrack_expire(h, old->key());
        return TtlResult::Oom;
    }
    if (maxmemory_enabled_) replacement->set_eviction_meta(eviction_score(old));

    // Only the private replacement changes. The queued destructor, not a
    // bit in the published source, records the transfer of the payload.
    if (moves_collection) replacement->flags |= KvObjFlags::OwnsExtern;
    const InsertResult inserted = insert_read_local(h, replacement, moves_collection);
    if (inserted != InsertResult::Inserted) {
        if (moves_collection) replacement->flags &= static_cast<uint8_t>(~KvObjFlags::OwnsExtern);
        kvobj_free(replacement);
        if (registers) untrack_expire(h, old->key());
        return inserted == InsertResult::MaxmemoryOom ? TtlResult::MaxmemoryOom : TtlResult::Oom;
    }
    return TtlResult::Updated;
}

inline size_t FlatStore::read_local_external_bytes(const KvObj* object) {
    return static_cast<Enc>(object->enc) == Enc::Extern ? kvobj_external_bytes(object) : 0;
}

inline size_t FlatStore::retiring_external_bytes(const KvObj* object, const KvObj* replacement) {
    return static_cast<Enc>(object->enc) == Enc::Extern
               ? kvobj_external_bytes<true>(object, this, replacement)
               : 0;
}

inline void FlatStore::retire_string_read_local(KvObj* object, size_t capacity,
                                                size_t external_bytes) {
    const Enc encoding = object->encoding();
    auto& sink = read_local_store_state_armed().retire_sink;
    auto* record = sink.block_cache->acquire_retirement();
    record->capacity = capacity;
    record->cache = sink.block_cache;
    record->external = encoding == Enc::Extern && (object->flags & KvObjFlags::OwnsExtern)
                           ? object->external_ptr()
                           : nullptr;
    record->external_bytes = external_bytes;
    record->borrow = encoding == Enc::Int ? nullptr : object->str_data();
    retire_read_local_value<&FlatStore::read_local_reclaim_string>(
        object, reinterpret_cast<size_t>(record));
}

inline void FlatStore::retire_obj_read_local(KvObj* object, const KvObj* replacement) {
    const size_t capacity = kvobj_capacity(object);
    const size_t bytes = capacity + retiring_external_bytes(object, replacement);
    obj_bytes_ -= bytes;
#ifndef TOMO_RLWRITE_RECLAIM_READS
    const Enc encoding = object->encoding();
    if (object->is_type(Type::String) &&
        (encoding == Enc::Raw || encoding == Enc::Int || encoding == Enc::Extern)) {
        retire_string_read_local(object, capacity, bytes - capacity);
        return;
    }
#endif
    hash_view_on_retire(object, replacement);
    if (replacement && !object->is_type(Type::String) && object->encoding() == Enc::Extern &&
        replacement->encoding() == Enc::Extern &&
        replacement->external_ptr() == object->external_ptr()) {
        // The new header owns this exact allocation. Never follow the old
        // pointer after grace, even if the replacement was deleted meanwhile.
        read_local_store_state_armed().retire_sink.retire(
            this, object, capacity,
            [](void*, void* header, size_t size) { free_sized(header, size); });
        return;
    }
    retire_read_local_value<&FlatStore::read_local_reclaim_object>(object,
                                                                   retirement_footprint(object));
}

inline bool FlatStore::start_rehash_read_local(uint32_t newcap) {
    if (rehashing()) return true;
    if (newcap < kMinCap) newcap = kMinCap;
    FlushIndex next;
    uint64_t* fresh = allocate_table(newcap, next);
    if (!fresh) return false;
    if (!prepare_resize_retirement()) {
        std::free(fresh);
        return false;
    }
    if (rehash_counter_) owner_increment(*rehash_counter_);
    install_flush_index(next, newcap);
    tab_[1] = tab_[0];
    cap_[1] = cap_[0];
    mask_[1] = mask_[0];
    live_[1] = live_[0];
    tombs_[1] = tombs_[0];
    install_empty_table_read_local(0, fresh, newcap);
    rehash_pos_ = 0;
    return true;
}

inline void FlatStore::rehash_step_read_local(uint32_t budget) {
    // One generation per budgeted step. Destination-before-source plus an old-first
    // reader covers a step in flight, even if the owner is suspended.
    read_local_advance_generation();
    name_moving(1, rehash_pos_,
                uint32_t(std::min<uint64_t>(uint64_t(rehash_pos_) + budget, cap_[1])));
    while (budget && rehash_pos_ < cap_[1]) {
        const uint64_t w = tab_[1][rehash_pos_];
        if (KvObj* o = ptr_of(w)) {
            // Publish the destination before withdrawing the old slot. A refused insertion
            // must leave its source and accounting intact.
            if (!move_source_slot(o)) return;
            read_local_slot_store(&tab_[1][rehash_pos_], kTombBit);
            live_[1]--;
            tombs_[1]++;
            // The destination inherited this resident's recorded charge.
        }
        rehash_pos_++;
        budget--;
    }
    if (rehash_pos_ >= cap_[1]) {
        uint64_t* retired = tab_[1];
        release_source_index();  // only slot words escape to readers
        tab_[1] = nullptr;
        cap_[1] = uint32_t{0};
        mask_[1] = uint32_t{0};
        live_[1] = 0;
        tombs_[1] = 0;
        rehash_pos_ = 0;
        read_local_publish_topology();
        read_local_retire_resize(retired,
                                 std::move(read_local_store_state_armed().resize_retirement));
    }
}

// Unlink the descriptor before handing the owner its reserved record. A
// reader stalled after acquiring the pair still holds both tables and the
// descriptor through the same grace period, including on clear.
inline void FlatStore::read_local_retire_resize(uint64_t* table,
                                                std::unique_ptr<ResizeRetirement> record) {
    if (!record || !table) std::abort();
    const auto& sink = read_local_store_state_armed().retire_sink;
    if (sink.defer_resize) {
        sink.defer_resize(sink.context, record.release(), table);
    } else {
        record->table = table;
        sink.retire(
            this, record.release(), sizeof(*record) + malloc_usable_size(table),
            [](void*, void* payload, size_t) { delete static_cast<ResizeRetirement*>(payload); });
    }
}

inline bool FlatStore::prepare_resize_retirement() {
    return prepare_resize_retirement(read_local_store_state_required().resize_retirement);
}

inline bool FlatStore::prepare_resize_retirement(std::unique_ptr<ResizeRetirement>& record) {
    if (!record) record.reset(new (std::nothrow) ResizeRetirement);
    return record != nullptr;
}

inline void FlatStore::read_local_slot_store(uint64_t* location, uint64_t value) {
    __atomic_store_n(location, value, __ATOMIC_RELEASE);
}

inline uint64_t FlatStore::read_local_slot_load(const uint64_t* location) {
    return __atomic_load_n(location, __ATOMIC_ACQUIRE);
}

// The spare high bits of a slot-sized pointer encode the log2 capacity.
// A zero exponent names the immutable pair in the reserved resize record.
// Each descriptor is published once. Failure to represent the address or
// geometry disables local probes until the next representable topology.
inline void FlatStore::read_local_publish_topology() {
    auto& state = read_local_store_state_armed();
    uint64_t root = 0;
    if (tab_[1]) {
        auto& record = state.resize_retirement;
        if (!record || record->lookup.tables[0].slots) std::abort();
        auto& lookup = record->lookup;
        for (int i = 0; i < 2; ++i) lookup.tables[i] = {tab_[i], cap_[i], mask_[i]};
        const auto address = reinterpret_cast<uint64_t>(&lookup);
        if (!(address & ~kPtrMask)) root = address;
    } else {
        const auto address = reinterpret_cast<uint64_t>(tab_[0]);
        if (address && !(address & ~kPtrMask) && cap_[0] > 1 && std::has_single_bit(cap_[0]))
            root = address | (uint64_t(std::countr_zero(cap_[0])) << std::bit_width(kPtrMask));
    }
    state.lookup.store(root, std::memory_order_release);
    read_local_advance_generation();
}

inline bool FlatStore::read_local_snapshot_topology(ReadLocalTopology& topology) const {
    const auto root = read_local_store_state_armed().lookup.load(std::memory_order_acquire);
    if (!root) return false;
    const auto bits = root >> std::bit_width(kPtrMask);
    if (bits) {
        const uint32_t cap = uint32_t{1} << bits;
        topology.tables[0] = {reinterpret_cast<const uint64_t*>(root & kPtrMask), cap, cap - 1};
        topology.tables[1] = {};
    } else {
        topology = *reinterpret_cast<const ReadLocalTopology*>(root);
    }
    return true;
}

inline const KvObj* FlatStore::read_local_capture_in(const ReadLocalTable& table, uint64_t hash,
                                                     Slice key,
                                                     const uint64_t*& captured_slot) const {
    captured_slot = nullptr;
    if (!table.slots || !table.cap) return nullptr;
    const uint16_t tag = tag_of(hash);
    uint32_t slot = static_cast<uint32_t>(mix64(hash)) & table.mask;
    for (uint32_t probes = 0; probes < table.cap; probes++) {
        captured_slot = table.slots + slot;
        const uint64_t word = read_local_slot_load(captured_slot);
        if (word == 0) return nullptr;
        const KvObj* object = ptr_of(word);
        if (object && tag_of_word(word) == tag) {
            const uint8_t flags = object->read_local_flags();
            // Use key_mem_eq as insert_into does: topology, cursor, mask and tag already occupy
            // registers, so a call avoids an inlined byte comparison adding spill pressure.
            // This capture walk is reached through the armed read-local API; the unarmed path
            // does not call it. key_eq and key_mem_eq compare the same key bytes.
            if (object->read_local_key(flags).key_mem_eq(key)) return object;
        }
        slot = (slot + 1) & table.mask;
    }
    return nullptr;
}

inline void FlatStore::read_local_prefetch_object(const KvObj* object) {
    __builtin_prefetch(object, 0, 1);
    if (static_cast<Type>(object->type) != Type::String) return;

    const uint8_t flags = object->read_local_flags();
    const char* value = object->read_local_key_ptr(flags) + object->read_local_klen(flags);
    if (object->encoding() != Enc::Extern) {
        __builtin_prefetch(value, 0, 1);
        return;
    }

    const void* external = nullptr;
    std::memcpy(&external, value, sizeof(external));
    if (external) __builtin_prefetch(external, 0, 1);
}

// All decisions here use owner metadata captured before retirement. Wire borrows
// still retain the intact object until unborrow; collections keep their typed destructor.
inline void FlatStore::read_local_reclaim_string(void* owner, void* payload, size_t auxiliary) {
    auto* store = static_cast<FlatStore*>(owner);
    auto* object = static_cast<KvObj*>(payload);
    auto* record = reinterpret_cast<KvBlockCache::StringRetirement*>(auxiliary);
    const auto saved = *record;
    saved.cache->release_retirement(record);
    if (store->outstanding_borrows_ && saved.borrow) {
        const uint32_t at = store->borrow_find(saved.borrow);
        if (at != kNoBorrow) {
            store->borrows_[at].retired = object;
            store->pending_bytes_ += saved.capacity + saved.external_bytes;
            return;
        }
    }
    auto* cache = store->read_local_store_state_armed().retire_sink.block_cache;
    const size_t ceiling = store->obj_bytes_ ? KvBlockCache::kMaxBytes : 0;
    if (cache->return_string(object, saved, ceiling)) {
        cache->count(KvBlockCache::StringReclaims);
        return;
    }
    if (saved.external && !cache->put(saved.external, saved.external_bytes, ceiling))
        cache->dispose(saved.external, saved.external_bytes);
#ifdef TOMO_RLWRITE_RECLAIM_STORE_WITNESS
    TOMO_RLWRITE_RECLAIM_STORE_WITNESS(object, saved.capacity);
#endif
    if (!cache->put(object, saved.capacity, ceiling)) cache->dispose(object, saved.capacity);
    cache->count(KvBlockCache::StringReclaims);
}

inline void FlatStore::read_local_reclaim_object(void* owner, void* payload, size_t) {
    const auto capacity = kvobj_capacity(static_cast<KvObj*>(payload));
    FlatStore* store = static_cast<FlatStore*>(owner);
    KvObj* object = static_cast<KvObj*>(payload);
    if (!store->read_local_cache_put(object, capacity))
        store->destroy_retired_obj(object, capacity);
}

inline void FlatStore::read_local_reclaim_atomic_object(void* owner, void* payload, size_t) {
    const auto capacity = kvobj_capacity(static_cast<KvObj*>(payload));
    FlatStore* store = static_cast<FlatStore*>(owner);
    KvObj* object = static_cast<KvObj*>(payload);
    if (store->atomic_recycle_value(object)) {
        return;
    }
    if (!store->read_local_cache_put(object, capacity))
        store->destroy_retired_obj(object, capacity);
}

inline void FlatStore::read_local_pending_publish(AtomicEntry& entry) {
    if (!read_local_enabled_) std::abort();
    if (entry.foreign_read_unsafe_published) std::abort();
    ReadLocalStoreState& state = read_local_store_state_required();
    state.foreign_reads.add_span(entry.capacity,
                                 [&](uint32_t index) { return atomic_source_hash(entry, index); });
    foreign_read_pending_witness_open(state);
    entry.foreign_read_unsafe_published = true;
#ifndef TOMO_RLHASH_FAULT_NO_PUBLISH_DROP
    // Drop before any exchange can park the source. The filter stays open
    // until collapse has retired every detached predecessor.
    if (state.hash_views_owner && state.hash_views_owner->live.load(std::memory_order_relaxed))
        for (uint32_t i = 0; i < entry.capacity; ++i)
            hash_view_drop(atomic_source_hash(entry, i), HashViewDrop::Atomic);
#endif
}

// count advances only after exchange and this check. A commit ticket
// must not already be visible here. A cancellation can race a partial
// install, but can never publish a winner and must roll back before close.
inline void FlatStore::read_local_exchanged(AtomicEntry& entry) {
    if (atomic_epoch(entry)) std::abort();
}

inline void FlatStore::read_local_pending_unpublish(AtomicEntry& entry) {
    if (__builtin_expect(!entry.foreign_read_unsafe_published, true)) return;
    // Discarding an uninstalled preparation needs no decision. Every
    // linked entry reaches here after all exchanges and raw-safe collapse.
    if (entry.count || entry.linked) {
        if (!entry.linked || entry.count != entry.capacity) std::abort();
        if (!atomic_epoch(entry) &&
            !(entry.group_aborted && entry.group_aborted->load(std::memory_order_acquire)))
            std::abort();
    }
    ReadLocalStoreState& state = read_local_store_state_required();
    state.foreign_reads.close_span(entry.capacity,
                                   [&](uint32_t index) { return atomic_source_hash(entry, index); });
    foreign_read_pending_witness_close(state);
    entry.foreign_read_unsafe_published = false;
}

inline void FlatStore::foreign_read_pending_witness_open(ReadLocalStoreState& state) {
    if (state.pending_count == UINT64_MAX) {
        state.foreign_reads.fail_closed_permanently();
        return;
    }
    // Cell and epoch stores precede W, which precedes every slot store.
    // Even a prepare/discard pair leaves evidence for an initially clear
    // reader. Concurrently pending keys are distinguished by their cells.
    if (state.pending_count++ == 0) read_local_advance_generation(kReadLocalPendingBit);
}

inline void FlatStore::foreign_read_pending_witness_close(ReadLocalStoreState& state) {
    if (!state.pending_count) std::abort();
    if (state.foreign_reads.permanently_poisoned() || --state.pending_count) return;
    const uint64_t previous = state.publication.load(std::memory_order_relaxed);
    if (!(previous & kReadLocalPendingBit)) std::abort();
    state.publication.store(previous & ~kReadLocalPendingBit, std::memory_order_release);
}

inline void FlatStore::foreign_read_poison_open() {
    ReadLocalStoreState& state = read_local_store_state_required();
    state.foreign_reads.poison_open();
    foreign_read_pending_witness_open(state);
}

inline void FlatStore::foreign_read_poison_close() {
    ReadLocalStoreState& state = read_local_store_state_required();
    state.foreign_reads.poison_close();
    foreign_read_pending_witness_close(state);
}

#include "reclaim.inc"

inline bool FlatStore::is_borrowed(const char* ptr) const { return borrow_find(ptr) != kNoBorrow; }

inline void FlatStore::free_retired_obj_now(KvObj* object, size_t capacity) {
    kvobj_free_with_capacity(object, capacity);
}

inline void FlatStore::destroy_retired_obj(KvObj* object, size_t capacity) {
    if (needs_destruction(object)) return queue_destroy(object);
    if (outstanding_borrows_ == 0) {
        free_retired_obj_now(object, capacity);
        return;
    }
    const char* ptr = (static_cast<Type>(object->type) == Type::String && !object->is_int())
                          ? object->str_data()
                          : nullptr;
    const uint32_t at = ptr ? borrow_find(ptr) : kNoBorrow;
    if (at != kNoBorrow) {
        borrows_[at].retired = object;
        pending_bytes_ += capacity + read_local_external_bytes(object);
        return;
    }
    free_retired_obj_now(object, capacity);
}

inline void FlatStore::retire_obj(KvObj* o) { retire_obj(o, nullptr); }

[[gnu::always_inline]] inline void FlatStore::retire_obj(KvObj* o, const KvObj* replacement) {
    const size_t capacity = kvobj_capacity(o);
    const size_t bytes = capacity + retiring_external_bytes(o, replacement);
    obj_bytes_ -= bytes;
    if (needs_destruction(o)) return queue_destroy(o);
    if (outstanding_borrows_ == 0) {
        kvobj_free_with_capacity(o, capacity);
        return;
    }
    const char* ptr =
        (static_cast<Type>(o->type) == Type::String && !o->is_int()) ? o->str_data() : nullptr;
    const uint32_t at = ptr ? borrow_find(ptr) : kNoBorrow;
    if (at != kNoBorrow) {
        borrows_[at].retired = o;
        pending_bytes_ += bytes;
        return;
    }
    kvobj_free_with_capacity(o, capacity);
}

// Room for one ordinary insertion, in every state of the table; insert() asks before it takes a
// slot. The common case, room in a table at rest, stays inline.
inline bool FlatStore::maybe_start_grow() {
    if (insert_room_at_rest()) return true;
    return make_slots(1, kRehashSlotsPerOp, true);
}

inline void FlatStore::maybe_start_shrink() {
    if (rehashing() || cap_[0] <= kMinCap) return;
    // A pass between its preflight and its installs counts on this capacity; its last promise
    // asks again.
    if (slot_promises()) return;
    // Hysteresis: grow triggers at kLoadPct and leaves the table at kLoadPct/2, so shrinking
    // only below kLoadPct/4 keeps the two far enough apart that a workload sitting near a
    // boundary cannot rebuild on every other operation.
    if (table_fits(live_[0], cap_[0])) return;
    if (snapshot_prepared_) return;
    (void)start_rehash(cap_[0] / 2);  // shrinking is opportunistic; OOM keeps the old table
}

// Room for `keys` new keys beyond every owed slot (slot_room). `pace` is old work that a
// migration in progress does anyway. Growing is best effort (stepped_table.h): without memory for a
// larger table, or past 2^31 slots, the free words serve new keys as long as one is left behind them.
// False means that they do not; a key that already holds a slot can still be replaced.
//
// Every start leaves its old table's migration_share free and every new key then pays its
// slot_debt, so one key examines at most two steps of old slots and a migration always ends
// before its room does.
[[gnu::noinline]] inline bool FlatStore::make_slots(uint32_t keys, uint64_t pace, bool ordinary) {
    if (!keys) {  // a delete pass takes no slot and must not need memory
        evacuate(pace);
        return true;
    }
    if (snapshot_active_) return make_capture_slots(keys);
    if (snapshot_prepared_) return make_prepared_slots(keys);
    if (rehashing()) {
        if (slot_room() >= static_cast<int64_t>(keys)) {
            evacuate(std::max(pace, ordinary ? slot_debt(keys) : uint64_t{0}));
            return true;
        }
        // Even an empty old table would leave too little room. The old slots left are at most
        // two steps per free slot, and there are fewer free slots than keys, so finishing the
        // move costs each key two steps at most. Then size one table for all of them.
        evacuate(UINT64_MAX);
        if (rehashing()) return false;  // a refused move left its source in place
    }
    if (slot_room() >= static_cast<int64_t>(keys)) return true;
    // Tombstones alone rebuild at the same size, which costs the same walk and reclaims them.
    // An ordinary insertion doubles from half the load limit, so a table near it cannot rebuild
    // every few keys; an atomic pass sizes for its own keys. Both leave the migration's share.
    const uint64_t live = static_cast<uint64_t>(live_[0]) + slot_promises();
    const uint64_t need = live + std::max<uint64_t>(keys, migration_share(cap_[0]));
    uint64_t wanted = cap_[0];
    if (ordinary && static_cast<uint64_t>(live_[0]) * 200 >= wanted * kLoadPct) wanted *= 2;
    while (load_limit(wanted) < need) wanted *= 2;
    if (wanted > UINT32_MAX || !start_rehash(static_cast<uint32_t>(wanted)))
        return live + tombs_[0] + keys < cap_[0];
    if (ordinary) evacuate(slot_debt(keys));
    return true;
}

// Mark refuses a migration in progress. Rebuild table 0 in one pass and keep
// the private destination large enough for every promised key at the cut.
inline bool FlatStore::make_prepared_slots(uint32_t keys) {
    const uint64_t live = static_cast<uint64_t>(live_[0]) + slot_promises() + keys;
    if (live + tombs_[0] >= cap_[0]) {
        uint64_t wanted = cap_[0];
        while (load_limit(wanted) < live) wanted *= 2;
        if (!rebuild_current(wanted)) return false;
    }
    uint64_t cut = snapshot_new_cap_;
    while (load_limit(cut) < live + migration_share(cap_[0])) cut *= 2;
    if (cut != snapshot_new_cap_ && cut <= UINT32_MAX) {
        if (uint64_t* fresh = allocate_table(static_cast<uint32_t>(cut), flush_index(2))) {
            std::free(snapshot_new_tab_);
            snapshot_new_tab_ = fresh;
            snapshot_new_cap_ = static_cast<uint32_t>(cut);
        }
    }
    // A failed allocation can forgo the migration share, but never the last
    // EMPTY word. Otherwise even a complete evacuation could stall after mark.
    return live < snapshot_new_cap_;
}

// The old table is the frozen image until its walk ends: no key can leave it, and every one
// still comes to table 0. Table 0 keeps that merge's share free, and has no old table to grow
// out of: a larger one is built beside it by the keys that come (copy_slots). It is begun while there is
// room for as many keys as it takes them to finish it at two steps each, like a migration
// (migration_share), so it always ends before the room does. Growing is best effort (stepped_table.h).
inline bool FlatStore::make_capture_slots(uint32_t keys) {
    const int64_t share = migration_share(cap_[1]);
    const auto& copy = storesize_state()->copy;
    for (;;) {
        const uint64_t live = static_cast<uint64_t>(live_[0]) + live_[1] + slot_promises();
        if (!copying()) {
            if (slot_room() - share >= static_cast<int64_t>(keys + migration_share(cap_[0])))
                return true;
            const bool fits = live + tombs_[0] + keys < cap_[0];
            // What a FLUSH has detached gives its slots back first. A copy would only have to follow.
            if (flush_index(0).remaining && fits) return true;
            // Doubling early like an ordinary insertion, and with room to begin the next one.
            uint64_t wanted = cap_[0];
            if (live * 200 >= wanted * kLoadPct) wanted *= 2;
            while (load_limit(wanted) < live + share + migration_share(wanted) +
                                            std::max<uint64_t>(keys, migration_share(cap_[0])))
                wanted *= 2;
            if (!start_copy(wanted)) return fits;
        }
        const uint64_t left = cap_[0] - copy.pos;
        const int64_t room = slot_room() - share;
        const bool finish = room < static_cast<int64_t>(keys) || flush_index(0).remaining;
        copy_slots(finish ? left : std::min(left, keys * ((left + room - 1) / room)));
        if (copying()) return true;
    }
}

// ---- a larger table beside the current one ------------------------------------------------------
// While the second table is taken the current one cannot be left slot by slot. So its words are copied
// into a larger one that nobody sees, a few at a time, and that one takes its place when it has them all.
// Between the steps the table is in use as ever. Words never move within it, so the slots before `pos`
// are copied and those behind are not, and whoever changes a word tells the copy (slot_changed, copy_new).
// Nothing is lost if it is dropped: a FLUSH does that, which hides words without touching them.
inline bool FlatStore::start_copy(uint64_t cap) {
    if (cap > UINT32_MAX) return false;
    auto& copy = storesize_state()->copy;
    copy.table = allocate_table(static_cast<uint32_t>(cap), copy.index);
    if (!copy.table) return false;
    if (read_local_enabled_ && !prepare_resize_retirement(copy.record)) {
        drop_copy();
        return false;
    }
    copy.cap = static_cast<uint32_t>(cap);
    copy.pos = copy.live = copy.tombs = 0;
    if constexpr (!kSingleDatabase) index_tables(copy.cap, true);
    slots_watched_ = true;
    return true;
}

inline void FlatStore::drop_copy() {
    auto& copy = storesize_state()->copy;
    std::free(std::exchange(copy.table, nullptr));
    copy.index = {};
    copy.record.reset();
    slots_watched_ = maxmemory_enabled_;
}

// Copies the next `slots` slots and returns how many of them were not needed.
inline uint64_t FlatStore::copy_slots(uint64_t slots) {
    auto& copy = storesize_state()->copy;
    while (slots && copy.pos < cap_[0]) {
        const uint32_t from = copy.pos;
        const auto step = static_cast<uint32_t>(
            std::min<uint64_t>({slots, kRehashSlotsPerOp, uint64_t(cap_[0]) - from}));
        const uint64_t* const words = tab_[0] + from;
        for (uint32_t i = 0; i < step; i++)  // overlap the misses, as rehash_slots
            if (const KvObj* o = ptr_of(words[i])) __builtin_prefetch(o, 0, 1);
        for (uint32_t i = 0; i < step; i++)
            if (const KvObj* o = ptr_of(words[i]))
                put_in_copy(hash_key(o->key()), words[i], o->key_namespace(),
                            slot_hidden(0, from + i, o));
        if constexpr (!kSingleDatabase)
            if (storesize_state()->index_partial) index_copied(from, from + step);
        copy.pos += step;
        slots -= step;
    }
    if (copy.pos == cap_[0]) install_copy();
    return slots;
}

inline void FlatStore::put_in_copy(uint64_t hash, uint64_t word, uint8_t ns, bool hidden) {
    auto& copy = storesize_state()->copy;
    const uint32_t mask = copy.cap - 1;
    uint32_t at = static_cast<uint32_t>(mix64(hash)) & mask;
    while (ptr_of(copy.table[at])) at = (at + 1) & mask;
    copy.tombs -= copy.table[at] != 0;
    copy.table[at] = word;
    copy.index.attach(at, ns, hidden);
    ++copy.live;
}

inline void FlatStore::copy_follows(uint64_t hash, const KvObj* was, KvObj* is) {
    auto& copy = storesize_state()->copy;
    const uint32_t mask = copy.cap - 1;
    const auto find = [&](const KvObj* o) -> uint64_t* {
        for (uint32_t at = static_cast<uint32_t>(mix64(hash)) & mask; copy.table[at];
             at = (at + 1) & mask)
            if (ptr_of(copy.table[at]) == o) return &copy.table[at];
        return nullptr;
    };
    if (was) {
        // By its address. Without a word it stands behind `pos`, or in table 1.
        uint64_t* const word = find(was);
        if (word && is) *word = make_word(tag_of(hash), is);
        if (word && !is) {
            copy.index.unlink(static_cast<uint32_t>(word - copy.table), was->key_namespace());
            *word = kTombBit;
            --copy.live;
            ++copy.tombs;
        }
        if (word) return;
    }
    if (!is) return;
    uint32_t slot = 0;
    if (find_slot_in(0, hash, is->key(), slot) == is &&
        (slot < copy.pos || !TOMO_COPY_RULE(OnlyWhatIsCopied)) && !find(is))
        put_in_copy(hash, make_word(tag_of(hash), is), is->key_namespace(), false);
}

// The copy is private until here, so an armed reader meets one short topology change, and the old
// words, which name the same objects, stay readable until grace.
inline void FlatStore::install_copy() {
    auto& copy = storesize_state()->copy;
    // Every key once. Otherwise somebody has changed a word without a word to the copy, and all of them
    // are copied again in one step.
#ifdef TOMO_STORE_REGRESSION_TEST
    TOMO_ASSERT(copy.live == live_[0]);
#endif
    if (__builtin_expect(copy.live != live_[0], false)) {
        copy.pos = copy.live = copy.tombs = 0;
        std::memset(copy.table, 0, size_t(copy.cap) * sizeof(uint64_t));
        copy.index.clear();
        (void)copy_slots(UINT64_MAX);
        return;
    }
    if (rehash_counter_) owner_increment(*rehash_counter_);
    if constexpr (!kSingleDatabase) index_copy_done();
    uint64_t* const old = std::exchange(tab_[0], std::exchange(copy.table, nullptr));
    flush_index(0) = std::exchange(copy.index, {});
    cap_[0] = copy.cap;
    mask_[0] = copy.cap - 1;
    tombs_[0] = copy.tombs;
    slots_watched_ = maxmemory_enabled_;
    // A walk that names the steps of the last uses begins anew here: it was in the slots of the old table.
    if (open_use_ != kNoSteps && storesize_state()->uses.walking()) begin_use_walk();
    if (!read_local_enabled_) {
        std::free(old);
        return;
    }
    // Before mark, keep the cut's unused reservation. During capture, a
    // reader may still hold the old pair. Retire it with the displaced
    // destination, leaving a fresh pair to carry the same frozen source.
    if (tab_[1]) copy.record.swap(read_local_store_state_armed().resize_retirement);
    read_local_publish_topology();
    read_local_retire_resize(old, std::move(copy.record));
}

// Rebuild table 0 alone into `cap` slots, dropping its tombstones, in one step: before the mark of a
// capture, when the table is full.
inline bool FlatStore::rebuild_current(uint64_t cap) {
    if (!start_copy(cap)) return false;
    (void)copy_slots(UINT64_MAX);
    return true;
}

inline bool FlatStore::start_rehash(uint32_t newcap) {
    if (__builtin_expect(read_local_enabled_, false)) return start_rehash_read_local(newcap);
    if (rehashing()) return true;  // one at a time; finish before starting
    if (newcap < kMinCap) newcap = kMinCap;
    FlushIndex next;
    uint64_t* fresh = allocate_table(newcap, next);
    if (!fresh) return false;
    if (rehash_counter_) owner_increment(*rehash_counter_);
    install_flush_index(next, newcap);
    tab_[1] = tab_[0];
    cap_[1] = cap_[0];
    mask_[1] = mask_[0];
    live_[1] = live_[0];
    tombs_[1] = tombs_[0];
    install_empty_table(0, fresh, newcap);
    rehash_pos_ = 0;
    return true;
}

// Maintenance and deletes: finish the line of slot words at the cursor.
inline void FlatStore::rehash_step() {
    if (copying()) return void(copy_slots(kRehashSlotsPerOp));
    rehash_slots(kRehashSlotsPerOp - rehash_pos_ % kRehashSlotsPerOp);
}

// Examine `slots` more old slots, or all that are left. Never touches a frozen image. A copy that the
// capture has left unfinished comes first: the old keys go into the larger table.
inline void FlatStore::evacuate(uint64_t slots) {
    if (slots && copying()) slots = copy_slots(slots);
    while (slots && rehashing() && !snapshot_active_) {
        const uint32_t from = rehash_pos_;
        const auto step = static_cast<uint32_t>(std::min<uint64_t>(slots, kRehashSlotsPerOp));
        rehash_slots(step);
        // A refused move keeps its source and stays at it (rehash_slots).
        if (rehashing() && rehash_pos_ < from + step) return;
        slots -= step;
    }
}

// Move the next `slots` old slots, at most kRehashSlotsPerOp of them.
inline void FlatStore::rehash_slots(uint32_t slots) {
    if (__builtin_expect(read_local_enabled_, false)) {
        rehash_step_read_local(slots);
        return;
    }
    // The window's slot words share a cache line; the objects behind them do not, and every
    // move needs one (hash_key(o->key()) -- the hash is not stored). Warm them together so the
    // misses overlap instead of serializing, eight deep, inside one operation.
    const uint32_t end = std::min(rehash_pos_ + slots, cap_[1]);
    for (uint32_t i = rehash_pos_; i < end; i++)
        if (const KvObj* o = ptr_of(tab_[1][i])) __builtin_prefetch(o, 0, 1);
    name_moving(1, rehash_pos_, end);
    while (rehash_pos_ < end) {
        const uint64_t w = tab_[1][rehash_pos_];
        if (KvObj* o = ptr_of(w)) {
            // Preserve the source if admission's capacity invariant is ever violated.
            if (!move_source_slot(o)) return;
            // TOMBSTONE, not EMPTY. Writing 0 here would terminate any probe run passing
            // through this slot, making every key that probed past it unreachable in the old
            // table for the rest of the rehash — a silent, transient, load-dependent miss.
            tab_[1][rehash_pos_] = kTombBit;
            live_[1]--;
            tombs_[1]++;
        }
        rehash_pos_++;
    }
    if (rehash_pos_ >= cap_[1]) {
        release_source_index();
        std::free(tab_[1]);
        tab_[1] = nullptr;
        cap_[1] = 0;
        mask_[1] = 0;
        live_[1] = 0;
        tombs_[1] = 0;
        rehash_pos_ = 0;
    }
}
