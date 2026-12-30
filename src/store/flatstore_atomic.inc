// FlatStore's owner-local epoch-MVCC methods and state. Included inside the class in
// flatstore.h, in every translation unit using it; this is not a standalone header.
// Entries retain displaced objects and group references until collapse/shutdown releases
// them. Group epochs/abort flags are acquire-loaded; entry lists and accounting are owner
// state. Armed physical exchanges release-publish slots under their key exclusions, and
// retired objects reach the owner's QSBR sink before reuse. Preparation may fail; cleanup can
// defer for an undecided entry, snapshot capture, capacity/allocation failure or a ticket at or
// above atomic_read_floor(). That floor protects registered scatter/transaction snapshots;
// plain-read cuts are unregistered and do not hold cleanup back. See
// docs/design/versions.md for the lifetime rules.
// Main calls this only after every IO/ex thread has joined. It releases group references before
// IO-owned arena pools are destroyed; the destructor repeats it harmlessly for early exits.
void atomic_shutdown_release_records() { atomic_promote_all_for_shutdown(); }

// A cross-owner script activation holds one reference on each declared key's PIN
// (kind 0, always the list prefix) from its PIN wave until its own UNPIN wave, or the APPLY
// owner's ScriptApplyPins, drops it. SHUTDOWN NOSAVE or a signal can stop the owners between
// those waves. The activation is then abandoned: it was never acknowledged, and no wave will
// ever run again to drop its references. Only post-join teardown can still release them, and
// it must do so before atomic_shutdown_release_records(), whose empty-list check means
// "nothing outlived its holder". Called only from IoLoop::shutdown_release_abandoned_script_pins
// (src/core/shutdown.cc), so no request-path translation unit instantiates it.
void atomic_release_abandoned_script_pins() {
    if (!atomic_pending_) return;
    AtomicScriptIntent** link = &atomic_pending_->script_intents;
    bool released = false;
    while (*link && (*link)->kind == 0) {
        AtomicScriptIntent* intent = *link;
        *link = intent->next;
        auto* accounting = storesize_state();
        accounting->intent_cursor = nullptr;
        accounting->metadata_bytes -= good_size(sizeof(AtomicScriptIntent) + intent->key_len);
        std::free(intent);
        if (!atomic_pending_->intents()) std::abort();
        atomic_pending_->script_intent_count--;
        released = true;
    }
    if (!released) return;
    atomic_forget_holders();
    if (auto* index = atomic_index()) delete std::exchange(index->pins, nullptr);
    if (atomic_script_intents_) atomic_script_intents_->fetch_sub(1, std::memory_order_release);
    if (!atomic_pending_->intents() && !atomic_pending_->live && atomic_activity_)
        atomic_activity_->fetch_sub(1, std::memory_order_release);
}

// Shard ownership hand-off. A group record's owner_refs names the counter of the
// executor that installed it (OwnerRecordRefs / MultiOwnerRecordRefs::nodes in the group's state);
// that executor counts its records there without atomics, and the counter's drop to zero releases
// its one reference on the state (group_refs). Records travel with their shard, so after an LB or
// old owner decrements it for the same group's records on the shards it kept: a lost decrement
// leaves the state referenced forever, and the owner that does not reach zero publishes nothing to
// the state's reaper. Server::adopt_shard_owner_state calls this for every moved shard while every
// executor is held at its drain acknowledgement: each pending record takes its own group reference
// (the form of records without an owner counter) and returns its share of the old counter,
// releasing the old owner's reference if it was that counter's last record. The new reference is
// taken first, so group_refs never passes through zero. Returns the records converted.
uint32_t atomic_rehome_owner_refs() {
    if (slot_promises()) std::abort();  // a pass ends with its owner turn, before any hand-off
    if (!atomic_pending_) return 0;
    uint32_t converted = 0;
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        if (!entry->owner_refs || !entry->group_refs) continue;
        entry->group_refs->fetch_add(1, std::memory_order_relaxed);
        if (--*entry->owner_refs == 0) entry->group_refs->fetch_sub(1, std::memory_order_release);
        entry->owner_refs = nullptr;
        converted++;
    }
    return converted;
}

// Epoch-MVCC is a shard-local pending-entry list so KvObj remains byte-identical. These
// bindings are installed once at boot; the null tracker pointer below is the complete
// disabled-feature tax on store accesses.
// FLUSH's logical clear is the store's only ticket draw. It goes through the server's
// reserve/publish bracket rather than touching commit_seq_ directly, so the visible read
// watermark can never be left behind a ticket this store already installed.
using AtomicTicketFn = uint64_t (*)(void*);
void bind_atomic_state(AtomicTicketFn ticket_fn, void* ticket_ctx, std::atomic<uint64_t>* activity,
                       std::atomic<uint64_t>* script_intents, uint64_t* predecessor_reads,
                       uint64_t* chain_max, uint64_t* promotions, uint64_t* records_freed,
                       uint64_t* entries, uint64_t* gauge_underflows) {
    atomic_ticket_fn_ = ticket_fn;
    atomic_ticket_ctx_ = ticket_ctx;
    atomic_activity_ = activity;
    atomic_script_intents_ = script_intents;
    atomic_predecessor_reads_ = predecessor_reads;
    atomic_chain_max_ = chain_max;
    atomic_promotions_ = promotions;
    atomic_records_freed_ = records_freed;
    atomic_entries_ = entries;
    atomic_gauge_underflows_ = gauge_underflows;
}

// Publish the owner-only free list sizes and metadata without a peer list walk.
// Values retained by versions already belong to object_bytes().
void publish_retained_bytes() const {
    auto* state = storesize_state();
    const size_t cached =
        atomic_pending_ ? atomic_pending_->cached_entry_bytes + atomic_pending_->cached_value_bytes
                        : 0;
    const size_t retained = state->metadata_bytes + pending_bytes_ + calendar_bytes() +
                            size_t(retired_slots()) * kSlotOverheadPerKey;
    if (state->published_cached.load(std::memory_order_relaxed) != cached)
        state->published_cached.store(cached, std::memory_order_relaxed);
    if (state->published_retained.load(std::memory_order_relaxed) != retained)
        state->published_retained.store(retained, std::memory_order_relaxed);
}
// Owner only. Both chains contain reusable blocks, never pending records,
// borrowed values or retired objects waiting for a grace period. Limit work
// to the class array and at most one block per class from each pool. A
// subsequent collapse can return more. No allocation or wait on this path.
// Each pool may keep `room` bytes.
[[gnu::cold, gnu::noinline]] void atomic_trim_spares(size_t room) {
    auto& pending = *atomic_pending_;
    for (unsigned cls = AtomicPendingState::kPoolClasses;
         cls && (pending.cached_value_bytes > room || pending.cached_entry_bytes > room);) {
        --cls;
        if (pending.cached_value_bytes > room)
            if (void* block = atomic_take_spare_value(cls))
                free_sized(block, storesize_state()->spare_values[cls].bytes);
        if (pending.cached_entry_bytes > room)
            if (auto* entry = atomic_take_spare_entry(cls)) free_sized(entry, entry->allocation);
    }
}
// Owner only, at each visit of its client timer. What nobody has asked for between two visits is not
// needed and goes back in the maintenance turns, whatever the memory limit. A stock in use keeps what
// it turns over between two visits, a stock at rest empties.
void atomic_visit_spares() {
    if (!atomic_pending_) return;
    auto& state = *storesize_state();
    for (unsigned cls = 0; cls < AtomicPendingState::kPoolClasses; ++cls) {
        const auto look = [&](auto& size, uint64_t& surplus) {
            size.before = std::exchange(size.asked, 0);
            if (size.held > size.before) surplus |= uint64_t{1} << cls;
        };
        look(state.spare_entries[cls], state.surplus_entries);
        look(state.spare_values[cls], state.surplus_values);
    }
    if (state.surplus_entries | state.surplus_values) reader_owner_gap_[18] = 1;
}
AtomicEntry* atomic_take_spare_entry(uint32_t cls) {
    AtomicEntry* entry = atomic_pending_->free_entries[cls];
    if (!entry) return nullptr;
    atomic_pending_->free_entries[cls] = entry->pool_next;
    --storesize_state()->spare_entries[cls].held;
    --atomic_pending_->cached_entries;
    atomic_pending_->cached_entry_bytes -= entry->allocation;
    return entry;
}
void* atomic_take_spare_value(uint32_t cls) {
    auto& size = storesize_state()->spare_values[cls];
    if (!size.held) return nullptr;
    atomic_pending_->cached_value_bytes -= size.bytes;
    return atomic_pending_->free_values[cls][--size.held];
}
// One step of the maintenance turn. False: all that was due has gone, or found a use.
[[gnu::cold, gnu::noinline]] bool atomic_release_spare() {
    auto& state = *storesize_state();
    const auto release = [](uint64_t& surplus, auto& sizes, auto&& take) {
        while (surplus) {
            const auto cls = static_cast<uint32_t>(std::countr_zero(surplus));
            if (sizes[cls].held > sizes[cls].wanted() && take(cls)) return true;
            surplus &= surplus - 1;
        }
        return false;
    };
    if (release(state.surplus_values, state.spare_values,
                [&](uint32_t cls) {
                    void* block = atomic_take_spare_value(cls);
                    if (block) free_sized(block, state.spare_values[cls].bytes);
                    return block != nullptr;
                }) ||
        release(state.surplus_entries, state.spare_entries, [&](uint32_t cls) {
            AtomicEntry* entry = atomic_take_spare_entry(cls);
            if (entry) free_sized(entry, entry->allocation);
            return entry != nullptr;
        }))
        return true;
    reader_owner_gap_[18] = 0;
    return false;
}
void atomic_drop_live(uint32_t n = 1) { atomic_pending_->live -= n; }
bool atomic_has_records() const {
    return atomic_pending_ &&
           (atomic_pending_->live != 0 || atomic_pending_->script_intent_count != 0);
}
#if TOMO_STRICT_BUILD
// The reserved census words are strict-only: [0] unused (the former
// invocation-counting activity serial), [1] expired-through watermark, [2]
// whole-shard expiry pins, [3] the owner-local change marks (pointer), [4]
// marks allocation failure (every certificate then fails). No offset or size
// changes, including in the read-local extension. Only the watermark has
// foreign readers. Boot conversion to the extended sidecar is quiescent and
// copies these words.
order::KeyMarks* strict_marks() const {
    // MKOPT: a lean MGET's coordinator reads the pointer from another thread (acquire pairs with
    // the release below; the owner allocates the marks once and frees them only at teardown).
    return atomic_pending_ ? reinterpret_cast<order::KeyMarks*>(
                                 std::atomic_ref<uint64_t>(atomic_pending_->census_reserved[3])
                                     .load(std::memory_order_acquire))
                           : nullptr;
}
order::KeyMarks* strict_marks_ensure() const {
    if (!atomic_pending_) return nullptr;
    if (auto* marks = strict_marks()) return marks;
    if (atomic_pending_->census_reserved[4]) return nullptr;
    auto* marks = new (std::nothrow) order::KeyMarks;
    if (!marks) {
        atomic_pending_->census_reserved[4] = 1;
        return nullptr;
    }
    std::atomic_ref<uint64_t>(atomic_pending_->census_reserved[3])
        .store(reinterpret_cast<uint64_t>(marks), std::memory_order_release);
    return marks;
}
// A store whose marks cannot exist accepts no certificate.
bool strict_marks_usable() const { return strict_marks_ensure() != nullptr; }
void strict_marks_destroy() {
    if (!atomic_pending_) return;
    delete strict_marks();
    atomic_pending_->census_reserved[3] = 0;
}
// Every physical change of a key: insert, overwrite, erase on every path
// (commands, lazy and active expiry, eviction, blocking probes), TTL changes,
// MVCC install and collapse.
void strict_mark_key(uint64_t hash) const {
#ifndef TOMO_STRICT4MK_NC_NO_PHYSICAL_MARK
#ifdef TOMO_MKOPT_NC_LATE_MARK
    if (auto* marks = strict_marks_ensure()) marks->defer(order::KeyMarks::index(hash));
#else
    if (auto* marks = strict_marks_ensure())
        order::KeyMarks::bump(marks->bucket[order::KeyMarks::index(hash)]);
#endif
#else
    (void)hash;  // negative-control: the former invocation serial no longer exists
#endif
}
// A lookup outside a declared read may precede an in-place edit of the
// returned object (HSET, LPUSH, INCR, SETRANGE ...): count it as a change.
void strict_mark_lookup(uint64_t hash) const {
#ifndef TOMO_STRICT4MK_NC_NO_INPLACE_MARK
    if (!order::lookup_read_depth) strict_mark_key(hash);
#else
    (void)hash;  // negative-control: in-place edits leave the mark unchanged
#endif
}
// Creation, deletion, expiry, eviction and TTL membership.
void strict_mark_member(uint64_t hash) const {
    strict_mark_key(hash);
#ifndef TOMO_STRICT4MK_NC_OLD_SERIAL
    if (auto* marks = strict_marks_ensure()) ++marks->membership;
#endif
}
// FLUSH, SWAPDB, DEBUG RELOAD/LOADAOF and writes with undeclared keys.
void strict_mark_epoch() const {
    if (auto* marks = strict_marks_ensure()) {
        order::KeyMarks::bump(marks->epoch);
        ++marks->membership;
    }
}
uint64_t strict_key_mark(uint64_t hash) const {
#ifdef TOMO_MKOPT_NC_LATE_MARK
    if (auto* late = strict_marks()) late->publish_late();
#endif
    const auto* marks = strict_marks();
    return marks ? order::KeyMarks::load(marks->bucket[order::KeyMarks::index(hash)],
                                         std::memory_order_relaxed)
                 : 0;
}
uint64_t strict_membership() const {
    const auto* marks = strict_marks();
    return marks ? marks->membership : 0;
}
uint64_t strict_epoch() const {
    const auto* marks = strict_marks();
    return marks ? order::KeyMarks::load(marks->epoch, std::memory_order_relaxed) : 0;
}
// MKOPT remote reads (any thread): see order::KeyMarks and strict_lean_remote_check.
static uint64_t strict_remote_mark(const order::KeyMarks& marks, uint64_t hash) {
    return order::KeyMarks::load(marks.bucket[order::KeyMarks::index(hash)],
                                 std::memory_order_acquire);
}
static uint64_t strict_remote_epoch(const order::KeyMarks& marks) {
    return order::KeyMarks::load(marks.epoch, std::memory_order_acquire);
}
// MKOPT3 item 1: forced-check accessors of the per-key index (owner thread or quiescent).
uint32_t atomic_index_bucket(uint64_t hash) const {
    const AtomicKeyIndex* index = atomic_index_ready();
    return index ? index->bucket_of(hash) : UINT32_MAX;
}
uint64_t atomic_index_nodes() const {
    const AtomicKeyIndex* index = atomic_index();
    return index ? index->nodes : 0;
}
bool atomic_index_valid() const { return atomic_index_ready() != nullptr; }
uint64_t atomic_index_audit() const { return atomic_index_audit_impl(); }
// STRICT10EFF item 1: warm the two strict per-key side words a batched task will touch for a key
// hash, beside the table slot, object and value lines the weave already warms: the key's change
// mark (every strict lookup reads it, every physical change bumps it) and the head of the key's
// version-index chain (resolve, own-undecided check, promotion, index link and collapse walk it).
// Owner thread only (the index is owner-local); a hint: it reads no pointer it does not own and
// changes nothing.
void strict_prefetch_side(uint64_t hash) const {
    if (!atomic_pending_) return;
    if (const auto* marks = strict_marks())
        __builtin_prefetch(&marks->bucket[order::KeyMarks::index(hash)], 0, 3);
    if (const AtomicKeyIndex* index = atomic_index_ready())
        __builtin_prefetch(&index->buckets[index->bucket_of(hash)], 0, 3);
}
// The next level, once the bucket line warmed above can be read: the chain's first node.
void strict_prefetch_side_chain(uint64_t hash) const {
    if (!atomic_pending_) return;
    if (const AtomicKeyIndex* index = atomic_index_ready())
        if (const AtomicIndexNode* node = index->buckets[index->bucket_of(hash)].head)
            __builtin_prefetch(node, 0, 3);
}
#ifdef TOMO_CORE_CONCURRENCY_TEST
// Fixture images only: every reader and collapse takes the list walk while set (the reference
// arm of the equivalence checks); the index itself stays maintained.
void atomic_index_test_bypass(bool on) {
    if (AtomicKeyIndex* index = atomic_index()) index->test_bypass = on;
}
#endif
// Physical membership delta of one primitive (live counts of both tables).
struct StrictMemberMark {
    const FlatStore& store;
    uint64_t hash;
    uint64_t live;
    StrictMemberMark(const FlatStore& owner, uint64_t key_hash)
        : store(owner), hash(key_hash), live(uint64_t(owner.live_[0]) + owner.live_[1]) {
        store.strict_mark_key(hash);
    }
    ~StrictMemberMark() {
        if (uint64_t(store.live_[0]) + store.live_[1] != live) store.strict_mark_member(hash);
    }
};
int64_t strict_expired_through() const {
    return static_cast<int64_t>(std::atomic_ref<uint64_t>(atomic_pending_->census_reserved[1])
                                    .load(std::memory_order_acquire));
}
void strict_expired(int64_t now) {
    if (now <= strict_expired_through()) return;
    // Also invalidate a read-local capture taken before this expired answer.
    std::atomic_ref<uint64_t>(atomic_pending_->census_reserved[1])
        .store(static_cast<uint64_t>(now), std::memory_order_release);
    if (read_local_enabled_) read_local_advance_generation();
}
bool strict_local_ttl_refused(const KvObj* object) const {
    const auto flags = object->read_local_flags();
    if (!(flags & KvObjFlags::HasTtl)) return false;
    const auto at = object->read_local_expire_at_ms(flags);
    if (at < 0) return false;
    // Fresh clock sampling bounds quantization, not scheduler suspension.
    // The sticky owner watermark handles arbitrarily lagging cached clocks.
    return at < strict_expired_through() ||
           at <= now_realtime_ms() + order::kExpirySkewMarginMs;
}
// Whole-shard pins (broad readers, scripts) and key pins (claimed fallback
// readers). A key pin is a counting cell: a collision only delays a reap.
void strict_expiry_pin() { ++atomic_pending_->census_reserved[2]; }
void strict_expiry_unpin() {
    auto& pins = atomic_pending_->census_reserved[2];
    if (!pins) std::abort();
    --pins;
}
bool strict_expiry_pin_key(uint64_t hash) {
    auto* marks = strict_marks_ensure();
    if (!marks) {
        strict_expiry_pin();
        return false;  // caller unpins the whole shard
    }
    ++marks->pins[order::KeyMarks::pin_index(hash)];
    ++marks->pin_total;
    return true;
}
void strict_expiry_unpin_key(uint64_t hash) {
    auto* marks = strict_marks();
    if (!marks || !marks->pin_total || !marks->pins[order::KeyMarks::pin_index(hash)]) std::abort();
    --marks->pins[order::KeyMarks::pin_index(hash)];
    --marks->pin_total;
}
// Any pin at all (used by paths without a key, e.g. read-side field reaps).
bool strict_expiry_pinned() const {
    if (atomic_pending_->census_reserved[2] != 0) return true;
    const auto* marks = strict_marks();
    return marks && marks->pin_total;
}
bool strict_expiry_pinned(uint64_t hash) const {
    if (atomic_pending_->census_reserved[2] != 0) return true;
    const auto* marks = strict_marks();
    return marks && marks->pin_total && marks->pins[order::KeyMarks::pin_index(hash)];
}
bool strict_expiry_pinned_shard() const { return atomic_pending_->census_reserved[2] != 0; }
#endif
// self=true is a scatter writer: ordinary group records have no cancellation effect.
// Plain writers must still visit those groups (including namespace ranges).
bool atomic_cancel_walk_needed(bool self) {
    bool needed = atomic_pending_ &&
                  (atomic_pending_->cancel_targets || (!self && atomic_may_have_blind_records()));
#ifdef TOMO_ATOMHOT_ALWAYS_WALK
    needed = true;  // Negative control: count actual forced walks, not hypothetical skips.
#endif
    if (atomic_pending_) {
        if (needed)
            ++atomic_pending_->cancel_walks_taken;
        else
            ++atomic_pending_->cancel_walks_skipped;
    }
    return needed;
}
uint64_t atomic_cancel_targets() const {
    return atomic_pending_ ? atomic_pending_->cancel_targets : 0;
}
uint64_t atomic_cancel_walks_skipped() const {
    return atomic_pending_ ? atomic_pending_->cancel_walks_skipped : 0;
}
uint64_t atomic_cancel_walks_taken() const {
    return atomic_pending_ ? atomic_pending_->cancel_walks_taken : 0;
}
// What a sweep still has to visit: versions, and the intents of units.
uint64_t atomic_unswept() const {
    return atomic_pending_ ? uint64_t(atomic_pending_->live) + atomic_pending_->intents() : 0;
}
// The same, and spare blocks that go back when two visits have found them unused (atomic_visit_spares).
bool atomic_upkeep_left() const {
#if TOMO_STRICT_BUILD
    if (strict_unseen_left()) return true;
#endif
    return atomic_pending_ && (atomic_unswept() || atomic_pending_->cached_entry_bytes ||
                               atomic_pending_->cached_value_bytes);
}
uint32_t atomic_pending_entries() const { return atomic_pending_ ? atomic_pending_->live : 0; }
uint64_t atomic_cleanup_fast() const { return atomic_pending_ ? atomic_pending_->cleanup_fast : 0; }
uint64_t atomic_cleanup_slow() const { return atomic_pending_ ? atomic_pending_->cleanup_slow : 0; }
bool atomic_has_record(uint64_t hash, Slice key) const { return atomic_key_pending(hash, key); }
template <typename Visit>
[[gnu::cold, gnu::noinline]]
void atomic_visit_range_key(AtomicEntry& entry, Slice key, Visit& visit) {
    if (atomic_range_covers(entry, key)) visit(entry);
}
// The open units on a key, to cancel them: what lies behind the newest version that is on top is
// decided or refused, and has nothing to cancel.
template <typename Visit>
__attribute__((noinline)) void atomic_visit_key_groups(uint64_t hash, Slice key, Visit&& visit) {
    if (!atomic_pending_) return;
    const uint64_t bit = atomic_membership_bit(hash);
    if (const auto* index = atomic_index_ready(); index && !atomic_pending_->ranges) {
        AtomicEntry* last = nullptr;
        for (auto* node = atomic_from(*index, hash, key, UINT64_MAX); node; node = node->next) {
            TOMO_EXECLIN_VISIT(cancel);
            auto* entry = node->entry;
            if (node->hash != hash || !(entry->membership & bit) ||
                !atomic_entry_key(*entry, node->index).key_eq(key))
                continue;
            if (entry != last) visit(*entry);
            last = entry;
        }
        atomic_visit_unit_intents(hash, key, false, visit);
        return;
    }
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        TOMO_EXECLIN_VISIT(cancel);
        if (!(entry->membership & bit)) continue;
        if (__builtin_expect(!entry->count, false)) {
            atomic_visit_range_key(*entry, key, visit);
            continue;
        }
        for (uint32_t i = 0; i < entry->count; ++i)
            if (atomic_entry_hash(*entry, i) == hash && atomic_entry_key(*entry, i).key_eq(key)) {
                visit(*entry);
                break;
            }
    }
    atomic_visit_unit_intents(hash, key, false, visit);
}
AtomicPinIndex* atomic_pin_index() const {
    auto* index = atomic_index();
    return index ? index->pins : nullptr;
}
[[gnu::noinline]] void atomic_index_pin(AtomicScriptIntent& pin) {
    auto* index = atomic_index();
    if (!index) {
        index = new (std::nothrow) AtomicKeyIndex;
        if (!index) return;
        atomic_pending_->census_reserved[0] = reinterpret_cast<uint64_t>(index);
    }
    try {
        auto** link = &atomic_pending_->script_intents;
        if (auto* pins = index->pins) {
            pins->links.emplace(AtomicPinIndex::name(pin), link);
            pins->relink(&pin.next);
        } else {
            index->pins = new AtomicPinIndex;
            for (; *link && !(*link)->kind; link = &(*link)->next)
                index->pins->links.emplace(AtomicPinIndex::name(**link), link);
            index->pins->end = link;
        }
    } catch (const std::bad_alloc&) {
        // All nodes are already on the authoritative list.
        delete std::exchange(index->pins, nullptr);
    }
}
bool atomic_has_script_intent(uint64_t hash, Slice key) const {
    if (!atomic_pending_ || !atomic_pending_->intents()) return false;
    auto* first = atomic_pending_->script_intents;
    if (auto* pins = atomic_pin_index()) {
        if (pins->links.contains({hash, key})) return true;
        first = *pins->end;
    }
    for (auto* intent = first; intent; intent = intent->next) {
        if (intent->hash == hash && intent->key_ns == key.ns && intent->key_len == key.n &&
            bytes_equal(intent->key_data(), key.p, key.n))
            return true;
    }
    return false;
}
[[gnu::always_inline]] bool atomic_key_reserved(uint64_t hash, Slice key) const {
    return atomic_has_record(hash, key) || atomic_has_script_intent(hash, key);
}
// Version admission covers pending records, script intents and the reads that EXECs keep. A
// cross-owner script PIN needs every subsequent write on its declared keys to leave an epoch for
// APPLY-side validation, even when the key has no version record yet. Callers deciding whether to
// materialize a plain version use this shared predicate.
[[gnu::always_inline]] bool atomic_needs_version(uint64_t hash, Slice key) const {
    return atomic_key_reserved(hash, key) || atomic_read_kept(hash);
}

#if TOMO_STRICT_BUILD
// A unit has read this key (`whole`: the shard) and is decided at `ticket`, while the prefix M stands at
// `seen`, below it (order::UnseenReads). `conn`: its connection, if that can read here before M has come there
// (Looks). False: no memory, the caller waits for M instead.
bool strict_note_unseen(bool whole, uint64_t hash, uint64_t ticket, uint64_t seen, uint64_t conn) {
    auto* marks = atomic_ensure_pending() ? strict_marks_ensure() : nullptr;
    if (!marks) return false;
    if (conn && !marks->looks.note(conn, hash, ticket, seen)) return false;
    if (whole)
        marks->unseen.note_all(ticket);
    else
        marks->unseen.note(hash, ticket, seen);
    atomic_pending_->script_intent_count |= AtomicPendingState::kReadsKept;
    return true;
}
bool strict_unseen_left() const {
    return atomic_pending_ &&
           (atomic_pending_->script_intent_count & AtomicPendingState::kReadsKept);
}
void strict_forget_seen(uint64_t seen) {
    if (!strict_unseen_left() || !strict_marks()->unseen.forget(seen)) return;
    strict_marks()->looks = {};
    atomic_pending_->script_intent_count &= ~AtomicPendingState::kReadsKept;
}
// The ticket at which this connection has to read the key, 0 = the prefix M will do.
uint64_t atomic_look(uint64_t conn, uint64_t hash) const {
    return strict_unseen_left() ? strict_marks()->looks.at(conn, hash) : 0;
}
bool atomic_read_kept(uint64_t hash) const {
    return strict_unseen_left() && strict_marks()->unseen.holds(hash);
}
#else
KeptReads* atomic_kept_reads() const {
    return atomic_pending_ ? reinterpret_cast<KeptReads*>(atomic_pending_->census_reserved[1])
                           : nullptr;
}
bool atomic_read_kept(uint64_t hash) const {
    if (!atomic_pending_ ||
        !(atomic_pending_->script_intent_count & AtomicPendingState::kReadsKept))
        return false;
    KeptReads& kept = *atomic_kept_reads();
    return kept.whole || kept.cell(hash);
}

// The list, or an odd word: there has been no memory for the list, and the rest of the word is the last ticket
// that belongs in it. All connections read at that ticket then, as after Looks::lose.
Looks* atomic_looks() const {
    const uint64_t word = atomic_pending_ ? atomic_pending_->census_reserved[2] : 0;
    return word & 1 ? nullptr : reinterpret_cast<Looks*>(word);
}
// The ticket at which this connection has to read the key, 0 = its cut will do.
uint64_t atomic_look(uint64_t conn, uint64_t hash) const {
    if (const Looks* looks = atomic_looks()) return looks->at(conn, hash);
    return atomic_pending_ ? atomic_pending_->census_reserved[2] >> 1 : 0;
}
// A command of this connection has found the state of the key at `ticket` and writes no version of it.
void atomic_note_look(uint64_t conn, uint64_t hash, uint64_t ticket, uint64_t seen) {
    uint64_t& word = atomic_pending_->census_reserved[2];
    Looks* looks = atomic_looks();
    if (!looks) {
        const uint64_t lost = word >> 1;
        if (!(looks = new (std::nothrow) Looks)) {
            word = std::max(lost, ticket) << 1 | 1;
            return;
        }
        looks->lose(lost);
        word = reinterpret_cast<uint64_t>(looks);
    }
    if (!looks->note(conn, hash, ticket, seen)) looks->lose(ticket);
}

// On the owner, when a fragment of an EXEC that only reads arrives, or as a SORT reads. Until that is
// done here, a plain write to one of its keys leaves the old value behind. `each_hash` calls its argument
// for every key; `whole` stands for all keys of the shard. False: no memory, and nothing is kept.
template <class EachHash>
bool atomic_keep_reads(bool whole, EachHash&& each_hash,
                       const std::atomic<uint64_t>* point = nullptr) {
    if (!atomic_ensure_pending()) return false;
    KeptReads* kept = atomic_kept_reads();
    if (!kept) {
        kept = new (std::nothrow) KeptReads;
        if (!kept) return false;
        atomic_pending_->census_reserved[1] = reinterpret_cast<uint64_t>(kept);
        storesize_state()->metadata_bytes += good_size(sizeof(KeptReads));
    }
    if (!atomic_add_holder(point)) return false;
    if (!kept->units++) atomic_pending_->script_intent_count |= AtomicPendingState::kReadsKept;
    if (whole)
        ++kept->whole;
    else
        each_hash([&](uint64_t hash) { ++kept->cell(hash); });
    return true;
}
// On the same shard, with the same keys, once nothing of the EXEC or SORT reads here any more.
template <class EachHash>
void atomic_release_reads(bool whole, EachHash&& each_hash,
                          const std::atomic<uint64_t>* point = nullptr) {
    KeptReads* kept = atomic_kept_reads();
    if (!kept || !kept->units) std::abort();
    atomic_drop_holder(point);
    if (whole)
        --kept->whole;
    else
        each_hash([&](uint64_t hash) {
            if (!kept->cell(hash)--) std::abort();
        });
    if (!--kept->units) atomic_pending_->script_intent_count &= ~AtomicPendingState::kReadsKept;
}
#endif

// DEBUG TRIPWIRE helpers.  Both are owner-local list walks and are called only after the
// process-cold debug registry is armed.  Keeping them here lets the probe ask the exact same
// question as the writer/resolver instead of reconstructing it in command code.
bool atomic_tripwire_plain_path() const { return !atomic_pending_ || atomic_pending_->live == 0; }
uint64_t atomic_tripwire_ticket(uint64_t hash, Slice key) const {
    if (!atomic_pending_ || !atomic_pending_->live) return 0;
    const uint64_t bit = atomic_membership_bit(hash);
    uint64_t ticket = 0;
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        TOMO_EXEC1S_VISIT();
        if (!(entry->membership & bit)) continue;
        if (atomic_range_covers(*entry, key)) {
            const uint64_t candidate = atomic_epoch(*entry);
            if (candidate && (!ticket || candidate < ticket)) ticket = candidate;
        }
        for (uint32_t i = 0; i < entry->count; i++) {
            if (atomic_entry_hash(*entry, i) != hash || !atomic_entry_key(*entry, i).key_eq(key))
                continue;
            const uint64_t candidate = atomic_epoch(*entry);
            if (candidate && (!ticket || candidate < ticket)) ticket = candidate;
        }
    }
    return ticket;
}

// PIN/UNPIN run only on the key's owning executor. The first intent contributes one unit to
// atomic_activity_, exactly like the first pending version, so writers reach the already-cold
// preparation path even when --atomic=0. Duplicate declared keys and overlapping activations
// share one copied key record through refs.
bool atomic_script_pin(uint64_t hash, Slice key, const std::atomic<uint64_t>* point = nullptr) {
    if (!atomic_add_holder(point)) return false;
    if (atomic_pin_key(hash, key)) return true;
    atomic_drop_holder(point);
    return false;
}
void atomic_script_unpin(uint64_t hash, Slice key, const std::atomic<uint64_t>* point = nullptr) {
    atomic_drop_holder(point);
    atomic_unpin_key(hash, key);
}

// Whoever has reserved keys here shows the point it reads at in a word: kNoPoint until it draws one, 0
// while it does, then the point. `ticket` is the newest version of a reserved key. If none of them
// can see that version, or will only once it has drawn its point, a write may change it in place: the
// first ones read what is older, and the point of the others will lie behind this write. A point that
// is just being drawn can be on either side. Without a word nobody knows, and every write to the
// key makes a version. (docs/design/versions.md, "Reserved keys")
static constexpr uint64_t kNoPoint = UINT64_MAX;
bool atomic_unseen(uint64_t ticket) const {
    const auto& holders = storesize_state()->holders;
    for (const auto* point : holders) {
        if (!point) return false;
        const uint64_t at = point->load(std::memory_order_seq_cst);
        if (at != kNoPoint && (!at || at >= ticket)) return false;
    }
    return !holders.empty();
}
bool atomic_add_holder(const std::atomic<uint64_t>* point) {
    auto* state = storesize_state();
    try {
        state->holders.push_back(point);
    } catch (const std::bad_alloc&) {
        return false;
    }
    state->metadata_bytes += sizeof(point);
    return true;
}
void atomic_drop_holder(const std::atomic<uint64_t>* point) {
    auto* state = storesize_state();
    auto& holders = state->holders;
    const auto at = std::find(holders.begin(), holders.end(), point);
    if (at == holders.end()) std::abort();
    *at = holders.back();
    holders.pop_back();
    state->metadata_bytes -= sizeof(point);
}
void atomic_forget_holders() {  // post-join: a stopped script or EXEC lets nothing go any more
    auto* state = storesize_state();
    state->metadata_bytes -= state->holders.size() * sizeof(state->holders[0]);
    state->holders.clear();
}

bool atomic_pin_key(uint64_t hash, Slice key) {
    if (!atomic_ensure_pending()) return false;
    auto* pins = atomic_pin_index();
    if (pins) {
        if (auto it = pins->links.find({hash, key}); it != pins->links.end()) {
            ++(*it->second)->refs;
            return true;
        }
    } else {
        for (auto* intent = atomic_pending_->script_intents; intent && !intent->kind;
             intent = intent->next) {
            TOMO_EXECLIN_VISIT(pin);
            if (intent->hash != hash || intent->key_ns != key.ns || intent->key_len != key.n ||
                !bytes_equal(intent->key_data(), key.p, key.n))
                continue;
            intent->refs++;
            return true;
        }
    }
    const size_t bytes = sizeof(AtomicScriptIntent) + key.n;
    void* memory = std::malloc(bytes);
    if (!memory) return false;
    storesize_state()->metadata_bytes += good_size(bytes);
    auto* intent = new (memory) AtomicScriptIntent;
    intent->hash = hash;
    intent->refs = 1;
    intent->key_len = key.n;
    intent->key_ns = key.ns;
    if (key.n) std::memcpy(intent->key_data(), key.p, key.n);
    const bool first_activity = atomic_pending_->live == 0 && atomic_pending_->intents() == 0;
    const bool first_pin = !atomic_has_script_pins();
    intent->next = atomic_pending_->script_intents;
    atomic_pending_->script_intents = intent;
    atomic_pending_->script_intent_count++;
    if (pins || atomic_pending_->intents() > AtomicKeyIndex::kInline) atomic_index_pin(*intent);
    if (first_pin && atomic_script_intents_)
        atomic_script_intents_->fetch_add(1, std::memory_order_release);
    if (first_activity && atomic_activity_)
        atomic_activity_->fetch_add(1, std::memory_order_release);
    return true;
}

void atomic_unpin_key(uint64_t hash, Slice key) {
    if (!atomic_pending_) std::abort();
    AtomicScriptIntent** link = &atomic_pending_->script_intents;
    auto* pins = atomic_pin_index();
    if (pins) link = pins->links.at({hash, key});
    while (*link) {
        TOMO_EXECLIN_VISIT(pin);
        AtomicScriptIntent* intent = *link;
        if (intent->kind != 0 || intent->hash != hash || intent->key_ns != key.ns ||
            intent->key_len != key.n || !bytes_equal(intent->key_data(), key.p, key.n)) {
            link = &intent->next;
            continue;
        }
        if (!intent->refs) std::abort();
        if (--intent->refs) return;
        *link = intent->next;
        if (pins) {
            pins->links.erase({hash, key});
            if (pins->links.empty())
                delete std::exchange(atomic_index()->pins, nullptr);
            else
                pins->relink(link);
        }
        auto* accounting = storesize_state();
        accounting->intent_cursor = nullptr;
        accounting->metadata_bytes -= good_size(sizeof(AtomicScriptIntent) + intent->key_len);
        std::free(intent);
        if (!atomic_pending_->intents()) std::abort();
        atomic_pending_->script_intent_count--;
        if (!atomic_has_script_pins() && atomic_script_intents_)
            atomic_script_intents_->fetch_sub(1, std::memory_order_release);
        if (!atomic_pending_->intents() && !atomic_pending_->live && atomic_activity_)
            atomic_activity_->fetch_sub(1, std::memory_order_release);
        return;
    }
    std::abort();
}

bool atomic_has_script_pins() const {
    return atomic_pending_ && atomic_pending_->script_intents &&
           atomic_pending_->script_intents->kind == 0;
}
bool atomic_has_script_pin(uint64_t hash, Slice key) const {
    if (!atomic_pending_) return false;
    if (auto* pins = atomic_pin_index()) return pins->links.contains({hash, key});
    for (auto* intent = atomic_pending_->script_intents; intent && intent->kind == 0;
         intent = intent->next)
        if (intent->hash == hash && intent->key_ns == key.ns && intent->key_len == key.n &&
            bytes_equal(intent->key_data(), key.p, key.n))
            return true;
    return false;
}

// Returns 1 for a new intent, 0 for an already covered key and -1 on OOM.
// Unit nodes follow the PIN prefix. A wildcard uses an impossible namespace
// so atomic_has_script_intent's key predicate does not match it.
int atomic_unit_pin(const UnitRef& unit, uint64_t hash, Slice key, bool wildcard = false,
                    GroupIntent* slot = nullptr) {
#if TOMO_STRICT_BUILD
    order::assert_install("unit intent install");
#endif
    if (slot) {
        TOMO_ASSERT(wildcard && unit.unit_kind == UnitRef::Kind::Group);
        if (slot->intent.kind) return 0;
    }
    if (!atomic_ensure_pending()) return -1;
    AtomicScriptIntent** insertion = &atomic_pending_->script_intents;
    if (auto* pins = atomic_pin_index()) insertion = pins->end;
    while (*insertion && (*insertion)->kind == 0) insertion = &(*insertion)->next;
    AtomicScriptIntent* intent;
    if (slot) {
        slot->unit = unit;
        intent = &slot->intent;
        // No separately owned block. A script PIN has its own count and
        // never enters the unit unlink path.
        intent->refs = 0;
    } else {
        for (auto* other = *insertion; other; other = other->next) {
            if (atomic_intent_unit(*other).unit != unit.unit) continue;
            if (other->kind == 2 ||
                (!wildcard && other->hash == hash && other->key_ns == key.ns &&
                 other->key_len == key.n && bytes_equal(other->key_data(), key.p, key.n)))
                return 0;
        }
        const size_t bytes = sizeof(UnitRef) + sizeof(AtomicScriptIntent) + (wildcard ? 0 : key.n);
        void* memory = std::malloc(bytes);
        if (!memory) return -1;
        storesize_state()->metadata_bytes += good_size(bytes);
        auto* ref = new (memory) UnitRef(unit);
        intent = new (ref + 1) AtomicScriptIntent;
        intent->refs = 1;
    }
    intent->kind = wildcard ? 2 : 1;
    intent->key_ns = wildcard ? UINT32_MAX : key.ns;
    intent->hash = hash;
    intent->key_len = wildcard ? 0 : key.n;
    if (!wildcard && key.n) std::memcpy(intent->key_data(), key.p, key.n);
    const bool first_activity = atomic_pending_->live == 0 && atomic_pending_->intents() == 0;
    intent->next = *insertion;
    *insertion = intent;
    ++atomic_pending_->script_intent_count;
    if (unit.unit_kind == UnitRef::Kind::Txn) ++atomic_pending_->cancel_targets;
    if (first_activity && atomic_activity_)
        atomic_activity_->fetch_add(1, std::memory_order_release);
    return 1;
}

template <typename Predicate>
uint32_t atomic_remove_unit_intents(Predicate&& remove, uint32_t* visits = nullptr) {
    if (!atomic_pending_ || !atomic_pending_->script_intents) return 0;
    auto* state = storesize_state();
    uint32_t removed = 0;
    // An explicit unpin owns the complete scan and invalidates the cursor.
    // A budgeted sweep resumes at the exact predecessor link, including
    // when every visited intent was still live.
    auto** link =
        visits && state->intent_cursor ? state->intent_cursor : &atomic_pending_->script_intents;
    state->intent_cursor = nullptr;
    while (*link) {
        if (visits && !*visits) {
            state->intent_cursor = link;
            break;
        }
        if (visits) --*visits;
        auto* intent = *link;
        if (intent->kind == 0 || !remove(atomic_intent_unit(*intent))) {
            link = &intent->next;
            continue;
        }
        *link = intent->next;
        if (atomic_intent_unit(*intent).unit_kind == UnitRef::Kind::Txn) {
            if (!atomic_pending_->cancel_targets) std::abort();
            --atomic_pending_->cancel_targets;
        }
        if (intent->refs)
            state->metadata_bytes -=
                good_size(sizeof(UnitRef) + sizeof(AtomicScriptIntent) + intent->key_len);
        atomic_free_unit_intent(&atomic_intent_unit(*intent));
        if (!atomic_pending_->intents()) std::abort();
        --atomic_pending_->script_intent_count;
        ++removed;
    }
    if (removed && !atomic_pending_->intents() && !atomic_pending_->live && atomic_activity_)
        atomic_activity_->fetch_sub(1, std::memory_order_release);
    return removed;
}
uint32_t atomic_unit_unpin(const void* unit, bool keys_only = false) {
    return atomic_remove_unit_intents([&](const UnitRef& ref) {
        return ref.unit == unit &&
               (!keys_only || reinterpret_cast<const AtomicScriptIntent*>(&ref + 1)->kind != 2);
    });
}
// Split the allowance between the two queues when both are active.
// Alternate a one-visit pass. An empty or short queue returns unused room.
uint32_t atomic_sweep_intents(uint32_t& budget) {
    if (!budget || !atomic_pending_ || !atomic_pending_->script_intents) return 0;
    uint32_t allowance = budget;
    if (atomic_pending_->live) {
        if (budget == 1) {
            auto& turn = storesize_state()->intent_turn;
            turn = !turn;
            if (!turn) return 0;
        } else {
            allowance /= 2;
        }
    }
    budget -= allowance;
    const auto removed = atomic_cleanup_unit_intents(&allowance);
    budget += allowance;
    return removed;
}
uint32_t atomic_cleanup_unit_intents(uint32_t* visits = nullptr) {
    return atomic_remove_unit_intents(
        [](const UnitRef& ref) {
            return ref.epoch->load(std::memory_order_acquire) != 0 ||
                   ref.aborted->load(std::memory_order_acquire);
        },
        visits);
}
template <typename Visit>
void atomic_visit_unit_intents(uint64_t hash, Slice key, bool wildcard, Visit&& visit) {
    if (!atomic_pending_) return;
    auto* pins = atomic_pin_index();
    for (auto* intent = pins ? *pins->end : atomic_pending_->script_intents; intent;
         intent = intent->next) {
        if (intent->kind == 0) continue;
        if (wildcard || intent->kind == 2 ||
            (intent->hash == hash && intent->key_ns == key.ns && intent->key_len == key.n &&
             bytes_equal(intent->key_data(), key.p, key.n)))
            visit(*intent);
    }
}
uint32_t atomic_live_records() const { return atomic_pending_ ? atomic_pending_->live : 0; }
// Owner-only newest-match lookup for EXEC's private-layer reuse. Older
// versions cannot change this answer. In particular a hot key with N old
// versions must not pay N visits just to reject the preceding transaction.
bool atomic_reuses_transaction(uint64_t hash, Slice key, const std::atomic<uint64_t>* epoch,
                               const std::atomic<bool>* aborted) const {
    if (!atomic_pending_) return false;
    const uint64_t bit = atomic_membership_bit(hash);
    if (const auto* index = atomic_index_ready(); index && !atomic_pending_->ranges) {
        for (auto* node = index->buckets[index->bucket_of(hash)].tail; node; node = node->prev) {
            TOMO_EXECLIN_VISIT(reuse);
            TOMO_EXEC1S_VISIT();
            const auto* last = node->entry;
            if (node->hash == hash && (last->membership & bit) &&
                atomic_entry_key(*last, node->index).key_eq(key))
                return last->plain() && last->group_epoch == epoch &&
                       last->group_aborted == aborted;
        }
        return false;
    }
    for (auto* entry = atomic_pending_->tail; entry; entry = entry->prev) {
        TOMO_EXECLIN_VISIT(reuse);
        TOMO_EXEC1S_VISIT();
        if (!(entry->membership & bit)) continue;
        for (uint32_t i = 0; i < entry->count; ++i)
            if (atomic_entry_hash(*entry, i) == hash && atomic_entry_key(*entry, i).key_eq(key))
                return entry->plain() && entry->group_epoch == epoch &&
                       entry->group_aborted == aborted;
    }
    return false;
}
// The newest record that names this key, in list order. Owner only.
const AtomicEntry* atomic_newest_record(uint64_t hash, Slice key) const {
    if (!atomic_pending_ || !atomic_pending_->live) return nullptr;
    const uint64_t bit = atomic_membership_bit(hash);
    if (const auto* index = atomic_index_ready(); index && !atomic_pending_->ranges) {
        for (auto* node = index->buckets[index->bucket_of(hash)].tail; node; node = node->prev)
            if (node->hash == hash && (node->entry->membership & bit) &&
                atomic_entry_key(*node->entry, node->index).key_eq(key))
                return node->entry;
        return nullptr;
    }
    for (auto* entry = atomic_pending_->tail; entry; entry = entry->prev) {
        if (!(entry->membership & bit)) continue;
        for (uint32_t i = 0; i < entry->count; ++i)
            if (atomic_entry_hash(*entry, i) == hash && atomic_entry_key(*entry, i).key_eq(key))
                return entry;
    }
    return nullptr;
}
// May a command that writes only this key change the table value where it is, although the key
// has records? Yes when nobody can tell the result from a new version (docs/design/versions.md):
// - the key's newest record is a plain command's. It owns its key bytes and drew its ticket when
//   it was installed, so the table value under it is referred to by nothing else. (A group's
//   record names the key through its installed value, which therefore has to stay.)
// - that value is the one the newest state reads: no group ahead in the list was decided with a
//   higher ticket, none was refused and not yet undone;
// - no script or EXEC that has reserved the key can see it (atomic_unseen). They tell writes apart
//   by their tickets. (Strict order: they claim the keys, and a script's pin means one per write.)
// Read points below the record's ticket resolve to parked values, which the write leaves alone.
// Read points at or above it read the table, as they do for a key that has no record at all.
// `ticket` is the cut the writer then reads at. A group ahead in the list can be decided while the
// handler runs (another thread stores its ticket). At the record's own ticket the table value wins
// whatever is decided later, so the handler keeps finding the object this answer was given for.
// The caller has bound the writer's read context (newest cut, its connection). A yes makes that
// connection one of the version's writers, so that it reads its own write (PlainWriters).
bool atomic_writes_in_place(uint64_t hash, Slice key, uint64_t& ticket) {
    if (!atomic_pending_ || atomic_pending_->ranges) return false;
    const bool reserved = atomic_read_kept(hash) || atomic_has_script_intent(hash, key);
#if TOMO_STRICT_BUILD
    if (reserved) return false;
#endif
    AtomicEntry* newest = const_cast<AtomicEntry*>(atomic_newest_record(hash, key));
    // A logical clear (FLUSH) leaves plain records that belong to no connection: the first
    // write after it makes a version as before.
    if (!newest || !newest->plain_command() || newest->namespace_range || !newest->origin_conn_id)
        return false;
    if (reserved && !atomic_unseen(newest->epoch)) return false;
    // A lapsed value goes with a version of its own: that install reports the key's end.
    if (const KvObj* value = atomic_find_physical(hash, key);
        value && deadline_elapsed(hash, value, cached_now_ms_))
        return false;
    if (!atomic_on_top(*newest, hash, key) ||
        !atomic_add_writer(*newest, atomic_read_origin_conn_id_))
        return false;
    ticket = newest->epoch;
    return true;
}
// Has this connection written the key in a unit that is not decided yet? The unit itself finds that value
// there, and nobody else does.
bool atomic_own_private(uint64_t hash, Slice key, uint64_t conn) {
    bool own = false;
    atomic_visit_unit_records(
        hash, key, false,
        [&](const AtomicEntry& entry) { own |= entry.origin_conn_id == conn && atomic_open(entry); },
        UINT64_MAX);
    return own;
}
// Has a group written this key that is not decided yet? It can take its ticket at any moment, on
// another thread.
bool atomic_group_undecided(uint64_t hash, Slice key) {
    bool undecided = false;
    atomic_visit_unit_records(
        hash, key, false,
        [&](const AtomicEntry& entry) {
            undecided |= entry.group_epoch && !atomic_refused(entry) &&
                         !entry.group_epoch->load(std::memory_order_acquire);
        },
        UINT64_MAX);
    return undecided;
}
// The highest ticket that a decided version of this key has.
uint64_t atomic_newest_ticket(uint64_t hash, Slice key) {
    uint64_t newest = 0;
    atomic_visit_unit_records(
        hash, key, false,
        [&](const AtomicEntry& entry) {
            const uint64_t ticket = atomic_epoch(entry);
            if (!atomic_refused(entry)) newest = std::max(newest, ticket);
        },
        UINT64_MAX);
    return newest;
}
// What did the key hold when a write displaced `in_table` from the table? Its newest state that is decided, at
// the cut of the writer, also if the lifetime of that is over. The table alone does not say it. A RENAME is
// refused when the value that it moves lapses under it, and until its record goes that value lies in the table and
// the state of the key below it. Asked before the write has a record of its own. It changes nothing.
[[gnu::noinline]] KvObj* atomic_state_before(uint64_t hash, Slice key, KvObj* in_table) {
    return atomic_newest_state(hash, key, in_table, atomic_read_epoch_, false).value;
}
KvObj* atomic_state_before(uint64_t hash, Slice key) {
    return atomic_state_before(hash, key, atomic_find_physical(hash, key));
}
// The same for a unit with claims if only the end of the state matters. No undecided version lies below its own,
// so `in_table` answers that when it is alive, unless its unit was refused.
KvObj* atomic_ended_before(uint64_t hash, Slice key, KvObj* in_table) {
    const AtomicEntry* newest = atomic_newest_record(hash, key);
    const bool here = !newest || (!atomic_refused(*newest) &&
                                  !(in_table && deadline_elapsed(hash, in_table, cached_now_ms_)));
    return __builtin_expect(here, true) ? in_table : atomic_state_before(hash, key, in_table);
}
// A write covers this state of the key. Is its lifetime over, and has nobody said so yet? An MSET that is not
// decided may have. It says so when it covers the state, which stays the newest until the MSET has its ticket.
bool atomic_end_untold(uint64_t hash, Slice key, const KvObj* state) {
    if (!state || !deadline_elapsed(hash, state, cached_now_ms_)) return false;
    bool told = false;
    atomic_visit_unit_records(
        hash, key, false,
        [&](const AtomicEntry& entry) {
            told |= entry.group_epoch && !atomic_refused(entry) &&
                    entry.epoch > uint64_t(state->expire_at_ms());
        },
        UINT64_MAX);
    return !told;
}
void atomic_note_told(void* prepared) {
    static_cast<AtomicEntry*>(prepared)->epoch = cached_now_ms_;
}
// The highest ticket above `cut` of a version of this key that this connection has written, or at which it has
// looked at the key (Looks), or less. It finds that state at any cut, and with it what the state stands on.
uint64_t atomic_newest_seen(uint64_t hash, Slice key, uint64_t conn, uint64_t cut) {
    uint64_t newest = atomic_look(conn, hash);
    atomic_visit_unit_records(
        hash, key, false,
        [&](const AtomicEntry& entry) {
            const uint64_t ticket = atomic_epoch(entry);
            if (entry.written_by(conn) && !atomic_refused(entry)) newest = std::max(newest, ticket);
        },
        cut);
    return newest;
}
// Does the newest state read the value of the key's newest record? Not if one further back has a
// higher ticket.
bool atomic_on_top(const AtomicEntry& newest, uint64_t hash, Slice key) {
    bool on_top = true;
    atomic_visit_unit_records(
        hash, key, false,
        [&](const AtomicEntry& other) {
            on_top &=
                &other == &newest || atomic_refused(other) || atomic_epoch(other) < newest.epoch;
        },
        UINT64_MAX);
    return on_top;
}
// False: no memory, and the writer makes a version of its own.
bool atomic_add_writer(AtomicEntry& entry, uint64_t conn) {
    if (!conn || entry.written_by(conn)) return true;
    if (!entry.writers && !(entry.writers = new (std::nothrow) PlainWriters)) return false;
    auto& ids = entry.writers->ids;
    const size_t before = ids.capacity();
    try {
        ids.insert(std::lower_bound(ids.begin(), ids.end(), conn), conn);
    } catch (const std::bad_alloc&) {
        return false;
    }
    storesize_state()->metadata_bytes += (ids.capacity() - before) * sizeof(conn);
    return true;
}
// A conservative blind-group count: includes script/TO-B/EXEC children.
// Those extra positives cost a scan, never remove a required one.
bool atomic_may_have_blind_records() const {
    return atomic_pending_ && (atomic_pending_->group_records || atomic_pending_->live >= 256);
}
// Where a walk over the versions of a key, oldest first, may begin for somebody who reads at `cut`.
//
// What a slow read keeps lies at the old end. A version that is decided, with everything of the key
// further back refused or decided with no higher ticket, outranks all of that for whoever can read it.
// This can not change any more, so the version is marked. The questions come from the newest end: back
// to the last mark, then forward to mark what has come on top since. So a command at the present looks
// at each version once at most, however many wait, and only a read from the past walks to the old end.
// An undecided version stops the marks, because it can still be decided above what lies on top of it.
//
// Marks go by the hash, which costs no key. The one key compared at the end is that of the mark: if two
// keys share all 64 bits the walk begins at the old end. Owner only.
const AtomicIndexNode* atomic_from(const AtomicKeyIndex& index, uint64_t hash, Slice key,
                                   uint64_t cut) const {
    const auto& bucket = index.buckets[index.bucket_of(hash)];
    return bucket.head == bucket.tail ? bucket.head : atomic_from_mark(bucket, hash, key, cut);
}
[[gnu::noinline]] const AtomicIndexNode* atomic_from_mark(const AtomicKeyIndex::Bucket& bucket,
                                                          uint64_t hash, Slice key,
                                                          uint64_t cut) const {
    const auto older = [&](AtomicIndexNode* node) {
        for (; node && node->hash != hash; node = node->prev) TOMO_EXECLIN_VISIT(resolve);
        TOMO_EXECLIN_VISIT(resolve);
        return node;
    };
    AtomicIndexNode* first = nullptr;  // the oldest version without a mark that this look has met
    AtomicIndexNode* mark = older(bucket.tail);
    while (mark && !mark->on_top) {
        first = mark;
        mark = older(mark->prev);
    }
    uint64_t top = mark ? atomic_epoch(*mark->entry) : 0;
    for (AtomicIndexNode* node = first; node; node = node->next) {
        TOMO_EXECLIN_VISIT(resolve);
        if (node->hash != hash) continue;
        const uint64_t ticket = atomic_epoch(*node->entry);
        if (atomic_refused(*node->entry)) continue;
        if (!ticket) break;
        if (ticket < top) continue;
        node->on_top = 1;
        mark = node;
        top = ticket;
    }
    while (mark && atomic_epoch(*mark->entry) > cut) do
            mark = older(mark->prev);
        while (mark && !mark->on_top);
    return mark && atomic_entry_key(*mark->entry, mark->index).key_eq(key) ? mark : bucket.head;
}
// `cut`: who asks only for versions that are undecided, or decided above this ticket, need not be shown
// what lies behind the newest version that is on top at it (atomic_from). 0: all of them.
template <typename Visit>
void atomic_visit_unit_records(uint64_t hash, Slice key, bool wildcard, Visit&& visit,
                               uint64_t cut = 0) {
    if (!atomic_pending_) return;
    const uint64_t bit = atomic_membership_bit(hash);
    if (const auto* index = atomic_index_ready(); !wildcard && index && !atomic_pending_->ranges) {
        AtomicEntry* last = nullptr;
        for (auto* node = cut ? atomic_from(*index, hash, key, cut) : index->chain(hash); node;
             node = node->next) {
            TOMO_EXECLIN_VISIT(touch);
            auto* entry = node->entry;
            if (node->hash != hash || !(entry->membership & bit) ||
                !atomic_entry_key(*entry, node->index).key_eq(key))
                continue;
            if (entry != last) visit(*entry);
            last = entry;
        }
        return;
    }
    for (auto* entry = atomic_pending_->head; entry; entry = entry->next) {
        TOMO_EXECLIN_VISIT(touch);
        TOMO_EXEC1S_VISIT();
        if (wildcard || atomic_range_covers(*entry, key)) {
            visit(*entry);
            continue;
        }
        if (!(entry->membership & bit)) continue;
        for (uint32_t i = 0; i < entry->count; ++i)
            if (atomic_entry_hash(*entry, i) == hash && atomic_entry_key(*entry, i).key_eq(key)) {
                visit(*entry);
                break;
            }
    }
}

#if !TOMO_STRICT_BUILD
// For a reader whose cut was drawn a moment ago and lies above the watermark. False: this key (or
// the `whole` shard) reads the same at both, and nothing that can still end below the cut touches
// it. A group has all its versions in place before it draws its ticket. A script draws first, but
// it has reserved its keys before that, and `own` of the reservations are the reader's.
bool atomic_unsettled(uint64_t hash, Slice key, bool whole, uint64_t watermark,
                      uint32_t own = 0) const {
    if (!atomic_has_records()) return false;
    if (auto* pins = whole ? nullptr : atomic_pin_index()) {
        const auto pin = pins->links.find({hash, key});
        if (pin != pins->links.end() && (*pin->second)->refs > own) return true;
    } else {
        for (auto* intent = atomic_pending_->script_intents; intent && intent->kind == 0;
             intent = intent->next)
            if (intent->refs > own && (whole || (intent->hash == hash && intent->key_ns == key.ns &&
                                                 intent->key_len == key.n &&
                                                 bytes_equal(intent->key_data(), key.p, key.n))))
                return true;
    }
    bool found = false;
    const_cast<FlatStore*>(this)->atomic_visit_unit_records(
        hash, key, whole,
        [&](const AtomicEntry& entry) {
            const uint64_t epoch = atomic_epoch(entry);
            found |= !epoch || epoch > watermark;
        },
        watermark);
    return found;
}
#endif

// True when ANY version changed this key after cut. A matching undecided group is
// conservatively a conflict too: it may already have reserved an earlier ticket but not yet
// published its epoch. Completing this validation wave and restarting the activation lets that
// group make progress without ever parking an owner.
//
// Do not bound conflicts by the script's reserved ticket: a newer-ticket writer may have
// read the pre-activation value, since validation precedes script installation. Ordering
// that read-modify-write after the script could lose an update. A restart is invisible to
// clients; restart with a fresh cut. This predicate does not establish a bound on retries under
// continued conflicting writes.
bool atomic_script_changed(uint64_t hash, Slice key, uint64_t cut) const {
    if (!atomic_pending_ || !atomic_pending_->live) return false;
    const uint64_t bit = atomic_membership_bit(hash);
    if (const auto* index = atomic_index_ready(); index && !atomic_pending_->ranges) {
        for (auto* node = atomic_from(*index, hash, key, cut); node; node = node->next) {
            TOMO_EXECLIN_VISIT(validate);
            auto* entry = node->entry;
            if (node->hash != hash || !(entry->membership & bit) ||
                !atomic_entry_key(*entry, node->index).key_eq(key))
                continue;
            if (entry->group_epoch && entry->group_aborted &&
                entry->group_aborted->load(std::memory_order_acquire))
                continue;
            const auto epoch = atomic_epoch(*entry);
            if (!epoch || epoch > cut) return true;
        }
        return false;
    }
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        TOMO_EXECLIN_VISIT(validate);
        if (!(entry->membership & bit)) continue;
        if (entry->group_epoch && entry->group_aborted &&
            entry->group_aborted->load(std::memory_order_acquire))
            continue;
        if (atomic_range_covers(*entry, key)) {
            const uint64_t epoch = atomic_epoch(*entry);
            if (!epoch || epoch > cut) {
                atomic_flush_counters.script_conflicts.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
        for (uint32_t i = 0; i < entry->count; i++) {
            if (atomic_entry_hash(*entry, i) != hash || !atomic_entry_key(*entry, i).key_eq(key))
                continue;
            const uint64_t epoch = atomic_epoch(*entry);
            if (!epoch || epoch > cut) return true;
        }
    }
    return false;
}
// Same-connection program order is the only ordering dependency between pipelined commands.
// Foreign undecided nodes never block: resolution simply skips them.
// A caller that has to exclude its OWN logical unit cannot do it here: a transaction spreads
// over several epoch words (its own plus one per lowered cross-shard child) and one
// `ignore_group` pointer names none of them. That question has its own probe --
// atomic_has_foreign_unit_undecided(), below, which takes the predicate.
bool atomic_has_own_undecided(uint64_t hash, Slice key, uint64_t origin_conn_id,
                              const ScatterState* ignore_group = nullptr) const {
    if (!atomic_pending_) return false;
    return atomic_own_undecided(
        ignore_group, 1, origin_conn_id, atomic_membership_bit(hash),
        [&](uint32_t) { return hash; }, [&](uint32_t) { return key; });
}
template <typename RefAt, typename KeyOf>
bool atomic_group_has_own_undecided(const ScatterState* group, uint32_t count,
                                    uint64_t origin_conn_id, uint64_t membership, RefAt&& ref_at,
                                    KeyOf&& key_of) const {
    if (!atomic_pending_ || !group || !count) return false;
    return atomic_own_undecided(
        group, count, origin_conn_id, membership, [&](uint32_t i) { return ref_at(i).hash; },
        [&](uint32_t i) { return key_of(ref_at(i)); });
}
static bool atomic_open(const AtomicEntry& entry) {
    return entry.group_epoch && !entry.group_epoch->load(std::memory_order_acquire) &&
           !atomic_refused(entry);
}
// A step on a connection's list. The list is there for one question: has the connection a write
// under way here? A decided record says nothing about that, and leaves the list when it is met.
// So the list stays as short as the pipeline is, however many versions a slow read keeps.
AtomicEntry* atomic_conn_step(AtomicEntry& entry) const {
    AtomicEntry* const next = entry.conn_next;
    if (!atomic_open(entry)) atomic_leave_conn(entry);
    return next;
}
// An undecided record of this connection, not of `group`, on one of these keys. Two lists hold it:
// the versions of the key, oldest first, and the writes that the connection has under way. A slow
// read makes the one long, a deep pipeline the other. So go both ways, a step here for a step there,
// until one is through.
template <typename HashAt, typename KeyAt>
bool atomic_own_undecided(const ScatterState* group, uint32_t count, uint64_t origin_conn_id,
                          uint64_t membership, HashAt&& hash_at, KeyAt&& key_at) const {
    // Reject an empty bucket before fetching the scatter plan or its argument slots.
    AtomicEntry* mine =
        atomic_pending_->conn_heads[static_cast<uint32_t>(mix64(origin_conn_id)) & 63];
    if (!mine) return false;
    if (!membership)
        for (uint32_t i = 0; i < count; i++) membership |= atomic_membership_bit(hash_at(i));
    const auto waits = [&](const AtomicEntry& entry) {
        return entry.origin_conn_id == origin_conn_id && entry.group != group && atomic_open(entry);
    };
    const auto names_one = [&](const AtomicEntry& entry) {
        if (!(entry.membership & membership)) return false;
        for (uint32_t i = 0; i < count; i++) {
            const uint64_t hash = hash_at(i);
            if (!(entry.membership & atomic_membership_bit(hash))) continue;
            // An IO-owned argument is needed only for a possible conflict.
            if (__builtin_expect(!entry.count, false)) {
                if (atomic_flush_covers(entry, key_at(i))) return true;
                continue;
            }
            for (uint32_t j = 0; j < entry.count; j++)
                if (atomic_entry_hash(entry, j) == hash &&
                    atomic_entry_key(entry, j).key_eq(key_at(i)))
                    return true;
        }
        return false;
    };
    const AtomicKeyIndex* index = atomic_index_ready();
    if (!index || atomic_pending_->ranges) {
        for (; mine; mine = atomic_conn_step(*mine))
            if (waits(*mine) && names_one(*mine)) return true;
        return false;
    }
    uint64_t steps = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t hash = hash_at(i);
        for (const AtomicIndexNode* node = index->chain(hash); node; node = node->next) {
            if (node->hash == hash && node->origin_low == uint32_t(origin_conn_id) &&
                waits(*node->entry) &&
                atomic_entry_key(*node->entry, node->index).key_eq(key_at(i)))
                return true;
            // A step on the other list compares all its keys with all of these.
            if (!node->next || ++steps < uint64_t{mine->count} * count) continue;
            steps = 0;
            if (waits(*mine) && names_one(*mine)) return true;
            mine = atomic_conn_step(*mine);
            if (!mine) return false;
        }
    }
    return false;
}
// Does this owner still hold an UNDECIDED record belonging to a DIFFERENT logical unit of
// the same connection? A cross-shard atomic group installs its candidate physically before it
// knows its own verdict -- MSETNX discovers an existing key on another owner, and any group
// can still fail on OOM/maxmemory -- so such a record may yet be withdrawn. Program order
// makes it this connection's business alone: foreign connections never see an epoch-zero
// record at all, and a same-connection reader must not run past it.
// `is_own` names the caller's OWN unit BY EPOCH WORD, and it must recognise every word that
// unit publishes through, not just one: an EXEC's plain per-key installs use the transaction's
// epoch, while each cross-shard child command lowered inside that EXEC keeps its own
// ScatterState and therefore its own. Answering with only the transaction's word makes a
// transaction wait on its own RENAME/LMPOP child, which cannot decide before the transaction:
// the EXEC hangs. Group-pointer comparison deadlocks the same way: an EXEC child's scatter
// record names a group, while that EXEC's plain installs do not.
// Plain single-command pseudo-entries
// carry no group_epoch at all: they draw their ticket in the same owner turn that installs
// them, so they are never undecided and are skipped here.
template <typename IsOwnUnit>
bool atomic_has_foreign_unit_undecided(uint64_t origin_conn_id, IsOwnUnit&& is_own) const {
    if (!atomic_pending_ || !atomic_pending_->live) return false;
    const uint32_t bucket = static_cast<uint32_t>(mix64(origin_conn_id)) & 63;
    for (AtomicEntry* entry = atomic_pending_->conn_heads[bucket]; entry;) {
        TOMO_EXECLIN_VISIT(order);
        AtomicEntry* const oldest = entry->pool_next ? entry->pool_next : entry;
        if (atomic_open(*entry)) {
            if (entry->origin_conn_id == origin_conn_id && !is_own(*entry)) return true;
            entry = oldest->conn_next;
            continue;
        }
        // Decided, and the whole run of its unit with it (atomic_conn_step).
        for (bool last = false; !last;) {
            last = entry == oldest;
            AtomicEntry* const next = entry->conn_next;
            atomic_leave_conn(*entry);
            entry = next;
        }
    }
    return false;
}
bool atomic_has_any_own_undecided(uint64_t origin_conn_id,
                                  const ScatterState* ignore_group = nullptr) const {
    if (!atomic_pending_) return false;
    const uint32_t bucket = static_cast<uint32_t>(mix64(origin_conn_id)) & 63;
    for (AtomicEntry* entry = atomic_pending_->conn_heads[bucket]; entry;
         entry = atomic_conn_step(*entry))
        if (entry->origin_conn_id == origin_conn_id && entry->group != ignore_group &&
            atomic_open(*entry))
            return true;
    return false;
}
void atomic_set_read_context(uint64_t epoch, uint64_t origin_conn_id) {
    atomic_read_epoch_ = epoch;
    atomic_read_origin_conn_id_ = origin_conn_id;
}
void atomic_clear_read_epoch() {
    atomic_read_epoch_ = UINT64_MAX;
    atomic_read_origin_conn_id_ = 0;
}
// Up to this ticket versions have left the shard. A read whose cut nobody keeps goes no lower: it could find a
// command at one key, whose version has left, and miss it at another, where the version still stands. Or it could find less
// than was there when it came, if a version has left from between an older and a newer one. A cut that is kept is
// never below it. (In strict order such a read takes the newest cut. Only the slices of a long SCAN ask there, each key for itself:
// the second case.)
#if TOMO_STRICT_BUILD
uint64_t atomic_cleaned() const {
    const AtomicKeyIndex* index = atomic_index();
    return index ? index->cleaned : 0;
}
void atomic_note_cleaned(uint64_t ticket) {
    if (AtomicKeyIndex* index = atomic_index()) index->cleaned = std::max(index->cleaned, ticket);
}
#else
uint64_t atomic_cleaned() const { return atomic_pending_ ? atomic_pending_->census_reserved[3] : 0; }
void atomic_note_cleaned(uint64_t ticket) {
    uint64_t& cleaned = atomic_pending_->census_reserved[3];
    cleaned = std::max(cleaned, ticket);
}
#endif
// READ THE CONTEXT BACK. The read cut and the originating connection are per-STORE, so a
// command that has to resolve a key on a second shard of the same executor (SORT's BY/GET
// dereference is the only one) must carry its own context across rather than read the second
// shard at "latest, no connection" -- which loses read-your-own-writes and answers from before
// this connection's last committed group.
uint64_t atomic_read_epoch() const { return atomic_read_epoch_; }
uint64_t atomic_read_origin_conn_id() const { return atomic_read_origin_conn_id_; }
// Whoever runs the work of another command inside a command (a push, or even a read, that serves a
// blocked client) sets and clears the context for that work. The command goes on with its own.
class ReadContextScope {
    FlatStore& store_;
    const uint64_t epoch_, origin_;

public:
    explicit ReadContextScope(FlatStore& store)
        : store_(store),
          epoch_(store.atomic_read_epoch_),
          origin_(store.atomic_read_origin_conn_id_) {}
    ~ReadContextScope() { store_.atomic_set_read_context(epoch_, origin_); }
    ReadContextScope(const ReadContextScope&) = delete;
    ReadContextScope& operator=(const ReadContextScope&) = delete;
};

// Allocate one owner-local entry for this group's whole shard span. The trailing array is the
// only per-key bookkeeping: each install writes its displaced physical pointer once.
void* atomic_prepare_group(ScatterState* group, uint32_t begin, uint32_t capacity,
                           std::atomic<uint64_t>* group_epoch, std::atomic<uint32_t>* group_refs,
                           std::atomic<bool>* group_aborted, uint64_t origin_conn_id,
                           uint32_t* owner_refs, uint64_t membership, bool copy_keys = false,
                           uint64_t key_bytes = 0) {
    if (!copy_keys && key_bytes) std::abort();
    if (__builtin_expect(read_local_enabled_, false))
        return atomic_prepare_group_read_local(group, begin, capacity, group_epoch, group_refs,
                                               group_aborted, origin_conn_id, owner_refs,
                                               membership, copy_keys, key_bytes);
    if (!capacity || !atomic_ensure_pending()) return nullptr;
    if (copy_keys && key_bytes > UINT32_MAX) return nullptr;
    const uint64_t words =
        static_cast<uint64_t>(capacity) * (copy_keys ? sizeof(uint32_t) : sizeof(uint64_t));
    if (key_bytes > UINT64_MAX - words) return nullptr;
    AtomicEntry* entry = atomic_alloc_entry(capacity, words + key_bytes);
    if (!entry) return nullptr;
    entry->group = group;
    entry->group_epoch = group_epoch;
    entry->group_refs = group_refs;
    entry->group_aborted = group_aborted;
    entry->origin_conn_id = origin_conn_id;
    entry->owner_refs = owner_refs;
    entry->begin = begin;
    entry->capacity = capacity;
    entry->membership = membership;
    entry->copied_group_keys = copy_keys;
    if (copy_keys)
        entry->key_len = static_cast<uint32_t>(key_bytes);
    else
        std::fill_n(entry->seen(), capacity, 0);
    return entry;
}

void atomic_discard_group(void*& opaque) {
    if (__builtin_expect(read_local_enabled_, false)) {
        atomic_discard_group_read_local(opaque);
        return;
    }
    auto* entry = static_cast<AtomicEntry*>(opaque);
    if (!entry) return;
    if (entry->linked || entry->count) std::abort();
    read_local_pending_unpublish(*entry);
    atomic_free_entry(entry);
    opaque = nullptr;
}

// Object-backed groups have initialized the corresponding ScatterState key position; copied
// groups own their key bytes in this entry's packed tail. Capacity was preflighted for the
// whole pass, so the table exchange cannot fail. `value == nullptr` is the physical erase used
// by DEL/UNLINK.
//
// The displaced object of any install can have lapsed: neither the timer nor the lookup before
// the write removes a key that an open unit still sees (expiry_held). The write then ends it for
// everybody else, and its caller reports that (notify_replaced_elapsed).
KvObj* atomic_install_group(void* opaque, uint64_t hash, Slice key, KvObj* value) {
#if TOMO_STRICT_BUILD
    order::assert_install("group candidate install");
#endif
    auto* entry = static_cast<AtomicEntry*>(opaque);
    if (!entry || entry->count >= entry->capacity) std::abort();
    const uint32_t index = entry->count;
    // Installs are the consecutive key_order span starting at begin. Its first
    // physical exchange already has the exact hash needed for lookup and cleanup,
    // even when a short list acquires an index only after several more appends.
    if (!index) entry->plain_hash = hash;
    if (entry->copied_group_keys) {
        entry->key_ns = key.ns;
        uint32_t* offsets = entry->group_key_offsets();
        const uint32_t begin = index ? offsets[index - 1] : 0;
        const uint64_t end = static_cast<uint64_t>(begin) + key.n;
        if (end > entry->key_len) std::abort();
        if (key.n) std::memcpy(entry->group_key_data() + begin, key.p, key.n);
        offsets[index] = static_cast<uint32_t>(end);
    }
    if (__builtin_expect(maxmemory_enabled_, false) && value) install_meta(hash, value);
    KvObj* old = atomic_exchange_physical(hash, key, value);
    entry->parked()[index] = old;
    // A string that lies in its block is all there is of it. Armed readers can still look at any other.
    if (old && entry->has_seen() && !read_local_enabled_ && old->is_type(Type::String) &&
        old->encoding() != Enc::Extern)
        entry->seen()[index] = AtomicEntry::seen_word(old, storesize_state()->displaced_bytes);
    if (entry->foreign_read_unsafe_published) read_local_exchanged(*entry);
    entry->count = index + 1;
    atomic_pending_->group_installing = true;
    if (value) note_loaded_object(hash, value);
    return old;
}

// What the value that the last install displaced counts as a version, and what the new one takes.
size_t atomic_displaced_bytes(const KvObj& old) const {
    return old.is_type(Type::String) ? storesize_state()->displaced_bytes : kvobj_size(&old);
}
size_t atomic_installed_bytes() const { return storesize_state()->installed_bytes; }

void atomic_finish_group_install(size_t parked_bytes, size_t installed_bytes) {
    // atomic_admit charged every incoming object before its exchange. Once the whole shard pass
    // is physical, only the displaced predecessors remain version bytes. Fold the owner-local
    // gauge change into one write instead of mutating it twice for every installed key.
    atomic_version_bytes_ += parked_bytes;
    atomic_gauge_sub(installed_bytes);
}

// Central version-byte decrement: clamp underflow to zero and count it in INFO's
// atomic_gauge_underflows rather than wrapping the accounting gauge. Tests require that
// count to stay zero. In particular, mutating a parked predecessor can make collapse
// subtract more than installation charged; resolver selection must protect that predecessor.
// Do not abort here: failing the server over an accounting value is worse than carrying a
// mis-sized gauge.
void atomic_gauge_sub(size_t bytes) {
    if (__builtin_expect(bytes > atomic_version_bytes_, false)) {
        if (atomic_gauge_underflows_) owner_increment(*atomic_gauge_underflows_);
        atomic_version_bytes_ = 0;
        return;
    }
    atomic_version_bytes_ -= bytes;
}

// A small publication wrapper: unrelated cold MULTI code must not move it
// across GCC's translation-unit inlining budget on ordinary MSET.
[[gnu::always_inline]] void atomic_publish_group(void* opaque, bool cancel_target = true) {
    auto* entry = static_cast<AtomicEntry*>(opaque);
    if (!entry || !entry->count || entry->linked) std::abort();
    entry->range_padding = cancel_target ? 1 : 0;
    atomic_link_entry(*entry);
    atomic_pending_->finish_group_install();
}

// Capacity for a whole owner install pass. A pass that evicts, or does anything else, between
// this preflight and its installs holds a SlotPromise for the span: the preflight alone does not
// keep its room. Both share the ordinary insert() discipline: grow at kLoadPct, reclaim
// tombstones, and pay a running migration ahead of the keys.
// Every new key takes one slot of table 0, and so does every key still in table 1 once its
// migration, or the snapshot that froze it, ends. An owner pass that has passed its preflight
// but not installed yet holds its slots as promises: reader_owner_gap_[0..3] counts them.
uint32_t slot_promises() const {
    uint32_t count;
    std::memcpy(&count, reader_owner_gap_, sizeof(count));
    return count;
}

// One owner pass's slots, from preflight to its last install. While it lives, no shrink starts
// and every other new key makes room around it. The scope returns it exactly once, whether the
// pass installs, defers, is refused, aborts or throws; it never outlives the owner turn.
// admit() adds to atomic_admit() the slot bytes that size() charges for a new key only at its
// install, once per distinct new key, so an exact budget refuses what insert() would refuse.
// Under a memory limit it also keeps what the pass adds and what it displaces, key by key: the
// pass is charged the difference. A displaced value is a version from then on, and those only
// wait for cleanup (charged_bytes).
class SlotPromise {
public:
    SlotPromise(FlatStore& store, uint32_t additional)
        : store_(store), held_(store.atomic_take_capacity(additional)), slots_(additional) {
        if (held_) store_.set_slot_promises(store_.slot_promises() + slots_);
    }
    ~SlotPromise() {
        if (held_) store_.return_slot_promises(slots_, slot_bytes_);
    }
    SlotPromise(const SlotPromise&) = delete;
    SlotPromise& operator=(const SlotPromise&) = delete;
    explicit operator bool() const { return held_; }

    bool admit(uint64_t hash, Slice key, const KvObj* incoming, bool* over_budget = nullptr) {
        if (__builtin_expect(store_.maxmemory_enabled_, false))
            return admit_charged(hash, key, incoming, over_budget);
        return store_.atomic_admit(key, incoming, this, over_budget);
    }

    // The keys of the pass that are there already.
    const HeldKeys& displaced() const { return displaced_; }

    // What the store would hold after the pass as far as it has been admitted, and `incoming`.
    size_t charged_with(ViewCharge charge, size_t incoming) const {
        const size_t held = store_.charged_bytes(charge);
        size_t wanted;
        if (held == SIZE_MAX || __builtin_add_overflow(held + adds_, incoming, &wanted))
            return SIZE_MAX;
        return wanted - std::min(wanted, displaced_.bytes);
    }

    // An earlier replacement relies on its predecessor's live slot.
    // The record is not linked until the entire pass has been admitted.
    bool protects(uint64_t hash, Slice key) const {
        return cells_ && *find_charge(table_, cells_, hash, key);
    }

private:
    [[gnu::noinline]] bool admit_charged(uint64_t hash, Slice key, const KvObj* incoming,
                                         bool* over_budget) {
        const KvObj** slot = incoming ? charge_slot(hash, key) : nullptr;
        if (incoming && !slot) {
            if (over_budget) *over_budget = false;
            return false;
        }
        const bool first = slot && !*slot;
        const KvObj* const old = first ? store_.atomic_find_physical(hash, key) : nullptr;
        const size_t bytes = first && !old ? kSlotOverheadPerKey : 0;
        const HeldKeys before = displaced_;
        displaced_.add(old);
        // What a reply still sends outlives the version: it counts beside the value that takes its
        // place, as in admit_insert.
        const size_t adds = bytes + (old && store_.lent(old) ? kvobj_charged_size(old) : 0);
        store_.atomic_version_bytes_ += bytes;
        adds_ += adds;
        if (!store_.atomic_admit(key, incoming, this, over_budget)) {
            store_.atomic_gauge_sub(bytes);
            adds_ -= adds;
            displaced_ = before;
            return false;
        }
        if (incoming) adds_ += kvobj_size(incoming);
        if (first) {
            *slot = incoming;
            ++charged_;
            slot_bytes_ += bytes;
        }
        return true;
    }

    // Incoming values live through the whole admission pass. Borrow their keys
    // to distinguish duplicate occurrences from distinct keys with the same
    // hash. On allocation failure refuse before installing or debiting the key.
    const KvObj** charge_slot(uint64_t hash, Slice key) {
        if (charged_ == cells_ / 2) {
            if (cells_ > UINT32_MAX / 2) return nullptr;
            const uint32_t cells = cells_ ? cells_ * 2 : kInlineCells;
            auto* fresh = cells_ ? new (std::nothrow) const KvObj*[cells]() : inline_;
            if (!fresh) return nullptr;
            if (!cells_) std::fill_n(inline_, kInlineCells, nullptr);
            for (uint32_t i = 0; i < cells_; i++) {
                if (!table_[i]) continue;
                const Slice old = table_[i]->key();
                *find_charge(fresh, cells, hash_key(old), old) = table_[i];
            }
            heap_.reset(fresh == inline_ ? nullptr : fresh);
            table_ = fresh;
            cells_ = cells;
        }
        return find_charge(table_, cells_, hash, key);
    }
    static const KvObj** find_charge(const KvObj** table, uint32_t cells, uint64_t hash,
                                     Slice key) {
        uint32_t at = static_cast<uint32_t>(mix64(hash)) & (cells - 1);
        while (table[at] && !table[at]->key().key_eq(key)) at = (at + 1) & (cells - 1);
        return table + at;
    }

    static constexpr uint32_t kInlineCells = 32;
    HeldKeys displaced_;  // under a memory limit, with adds_
    size_t adds_ = 0;
    FlatStore& store_;
    const bool held_;
    const uint32_t slots_;
    size_t slot_bytes_ = 0;
    uint32_t charged_ = 0, cells_ = 0;
    const KvObj** table_ = nullptr;
    std::unique_ptr<const KvObj*[]> heap_;
    const KvObj* inline_[kInlineCells];
};

// Room for `additional` new keys beyond every owed slot; see make_slots for when it fails.
// A running migration also moves this pass's pace, one step more than it has keys.
bool atomic_prepare_capacity(uint32_t additional) {
    if (__builtin_expect(read_local_enabled_, false))
        return atomic_prepare_capacity_read_local(additional);
    return make_slots(additional, (uint64_t{additional} + 1) * kRehashSlotsPerOp, false);
}

// The same room for an owner that installs before anything else can use the table, and the old
// slots those keys owe the migration (slot_debt). A resize that this call starts owes too.
bool atomic_take_capacity(uint32_t additional) {
    if (!atomic_prepare_capacity(additional)) return false;
    evacuate(slot_debt(additional));
    return true;
}

// An owner admits its entire install pass before exchanging any pointers. Reserve deadline
// registrations in that same fallible phase, and withdraw them on admission/prepare failure.
// No expiry sweep runs between admission and install/unadmit. Eviction sampling in a later
// admission must preserve these reserved hashes while their predecessors are still physical.
// An admission can precede another key's eviction in the same install
// pass. Keep the predecessor until the promised exchange or its unwind.
void hold_prepared_deadline(const KvObj* incoming, bool held) {
    if (!incoming || (incoming->expire_at_ms() < 0 && !incoming->is_type(Type::Hash))) return;
    const auto key = incoming->key();
    const uint64_t h = hash_key(key);
    if (incoming->expire_at_ms() >= 0) expires_.reserve(h, key, held);
    if (field_deadline(incoming) >= 0) field_expires_.reserve(h, key, held);
}

bool atomic_prepare_deadline(const KvObj* incoming) {
    return !incoming || (incoming->expire_at_ms() < 0 && !incoming->is_type(Type::Hash)) ||
           prepare_expiries(hash_key(incoming->key()), incoming);
}

void atomic_unprepare_deadline(const KvObj* incoming) {
    if (!incoming || (incoming->expire_at_ms() < 0 && !incoming->is_type(Type::Hash))) return;
    hold_prepared_deadline(incoming, false);
    restore_expiries(hash_key(incoming->key()), incoming->key());
}

bool atomic_admit(Slice protected_key, const KvObj* incoming, const SlotPromise* pass = nullptr,
                  bool* over_budget = nullptr) {
    if (over_budget) *over_budget = false;
    // The registration occupies real calendar space during the entire pass.
    if (!atomic_prepare_deadline(incoming)) return false;
    const size_t bytes = incoming ? kvobj_size(incoming) : 0;
    if (__builtin_expect(maxmemory_enabled_, false) && incoming) {
        if (!admit_memory(
                protected_key,
                [&](ViewCharge charge) {
                    // A candidate on its own says nothing about what it displaces: it is charged whole.
                    size_t wanted;
                    if (pass) return pass->charged_with(charge, bytes);
                    return __builtin_add_overflow(accounted_bytes(charge), bytes, &wanted)
                               ? SIZE_MAX
                               : wanted;
                },
                pass)) {
            atomic_unprepare_deadline(incoming);
            if (over_budget) *over_budget = true;
            return false;
        }
        hold_prepared_deadline(incoming, true);
    }
    atomic_version_bytes_ += bytes;
    return true;
}

void atomic_unadmit(const KvObj* incoming) {
    atomic_unprepare_deadline(incoming);
    if (incoming) atomic_gauge_sub(kvobj_size(incoming));
}

void* atomic_acquire_value_block(size_t allocation) {
    allocation = good_size(allocation);
    if (!atomic_ensure_pending()) return nullptr;
    const uint32_t cls = atomic_pool_class(allocation);
    if (cls < AtomicPendingState::kPoolClasses) {
        auto& size = storesize_state()->spare_values[cls];
        ++size.asked;
        if (void* block = atomic_take_spare_value(cls)) {
            if (size.bytes != allocation) std::abort();
            // An MSET takes one for each key. The next one is asked for while this one is filled.
            if (size.held) {
                const char* const next =
                    static_cast<const char*>(atomic_pending_->free_values[cls][size.held - 1]);
                for (size_t at = 0; at < std::min<size_t>(allocation, kValueHint); at += 64)
                    __builtin_prefetch(next + at, 1, 3);
            }
            return block;
        }
    }
    return alloc_raw(allocation);
}

void atomic_discard_value(KvObj* value) {
    if (!atomic_recycle_value(value)) kvobj_free(value);
}

bool atomic_prepare_plain(Slice key, uint64_t hash, uint64_t origin_conn_id, void*& opaque) {
    if (__builtin_expect(read_local_enabled_, false))
        return atomic_prepare_plain_read_local(key, hash, origin_conn_id, opaque);
    opaque = nullptr;
    if (!atomic_ensure_pending()) return false;
    AtomicEntry* entry = atomic_alloc_entry(1, key.n);
    if (!entry) return false;
    entry->capacity = 1;
    entry->key_len = key.n;
    entry->key_ns = key.ns;
    entry->plain_hash = hash;
    entry->origin_conn_id = origin_conn_id;
    entry->membership = atomic_membership_bit(hash);
    if (key.n) std::memcpy(entry->plain_key_data(), key.p, key.n);
    opaque = entry;
    return true;
}

// EXEC's heterogeneous owner work uses copied-key entries rather than ScatterState key spans,
// but otherwise participates in the identical MVCC list.  Every entry points at the one
// transaction epoch, so publishing that single ticket makes all owners visible together.
bool atomic_prepare_transaction(Slice key, uint64_t hash, uint64_t origin_conn_id,
                                std::atomic<uint64_t>* group_epoch,
                                std::atomic<uint32_t>* group_refs, std::atomic<bool>* group_aborted,
                                uint32_t* owner_refs, void*& opaque) {
    if (__builtin_expect(read_local_enabled_, false))
        return atomic_prepare_transaction_read_local(key, hash, origin_conn_id, group_epoch,
                                                     group_refs, group_aborted, owner_refs, opaque);
    opaque = nullptr;
    if (!atomic_ensure_pending()) return false;
    AtomicEntry* entry = atomic_alloc_entry(1, key.n);
    if (!entry) return false;
    entry->capacity = 1;
    entry->key_len = key.n;
    entry->key_ns = key.ns;
    entry->plain_hash = hash;
    entry->origin_conn_id = origin_conn_id;
    entry->group_epoch = group_epoch;
    entry->group_refs = group_refs;
    entry->group_aborted = group_aborted;
    entry->owner_refs = owner_refs;
    entry->membership = atomic_membership_bit(hash);
    if (key.n) std::memcpy(entry->plain_key_data(), key.p, key.n);
    opaque = entry;
    return true;
}

void atomic_discard_plain(void*& opaque) { atomic_discard_group(opaque); }

KvObj* atomic_install_plain(uint64_t hash, Slice key, void*& opaque, KvObj*& value,
                            uint64_t epoch) {
#if TOMO_STRICT_BUILD
    order::assert_install("plain candidate install");
#endif
    auto* entry = static_cast<AtomicEntry*>(opaque);
    opaque = nullptr;
    if (!entry || !entry->plain() || entry->key_len != key.n ||
        !Slice(entry->plain_key_data(), entry->key_len, entry->key_ns).key_eq(key))
        std::abort();
    if (entry->plain_hash != hash) std::abort();
    if (__builtin_expect(maxmemory_enabled_, false) && value) install_meta(hash, value);
    KvObj* old = atomic_exchange_physical(hash, key, value);
    entry->parked()[0] = old;
    if (entry->foreign_read_unsafe_published) read_local_exchanged(*entry);
    entry->epoch = epoch;
    entry->count = 1;
    if (old) atomic_version_bytes_ += kvobj_size(old);
    if (value) atomic_gauge_sub(kvobj_size(value));
    value = nullptr;
    atomic_link_entry(*entry);
    atomic_read_epoch_ = epoch;
    return old;
}

KvObj* atomic_install_transaction(uint64_t hash, Slice key, void*& opaque, KvObj*& value) {
#if TOMO_STRICT_BUILD
    order::assert_install("transaction candidate install");
#endif
    auto* entry = static_cast<AtomicEntry*>(opaque);
    opaque = nullptr;
    if (!entry || !entry->plain() || !entry->group_epoch || entry->key_len != key.n ||
        !Slice(entry->plain_key_data(), entry->key_len, entry->key_ns).key_eq(key))
        std::abort();
    if (__builtin_expect(maxmemory_enabled_, false) && value) install_meta(hash, value);
    KvObj* old = atomic_exchange_physical(hash, key, value);
    entry->parked()[0] = old;
    if (entry->foreign_read_unsafe_published) read_local_exchanged(*entry);
    entry->count = 1;
    if (old) atomic_version_bytes_ += kvobj_size(old);
    if (value) atomic_gauge_sub(kvobj_size(value));
    value = nullptr;
    atomic_link_entry(*entry);
    return old;
}

void atomic_finish_plain() {
    atomic_read_epoch_ = UINT64_MAX;
    atomic_read_origin_conn_id_ = 0;
}

// `waits`: whether what it found is a version that waits beside the table.
KvObj* atomic_resolve(uint64_t hash, Slice key, uint64_t snapshot, bool* waits = nullptr) {
#if TOMO_STRICT_BUILD
    strict_mark_lookup(hash);
#endif
    const AtomicResolved found = atomic_resolve_internal(hash, key, snapshot, true);
#if TOMO_STRICT_BUILD
    order::observe_read(this, hash, key, found.value, snapshot, order::resolved_ticket,
                        strict_key_mark(hash));
#endif
    if (waits) *waits = !found.physical;
    return found.value;
}

// The lookup of a read while versions are pending. find() comes here, and a scatter owner that has asked
// atomic_has_records() once before its per-key read loop. Like find() it must not retire a rehash table.
KvObj* atomic_find_tracked(uint64_t hash, Slice key) {
    bool waits = false;
    KvObj* const found = atomic_resolve(hash, key, atomic_read_epoch_, &waits);
    if (__builtin_expect(maxmemory_enabled_, false) && found) {
        // The score of a key stands in its object in the table (scored).
        KvObj* const in_table = waits ? atomic_find_physical(hash, key) : found;
        if (in_table) touch(in_table);
    }
    return found;
}

// Table walkers see one physical pointer per slot, while atomic tombstones may be pending-only.
// Filter physical keys through the same epoch resolver and then enumerate only visible entry
// keys that have no physical representative; callers can combine the two streams
// without a duplicate set or per-key allocation.
bool atomic_physical_key_visible(uint64_t hash, Slice key, uint64_t snapshot) {
    return !atomic_key_pending(hash, key) || atomic_resolve(hash, key, snapshot) != nullptr;
}

// Does the table hold a physical slot for this key, ignoring every pending version? This is
// exactly the question the conditional movers' NX validator asks when the destination carries
// a foreign undecided record: a physical candidate means the reservation may still materialize
// and validation must be re-run once that group decides. Probe the two tables by key instead
// of walking every resident object.
bool atomic_has_physical(uint64_t hash, Slice key) const {
    return atomic_find_physical(hash, key) != nullptr;
}

#if TOMO_STRICT_BUILD
// STRICT11INFO: the distinct keys of the pending list in O(occurrences). The former walk (kept
// below as atomic_unique_pairwise) compared every occurrence with every later record: quadratic in
// the list length. A loaded strict owner's census (INFO keyspace, DBSIZE, RANDOMKEY, KEYS and SCAN
// side keys, FLUSH tombstones) ran for tens of seconds once its list held ~10^5 occurrences, and
// the census's registered cut kept every list growing meanwhile.
// Same reports in the same order: an occurrence is reported iff no LATER occurrence of its key
// (full hash and key bytes) sits in a record whose membership word holds the key's bit (the former
// rule; a record's membership holds the bit of every key it names, so each key is reported once, at
// its last occurrence), in list order. Pass 0 counts the occurrences `want` accepts (SCAN's cursor
// range; every occurrence of a key has its hash); pass 1 records, per distinct key, the ordinal of
// its last masked-in occurrence (owner-local open addressing on the full hash, keys compared by
// bytes); pass 2 reports. Up to 32 occurrences the table lives on the stack; without memory for a
// larger one the pairwise walk runs (same reports, former cost). Owner thread; reads the list only.
struct AtomicUniqueSlot {
    uint64_t hash;
    const AtomicEntry* entry;  // the key's first occurrence (key bytes); nullptr: free slot
    uint32_t index;
    uint32_t last;  // 1 + ordinal of the key's last masked-in occurrence; 0: none
};
template <typename Want, typename Fn>
void atomic_unique_pairwise(Want&& want, Fn&& fn) {
    if (!atomic_pending_) return;
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        for (uint32_t i = 0; i < entry->count; i++) {
            const uint64_t hash = atomic_entry_hash(*entry, i);
            if (!want(hash)) continue;
            const Slice key = atomic_entry_key(*entry, i);
            bool later = false;
            for (AtomicEntry* scan = entry; scan && !later; scan = scan->next) {
                const uint32_t first = scan == entry ? i + 1 : 0;
                if (!(scan->membership & atomic_membership_bit(hash))) continue;
                for (uint32_t j = first; j < scan->count; j++)
                    if (atomic_entry_hash(*scan, j) == hash &&
                        atomic_entry_key(*scan, j).key_eq(key)) {
                        later = true;
                        break;
                    }
            }
            if (!later) fn(hash, key);
        }
    }
}
template <typename Want, typename Fn>
void atomic_unique_occurrences(Want&& want, Fn&& fn) {
#ifdef TOMO_STRICT11INFO_NC_PAIRWISE
    return atomic_unique_pairwise(want, fn);  // negative-control: the former quadratic walk
#endif
    if (!atomic_pending_) return;
    uint64_t wanted = 0;
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next)
        for (uint32_t i = 0; i < entry->count; i++) wanted += want(atomic_entry_hash(*entry, i));
    if (!wanted) return;
    constexpr size_t kInlineSlots = 64;
    unsigned bits = 4;
    while ((uint64_t{1} << bits) < 2 * wanted && bits < 40) ++bits;
    const size_t capacity = size_t{1} << bits;
    AtomicUniqueSlot inline_slots[kInlineSlots];
    uint32_t inline_slot_of[kInlineSlots / 2];
    std::unique_ptr<AtomicUniqueSlot[]> heap_slots;
    std::unique_ptr<uint32_t[]> heap_slot_of;
    AtomicUniqueSlot* slots = inline_slots;
    uint32_t* slot_of = inline_slot_of;
    if (capacity > kInlineSlots) {
        if (wanted >= (uint64_t{1} << 31)) return atomic_unique_pairwise(want, fn);
        heap_slots.reset(new (std::nothrow) AtomicUniqueSlot[capacity]);
        heap_slot_of.reset(new (std::nothrow) uint32_t[wanted]);
        if (!heap_slots || !heap_slot_of) return atomic_unique_pairwise(want, fn);
        slots = heap_slots.get();
        slot_of = heap_slot_of.get();
    }
    for (size_t s = 0; s < capacity; ++s) slots[s].entry = nullptr;
    const size_t mask = capacity - 1;
    uint32_t ordinal = 0;
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        for (uint32_t i = 0; i < entry->count; i++) {
            const uint64_t hash = atomic_entry_hash(*entry, i);
            if (!want(hash)) continue;
            const Slice key = atomic_entry_key(*entry, i);
            size_t s = static_cast<size_t>((hash * 0x9e3779b97f4a7c15ULL) >> (64 - bits));
            while (slots[s].entry &&
                   (slots[s].hash != hash ||
                    !atomic_entry_key(*slots[s].entry, slots[s].index).key_eq(key)))
                s = (s + 1) & mask;
            if (!slots[s].entry) slots[s] = AtomicUniqueSlot{hash, entry, i, 0};
            if (entry->membership & atomic_membership_bit(hash)) slots[s].last = ordinal + 1;
            slot_of[ordinal++] = static_cast<uint32_t>(s);
        }
    }
    ordinal = 0;
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        for (uint32_t i = 0; i < entry->count; i++) {
            const uint64_t hash = atomic_entry_hash(*entry, i);
            if (!want(hash)) continue;
            const uint32_t at = ordinal++;
            if (at + 1 >= slots[slot_of[at]].last) fn(hash, atomic_entry_key(*entry, i));
        }
    }
}
#endif

template <typename Fn>
void atomic_for_each_side_key(uint64_t snapshot, Fn&& fn) {
    if (!atomic_pending_) return;
    atomic_for_each_unique_key([&](uint64_t hash, Slice key) {
        if (!atomic_find_physical(hash, key) && atomic_resolve(hash, key, snapshot)) fn(key);
    });
}

// STRICT11INFO: the record part of a census at `snapshot`, for callers that take the physical part
// from the table's counters (size(), expire_count(), field_expire_count()) instead of walking it.
// The census walks (multidb_size, multi_database_stats) count every physical key no record names
// as its physical object (elapsed or not), every record-named key as its version visible at the
// cut, and add the record-only keys (atomic_for_each_side_key). So the census equals the physical
// census, minus `drop(physical)` for the physical object of every distinct record-named key, plus
// `keep(visible)` for its visible version, whenever no namespace-range record (FLUSH) is linked
// (a range record names no key: it changes what every physical key resolves to). O(occurrences).
// Returns false, calling nothing, when a range record is linked: the caller walks the table.
template <typename Drop, typename Keep>
bool atomic_census_records(uint64_t snapshot, Drop&& drop, Keep&& keep) {
    if (atomic_pending_ && atomic_pending_->live && atomic_pending_->ranges) return false;
    atomic_for_each_unique_key([&](uint64_t hash, Slice key) {
        if (KvObj* physical = atomic_find_physical(hash, key)) drop(physical);
        if (KvObj* visible = atomic_resolve(hash, key, snapshot)) keep(visible);
    });
    return true;
}

// STRICTFIX8. The table slot is not a version: an atomic install exchanges its pending version
// into the slot (atomic_install_group/_transaction -> atomic_exchange_physical) before the unit is
// decided and, in strict mode, before M covers its ticket; a pending erase empties the slot while
// the cut still sees the predecessor. The two readers that answered from the slot, SCAN and
// MEMORY USAGE, resolve through these instead, at the store's read context (atomic_read_epoch_
// and atomic_read_origin_conn_id_: the cut and connection every other read of the command uses).
// Callers reach them only while the store has records, so a store without records keeps its
// former path unchanged.
//
// A physical candidate's reported object: the candidate itself when no record names its key,
// else the version visible at the cut (nullptr: invisible at the cut, or elapsed). KEYS, DBSIZE
// and RANDOMKEY filter the same way (atomic_physical_key_visible).
[[gnu::noinline]] const KvObj* atomic_scan_visible(KvObj* object) {
    const Slice key = object->key();
    const uint64_t hash = hash_key(key);
    if (!atomic_key_pending(hash, key)) return object;
    return atomic_resolve(hash, key, atomic_read_epoch_);
}

// MEMORY USAGE: the resident object for a key no record names (elapsed but unreaped included, as
// Redis reports it), else the version visible at the cut. The one difference from the slot answer
// for a versioned key: its visible version, when elapsed, reports no bytes (the resolver applies
// the expiry filter), as GET does at that instant.
[[gnu::noinline]] KvObj* atomic_resident_visible(uint64_t hash, Slice key) {
    if (atomic_has_records() && atomic_key_pending(hash, key))
        return atomic_resolve(hash, key, atomic_read_epoch_);
    KvObj* const object = find_resident(hash, key);
#if TOMO_STRICT_BUILD
    strict_observe(hash, key, object);
#endif
    return object;
}

// SCAN's record-only keys: visible at the read context and without a table slot (a pending erase).
// FlatStore::scan visits homes in bit-reversed order and a key's home in a table of any size is
// the low bits of its mixed hash, so for every table size the walk met, the step that walked from
// cursor `from` to cursor `to` (0: through the end of the walk) visited exactly the homes whose
// bit-reversed index lies in [reverse(from & mask), reverse(to)), i.e. the keys whose bit-reversed
// mixed hash lies there (both bounds are multiples of the table's home granularity). Consecutive
// steps partition the reversed space (a shrink between steps can only lower the next lower bound:
// duplicates, never gaps), so a record-only key is reported by the step that visits its home, as
// a physical key is. The range filter precedes the duplicate walk; each key is reported once, at
// its last occurrence (atomic_for_each_unique_key's rule).
template <typename Fn>
void atomic_scan_side_keys(uint64_t from, uint64_t to, Fn&& fn) {
    if (!atomic_pending_ || !atomic_pending_->live) return;
    uint64_t mask = mask_[0];
    if (rehashing() && mask_[1] > mask) mask = mask_[1];
    atomic_side_keys_between(scan_cursor_reverse_bits(from & mask), to, atomic_read_epoch_, fn);
}
template <typename Fn>
void atomic_side_keys_between(uint64_t low, uint64_t to, uint64_t cut, Fn&& fn) {
    const uint64_t high = scan_cursor_reverse_bits(to);
    atomic_side_keys_if([&](uint64_t hash) {
        const uint64_t at = scan_cursor_reverse_bits(mix64(hash));
        return at >= low && (!to || at < high);
    }, cut, fn);
}
template <typename Want, typename Fn>
void atomic_side_keys_if(Want&& want, uint64_t cut, Fn&& fn) {
#if TOMO_STRICT_BUILD
    // STRICT11INFO: the step's range, then the linear duplicate rule (atomic_unique_occurrences).
    atomic_unique_occurrences(want,
        [&](uint64_t hash, Slice key) {
            if (!atomic_find_physical(hash, key) && atomic_resolve(hash, key, cut)) fn(key);
        });
#else
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        for (uint32_t i = 0; i < entry->count; i++) {
            const uint64_t hash = atomic_entry_hash(*entry, i);
            if (!want(hash)) continue;
            const Slice key = atomic_entry_key(*entry, i);
            bool later = false;
            for (AtomicEntry* scan = entry; scan && !later; scan = scan->next) {
                const uint32_t first = scan == entry ? i + 1 : 0;
                if (!(scan->membership & atomic_membership_bit(hash))) continue;
                for (uint32_t j = first; j < scan->count; j++)
                    if (atomic_entry_hash(*scan, j) == hash &&
                        atomic_entry_key(*scan, j).key_eq(key)) {
                        later = true;
                        break;
                    }
            }
            if (!later && !atomic_find_physical(hash, key) && atomic_resolve(hash, key, cut))
                fn(key);
        }
    }
#endif
}

// One step of a walk that names every key visible at `cut` exactly once, for the readers that promise
// that (KEYS, the census of RANDOMKEY). Between two steps a key can leave the table or come into it, and
// the table can grow or shrink. So a key belongs to the step that passes its place, whether it is in the
// table then or only in a record, and to no other. 0: the walk is over.
template <typename Fn>
uint64_t atomic_name_keys(uint8_t physical, uint64_t from, uint32_t count, uint64_t cut,
                          uint64_t* progress, Fn&& fn) {
    const uint64_t low = scan_cursor_reverse_bits(from);
    const uint64_t to = scan_database(
        physical, from, count,
        [&](KvObj* object) {
            const Slice key = object->key();
            const uint64_t hash = hash_key(key);
            if (key.ns == physical && scan_cursor_reverse_bits(mix64(hash)) >= low &&
                atomic_physical_key_visible(hash, key, cut))
                fn(key);
        },
        true, progress);
    if (atomic_pending_ && atomic_pending_->live)
        atomic_side_keys_between(low, to, cut, [&](Slice key) {
            if (key.ns == physical) fn(key);
        });
    return to;
}

#include "flatstore_walk.inc"

uint64_t atomic_resolved_size(uint64_t snapshot) {
    int64_t logical = size();
    if (!atomic_pending_) return static_cast<uint64_t>(logical);
    if (atomic_pending_->ranges) return atomic_flush_resolved_size(snapshot);
    atomic_for_each_unique_key([&](uint64_t hash, Slice key) {
        const bool physical = atomic_find_physical(hash, key) != nullptr;
        const bool visible = atomic_resolve(hash, key, snapshot) != nullptr;
        logical += static_cast<int64_t>(visible) - static_cast<int64_t>(physical);
    });
    return logical < 0 ? 0 : static_cast<uint64_t>(logical);
}

// Promotion is task-scoped: prove that any key in the owner span still has a record with one
// membership-filtered list walk, then let the key-agnostic collapse reclaim its whole eligible
// prefix once. The entry teardown below remains the sole place that closes B+ filter cells.
template <typename KeyAt>
bool atomic_promote_keys(uint32_t count, uint64_t membership, uint64_t floor,
                         uint64_t cleanup_cutoff, KeyAt&& key_at) {
    if (!count || !atomic_pending_ || !atomic_pending_->live) return false;
    // MKOPT3 item 1: the same predicate from the span's own chains. The walk below collapses iff
    // some record whose membership meets `membership` holds an occurrence whose bit is in
    // `membership` and whose hash and key equal a span key's; such an occurrence is a node of
    // that span key's chain. An empty mask (plain read groups) can meet no record.
    if (const AtomicKeyIndex* index = atomic_index_ready()) {
        if (!membership) return false;
        for (uint32_t j = 0; j < count; j++) {
            const auto [hash, key] = key_at(j);
            if (!(membership & atomic_membership_bit(hash))) continue;
            for (const AtomicIndexNode* node = index->chain(hash); node; node = node->next) {
#ifndef TOMO_MKOPT3_NC_INDEX_ANY_KEY
                if (node->hash != hash || !(node->entry->membership & membership) ||
                    !atomic_entry_key(*node->entry, node->index).key_eq(key))
                    continue;
#endif
                return atomic_collapse(floor, cleanup_cutoff);
            }
        }
        return false;
    }
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        if (!(entry->membership & membership)) continue;
        for (uint32_t i = 0; i < entry->count; i++) {
            const uint64_t hash = atomic_entry_hash(*entry, i);
            if (!(membership & atomic_membership_bit(hash))) continue;
            const Slice key = atomic_entry_key(*entry, i);
            for (uint32_t j = 0; j < count; j++) {
                const auto [candidate_hash, candidate_key] = key_at(j);
                if (candidate_hash == hash && candidate_key.key_eq(key))
                    return atomic_collapse(floor, cleanup_cutoff);
            }
        }
    }
    return false;
}

template <typename KeyAt>
bool atomic_promote_keys(uint32_t count, uint64_t floor, uint64_t cleanup_cutoff, KeyAt&& key_at) {
    uint64_t membership = 0;
    for (uint32_t i = 0; i < count; i++) membership |= atomic_membership_bit(key_at(i).first);
    return atomic_promote_keys(count, membership, floor, cleanup_cutoff,
                               std::forward<KeyAt>(key_at));
}

bool atomic_promote_key(uint64_t hash, Slice key, uint64_t floor, uint64_t cleanup_cutoff) {
    return atomic_promote_keys(1, atomic_membership_bit(hash), floor, cleanup_cutoff,
                               [&](uint32_t) { return std::pair<uint64_t, Slice>{hash, key}; });
}

uint32_t atomic_sweep(uint64_t floor, uint64_t cleanup_cutoff, uint32_t budget,
                      uint32_t* visits = nullptr) {
    if (!budget) return 0;
    uint32_t seen = 0;
    uint32_t work = atomic_collapse(floor, cleanup_cutoff, budget, &seen) ? 1 : 0;
    // What is left of the allowance goes to the records behind a head that has to stay.
    if (seen < budget && atomic_pending_ && atomic_pending_->live &&
        atomic_release_behind(floor, cleanup_cutoff, budget - seen, seen))
        work = 1;
    if (visits) *visits = seen;
    return work;
}

// Does the table show what the newest state reads, for every key? Not while a write is undecided,
// while a refused one has not taken back what it installed, or when a write was decided after a
// younger one that lies on top of it. A save copies the table: it marks only a settled one
// (SnapshotManager, owner_settled).
bool atomic_settled() {
    if (!atomic_pending_ || !atomic_pending_->live) return true;
    if (atomic_pending_->ranges) return false;  // a FLUSH is not through yet
    for (const AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        if (atomic_refused(*entry) || !atomic_epoch(*entry)) return false;
        for (uint32_t i = 0; i < entry->count; ++i)
            if (!atomic_resolve_internal(atomic_entry_hash(*entry, i), atomic_entry_key(*entry, i),
                                         UINT64_MAX, false)
                     .physical)
                return false;
    }
    return true;
}

// Owner-side logical clear for FLUSHALL/FLUSHDB through Shard::watch_flush (multi.inc), and the
// flush steps of DEBUG RELOAD/DEBUG LOADAOF (scatter_engine.inc). Cancel matching units, then
// prepare copied-key tombstones for tracked keys before drawing one ticket through the bound
// reserve/publish callback. Entries retain predecessors for registered scatter/transaction
// snapshots older than the clear's ticket until collapse; plain-read cuts do not constrain
// collapse. The subsequent physical clear can reclaim unrelated keys. Preserve the caller's
// read context. Allocation failure discards prepared entries and returns false, but prior
// unit cancellation is not rolled back; the caller may retry. Ticket binding is required
// when records exist. Armed preparation publishes exclusions before physical exchanges.
bool atomic_tombstone_all(int namespace_filter = -1) {
    if (atomic_pending_) {
        for (auto* entry = atomic_pending_->head; entry; entry = entry->next)
            for (uint32_t i = 0; i < entry->count; ++i)
                if (namespace_filter < 0 ||
                    atomic_entry_key(*entry, i).ns == unsigned(namespace_filter)) {
                    atomic_cancel_unit_record(*entry);
                    break;
                }
        for (auto* intent = atomic_pending_->script_intents; intent; intent = intent->next)
            if (intent->kind != 0 && (intent->kind == 2 || namespace_filter < 0 ||
                                      intent->key_ns == unsigned(namespace_filter)))
                atomic_cancel_unit_intent(*intent);
    }
    if (!atomic_pending_ || atomic_pending_->live == 0) return true;
    // Temporary owner-local preparation: owns copied key bytes and an unlinked entry handle.
    // The catch path discards handles; successful installation transfers them to the store.
    struct PreparedClear {
        uint64_t hash;
        std::string key;
        uint8_t ns;
        AtomicEntry* entry;
    };
    std::vector<PreparedClear> prepared;
    try {
        uint32_t count = 0;
        atomic_for_each_unique_key([&](uint64_t, Slice) { count++; });
        prepared.reserve(count);
        atomic_for_each_unique_key([&](uint64_t hash, Slice key) {
            if (namespace_filter >= 0 && key.ns != unsigned(namespace_filter)) return;
            PreparedClear item{hash, std::string(key.p, key.n), static_cast<uint8_t>(key.ns),
                               nullptr};
            void* opaque = nullptr;
            if (!atomic_prepare_plain(key, hash, 0, opaque)) throw std::bad_alloc();
            item.entry = static_cast<AtomicEntry*>(opaque);
            prepared.push_back(std::move(item));
        });
    } catch (const std::bad_alloc&) {
        for (PreparedClear& item : prepared) {
            void* discard = item.entry;
            atomic_discard_plain(discard);
        }
        return false;
    }

    // atomic_install_plain selects the newly installed version as the read cut so its usual
    // begin_plain_version caller can read the clone in the following handler. FLUSH has no
    // such handler and can run with an unbound context: leaving its ticket installed would
    // hide newer same-connection groups from later unbound chain reads (direct RENAME's
    // source lookup and a MULTI child's pop hop). Save and restore both cut and origin.
    const uint64_t saved_epoch = atomic_read_epoch_;
    const uint64_t saved_origin = atomic_read_origin_conn_id_;
    const uint64_t ticket = atomic_ticket_fn_(atomic_ticket_ctx_);
    for (PreparedClear& item : prepared) {
        Slice key(item.key.data(), static_cast<uint32_t>(item.key.size()), item.ns);
        void* opaque = item.entry;
        KvObj* tombstone = nullptr;
        atomic_install_plain(item.hash, key, opaque, tombstone, ticket);
    }
    atomic_read_epoch_ = saved_epoch;
    atomic_read_origin_conn_id_ = saved_origin;
    return true;
}

private:
void atomic_discard_group_read_local(void*& opaque) {
    auto* entry = static_cast<AtomicEntry*>(opaque);
    if (!entry) return;
    if (entry->linked || entry->count) std::abort();
    read_local_pending_unpublish(*entry);
    atomic_free_entry_read_local(entry);
    opaque = nullptr;
}

void* atomic_prepare_group_read_local(ScatterState* group, uint32_t begin, uint32_t capacity,
                                      std::atomic<uint64_t>* group_epoch,
                                      std::atomic<uint32_t>* group_refs,
                                      std::atomic<bool>* group_aborted, uint64_t origin_conn_id,
                                      uint32_t* owner_refs, uint64_t membership, bool copy_keys,
                                      uint64_t key_bytes) {
    if (!capacity || !atomic_ensure_pending()) return nullptr;
    if (copy_keys && key_bytes > UINT32_MAX) return nullptr;
    const uint64_t words =
        static_cast<uint64_t>(capacity) * (copy_keys ? sizeof(uint32_t) : sizeof(uint64_t));
    if (key_bytes > UINT64_MAX - words) return nullptr;
    AtomicEntry* entry = atomic_alloc_entry(capacity, words + key_bytes);
    if (!entry) return nullptr;
    entry->group = group;
    entry->group_epoch = group_epoch;
    entry->group_refs = group_refs;
    entry->group_aborted = group_aborted;
    entry->origin_conn_id = origin_conn_id;
    entry->owner_refs = owner_refs;
    entry->begin = begin;
    entry->capacity = capacity;
    entry->membership = membership;
    entry->copied_group_keys = copy_keys;
    if (copy_keys)
        entry->key_len = static_cast<uint32_t>(key_bytes);
    else
        std::fill_n(entry->seen(), capacity, 0);
    // Publish every key occurrence before returning the prepared handle: no caller can perform
    // a physical exchange until an acquiring read-local probe can see its filter cell.
    read_local_pending_publish(*entry);
    return entry;
}

bool atomic_prepare_capacity_read_local(uint32_t additional) {
    return make_slots(additional, (uint64_t{additional} + 1) * kRehashSlotsPerOp, false);
}

void set_slot_promises(uint32_t count) {
    static_assert(
        offsetof(FlatStore, reader_owner_gap_) - offsetof(FlatStore, read_local_enabled_) >= 64,
        "a promise must not share a cache line with the reader topology");
    std::memcpy(reader_owner_gap_, &count, sizeof(count));
}
void return_slot_promises(uint32_t slots, size_t slot_bytes) {
    atomic_gauge_sub(slot_bytes);
    const uint32_t left = slot_promises() - slots;
    set_slot_promises(left);
    // An eviction inside the pass could not start a shrink, and a grouped delete never asks.
    if (!left) maybe_start_shrink();
}

// Occupied words a table of `cap` slots may hold: the largest count below kLoadPct percent.
// It stays under cap - 1, so a probe always reaches an EMPTY word.
static constexpr uint64_t load_limit(uint64_t cap) { return (cap * kLoadPct - 1) / 100; }
// Slots of table 0 that are free for new keys after every owed one: live and dead words,
// keys still to come from table 1, and promises. A dead word frees its slot only in a rebuild.
int64_t slot_room() const {
    return static_cast<int64_t>(load_limit(cap_[0])) - live_[0] - tombs_[0] - live_[1] -
           slot_promises();
}
// The least room at which one new key never owes more than the two steps that an atomic pass
// of one key already moves.
static constexpr uint64_t migration_share(uint64_t old_slots) {
    return (old_slots + 2 * kRehashSlotsPerOp - 1) / (2 * kRehashSlotsPerOp);
}
// Old slots `keys` new keys must examine before they take slots. With room F and S slots left,
// ceil(S / F) each leaves S' <= ceil(S / F) * (F - keys): migration ends before room does.
uint64_t slot_debt(uint32_t keys) const {
    if (!keys || !rehashing() || snapshot_active_) return 0;
    const uint64_t left =
        cap_[1] - rehash_pos_ + (copying() ? cap_[0] - storesize_state()->copy.pos : 0);
    const int64_t room = slot_room();
    if (room < static_cast<int64_t>(keys)) return left;
    return std::min(left, keys * ((left + room - 1) / room));
}
bool make_slots(uint32_t keys, uint64_t pace, bool ordinary);
bool make_prepared_slots(uint32_t keys);
bool make_capture_slots(uint32_t keys);
bool rebuild_current(uint64_t cap);
void evacuate(uint64_t slots);
void rehash_slots(uint32_t slots);
bool atomic_prepare_plain_read_local(Slice key, uint64_t hash, uint64_t origin_conn_id,
                                     void*& opaque) {
    opaque = nullptr;
    if (!atomic_ensure_pending()) return false;
    AtomicEntry* entry = atomic_alloc_entry(1, key.n);
    if (!entry) return false;
    entry->capacity = 1;
    entry->key_len = key.n;
    entry->key_ns = key.ns;
    entry->plain_hash = hash;
    entry->origin_conn_id = origin_conn_id;
    entry->membership = atomic_membership_bit(hash);
    if (key.n) std::memcpy(entry->plain_key_data(), key.p, key.n);
    read_local_pending_publish(*entry);
    opaque = entry;
    return true;
}

bool atomic_prepare_transaction_read_local(Slice key, uint64_t hash, uint64_t origin_conn_id,
                                           std::atomic<uint64_t>* group_epoch,
                                           std::atomic<uint32_t>* group_refs,
                                           std::atomic<bool>* group_aborted, uint32_t* owner_refs,
                                           void*& opaque) {
    opaque = nullptr;
    if (!atomic_ensure_pending()) return false;
    AtomicEntry* entry = atomic_alloc_entry(1, key.n);
    if (!entry) return false;
    entry->capacity = 1;
    entry->key_len = key.n;
    entry->key_ns = key.ns;
    entry->plain_hash = hash;
    entry->origin_conn_id = origin_conn_id;
    entry->group_epoch = group_epoch;
    entry->group_refs = group_refs;
    entry->group_aborted = group_aborted;
    entry->owner_refs = owner_refs;
    entry->membership = atomic_membership_bit(hash);
    if (key.n) std::memcpy(entry->plain_key_data(), key.p, key.n);
    read_local_pending_publish(*entry);
    opaque = entry;
    return true;
}

bool atomic_ensure_pending() {
    if (atomic_pending_) return true;
    atomic_pending_ = new (std::nothrow) AtomicPendingState;
    return atomic_pending_ != nullptr;
}

ReadLocalStoreState* read_local_store_state() {
    return atomic_pending_ && atomic_pending_->read_local_extended
               ? reinterpret_cast<ReadLocalStoreState*>(atomic_pending_)
               : nullptr;
}

const ReadLocalStoreState* read_local_store_state() const {
    return atomic_pending_ && atomic_pending_->read_local_extended
               ? reinterpret_cast<const ReadLocalStoreState*>(atomic_pending_)
               : nullptr;
}

ReadLocalStoreState& read_local_store_state_required() {
    ReadLocalStoreState* state = read_local_store_state();
    if (!state) std::abort();
    return *state;
}

// Owner hot path under the boot latch. configure_read_local() sets read_local_enabled_ only
// after proving the extended state exists (it aborts otherwise), the pointer never changes
// while armed, and ~FlatStore clears the latch before freeing it. A caller that holds the
// latch therefore needs neither the null test nor the shape byte at sidecar offset 1316 --
// a line the per-write path otherwise never touches.
ReadLocalStoreState& read_local_store_state_armed() {
    return *reinterpret_cast<ReadLocalStoreState*>(atomic_pending_);
}

const ReadLocalStoreState& read_local_store_state_armed() const {
    return *reinterpret_cast<const ReadLocalStoreState*>(atomic_pending_);
}

const ReadLocalStoreState& read_local_store_state_required() const {
    const ReadLocalStoreState* state = read_local_store_state();
    if (!state) std::abort();
    return *state;
}

bool ensure_read_local_store_state() {
    if (read_local_store_state()) return true;
    ReadLocalStoreState* extended = new (std::nothrow) ReadLocalStoreState;
    if (!extended) return false;
    if (atomic_pending_) {
        if (atomic_pending_->live || atomic_pending_->script_intent_count) std::abort();
        extended->atomic = *atomic_pending_;
        delete atomic_pending_;
    }
    extended->atomic.read_local_extended = true;
    atomic_pending_ = &extended->atomic;
    return true;
}

AtomicEntry* atomic_alloc_entry(uint32_t capacity, uint64_t tail_bytes) {
    const uint64_t request64 =
        sizeof(AtomicEntry) + static_cast<uint64_t>(capacity) * sizeof(KvObj*) + tail_bytes;
    if (request64 > std::numeric_limits<size_t>::max()) return nullptr;
    const size_t request = static_cast<size_t>(request64);
    const size_t allocation = good_size(request);
    const uint32_t cls = atomic_pool_class(allocation);
    AtomicEntry* entry = nullptr;
    if (cls < AtomicPendingState::kPoolClasses) {
        ++storesize_state()->spare_entries[cls].asked;
        entry = atomic_take_spare_entry(cls);
    }
    if (entry) {
        *entry = AtomicEntry{};
    } else {
        void* memory = alloc_raw(allocation);
        if (!memory) return nullptr;
        entry = new (memory) AtomicEntry;
    }
    entry->allocation = allocation;
    storesize_state()->metadata_bytes += allocation;
    return entry;
}

void atomic_free_entry(AtomicEntry* entry) {
    if (!entry) return;
    if (entry->foreign_read_unsafe_published) std::abort();
    const size_t allocation = entry->allocation;
    storesize_state()->metadata_bytes -= allocation;
    if (entry->plain_command() && entry->writers) {
        storesize_state()->metadata_bytes -= entry->writers->ids.capacity() * sizeof(uint64_t);
        delete std::exchange(entry->writers, nullptr);
    }
    const uint32_t cls = atomic_pool_class(allocation);
    auto* const size =
        cls < AtomicPendingState::kPoolClasses ? &storesize_state()->spare_entries[cls] : nullptr;
    if (atomic_pending_ && size && size->held < size->wanted() &&
        (!maxmemory_enabled_ ||
         atomic_pending_->cached_entry_bytes + allocation <= storesize_state()->spare_room)) {
        entry->pool_next = atomic_pending_->free_entries[cls];
        atomic_pending_->free_entries[cls] = entry;
        ++size->held;
        atomic_pending_->cached_entries++;
        atomic_pending_->cached_entry_bytes += allocation;
    } else {
        free_sized(entry, allocation);
    }
}

void atomic_free_entry_read_local(AtomicEntry* entry) {
    // Filter closure is deliberately separate: grouped key hashes live in ScatterState and
    // must be consumed before its last owner pin is decremented.
    if (entry && entry->foreign_read_unsafe_published) std::abort();
    atomic_free_entry(entry);
}

void atomic_destroy_pending() {
    if (!atomic_pending_) return;
    // Only shutdown reaches this destructor, after all workers have joined.
    // A stopped EXEC may still own read intents although its value records
    // have just been rolled back. Release those cold nodes before the
    // empty-list check; PIN accounting remains independent.
    atomic_remove_unit_intents([](const UnitRef& ref) {
        auto& intent =
            *const_cast<AtomicScriptIntent*>(reinterpret_cast<const AtomicScriptIntent*>(&ref + 1));
        atomic_shutdown_unit_intent(intent);
        return true;
    });
#if TOMO_STRICT_BUILD
    atomic_pending_->script_intent_count &= ~AtomicPendingState::kReadsKept;
#else
    if (KeptReads* kept = atomic_kept_reads()) {  // and the reads of a stopped EXEC
        storesize_state()->metadata_bytes -= good_size(sizeof(KeptReads));
        atomic_pending_->script_intent_count &= ~AtomicPendingState::kReadsKept;
        delete kept;
        atomic_forget_holders();
    }
    delete atomic_looks();
#endif
    if (atomic_pending_->live || atomic_pending_->script_intent_count) std::abort();
    const bool read_local_extended = atomic_pending_->read_local_extended;
    for (uint32_t cls = 0; cls < AtomicPendingState::kPoolClasses; cls++) {
        auto& size = storesize_state()->spare_values[cls];
        while (void* block = atomic_take_spare_value(cls)) free_sized(block, size.bytes);
        delete[] std::exchange(atomic_pending_->free_values[cls], nullptr);
        size.room = 0;
        while (AtomicEntry* entry = atomic_take_spare_entry(cls))
            free_sized(entry, entry->allocation);
    }
#if TOMO_STRICT_BUILD
    strict_marks_destroy();
#endif
    atomic_index_destroy();
    if (read_local_extended)
        delete reinterpret_cast<ReadLocalStoreState*>(atomic_pending_);
    else
        delete atomic_pending_;
    atomic_pending_ = nullptr;
}

// A prepared group has a key span but no installed hash yet. The read-local
// filter and the independent index audit always consult the original span.
uint64_t atomic_source_hash(const AtomicEntry& entry, uint32_t index) const {
    return entry.plain() ? entry.plain_hash
                         : xshard_atomic_key_hash(entry.group, entry.begin + index);
}
// Only for installed occurrences. Ranges have none and plain records have one.
uint64_t atomic_entry_hash(const AtomicEntry& entry, uint32_t index) const {
    return index ? atomic_source_hash(entry, index) : entry.plain_hash;
}

Slice atomic_entry_key(const AtomicEntry& entry, uint32_t index) const {
    if (entry.plain()) return Slice(entry.plain_key_data(), entry.key_len, entry.key_ns);
    if (!entry.copied_group_keys) return xshard_atomic_key_slice(entry.group, entry.begin + index);
    if (index >= entry.count) std::abort();
    const uint32_t* offsets = entry.group_key_offsets();
    const uint32_t begin = index ? offsets[index - 1] : 0;
    const uint32_t end = offsets[index];
    if (end < begin || end > entry.key_len) std::abort();
    return Slice(entry.group_key_data() + begin, end - begin, entry.key_ns);
}

// ---- MKOPT3 item 1: the per-key index of the pending list (AtomicKeyIndex, atomic_mvcc.h) ----
// Owner-only, like the list it indexes. Census word 0 holds the
// pointer; the boot conversion to the read-local sidecar copies the census words while no
// record is linked, and the index moves with its store on a shard transfer. The index is
// COMPLETE (every linked keyed occurrence has exactly one node) whenever it is valid: it starts
// (or restarts after an allocation failure) with a complete prefix, every link adds the
// record's nodes before the record is linked, and every collapse removes a record's nodes before
// the record's group pin can drop (its grouped keys live in the ScatterState, as for
// read_local_pending_unpublish). Range records (FLUSH) carry no key and get no node.
AtomicKeyIndex* atomic_index() const {
    return atomic_pending_ ? reinterpret_cast<AtomicKeyIndex*>(atomic_pending_->census_reserved[0])
                           : nullptr;
}
// The index a lookup may use instead of the list walk (nullptr: walk the list).
const AtomicKeyIndex* atomic_index_ready() const {
    const AtomicKeyIndex* index = atomic_index();
#ifdef TOMO_CORE_CONCURRENCY_TEST
    if (index && index->test_bypass) return nullptr;
#endif
#if TOMO_STRICT_BUILD
    return index && index->valid && index->buckets ? index : nullptr;
#else
    return index && index->valid && index->nodes ? index : nullptr;
#endif
}
AtomicIndexNode* atomic_index_take(AtomicKeyIndex& index) {
    if (!index.free) {
        auto* slab = new (std::nothrow) AtomicKeyIndex::Slab;
        if (!slab) return nullptr;
        slab->next = index.slabs;
        index.slabs = slab;
        for (uint32_t i = 0; i < AtomicKeyIndex::Slab::kNodes; ++i) {
            slab->nodes[i].next = index.free;
            index.free = &slab->nodes[i];
        }
    }
    AtomicIndexNode* node = index.free;
    index.free = node->next;
    return node;
}
void atomic_index_give(AtomicKeyIndex& index, AtomicIndexNode* node) {
    node->entry = nullptr;
    node->next = index.free;
    index.free = node;
}
// Doubles the bucket array (or allocates the first one). Every old chain is re-chained in order,
// so the nodes of one hash keep their relative order. false: no memory (the old array stays).
bool atomic_index_grow(AtomicKeyIndex& index) {
    const uint32_t bits = index.bits ? index.bits + 1 : AtomicKeyIndex::kInitialBits;
    if (bits > AtomicKeyIndex::kMaxBits) return false;
    auto* fresh = new (std::nothrow) AtomicKeyIndex::Bucket[size_t{1} << bits];
    if (!fresh) return false;
    AtomicKeyIndex::Bucket* old = index.buckets;
    const size_t old_count = old ? size_t{1} << index.bits : 0;
    index.buckets = fresh;
    index.bits = bits;
    for (size_t b = 0; b < old_count; ++b) {
        for (AtomicIndexNode* node = old[b].head; node;) {
            AtomicIndexNode* next = node->next;
            node->next = nullptr;
            AtomicKeyIndex::Bucket& to = fresh[index.bucket_of(node->hash)];
            node->prev = to.tail;
            if (to.tail)
                to.tail->next = node;
            else
                to.head = node;
            to.tail = node;
            node = next;
        }
    }
    delete[] old;
    return true;
}
// Returns every node to the free list (the list is empty: a restart, or a stale invalid index).
void atomic_index_clear(AtomicKeyIndex& index) {
    const size_t count = index.buckets ? size_t{1} << index.bits : 0;
    for (size_t b = 0; b < count; ++b) {
        for (AtomicIndexNode* node = index.buckets[b].head; node;) {
            AtomicIndexNode* next = node->next;
            atomic_index_give(index, node);
            node = next;
        }
        index.buckets[b] = AtomicKeyIndex::Bucket{};
    }
    index.nodes = 0;
}
// atomic_link_entry, BEFORE the record is linked (live counts the records already linked).
[[gnu::noinline]] void atomic_index_link(AtomicEntry& entry) {
    if (!entry.count) return;  // a range record carries no key
    AtomicKeyIndex* index = atomic_index();
    if (!index || !index->nodes || !atomic_pending_->live) {
        if (!index) {
            index = new (std::nothrow) AtomicKeyIndex;
            if (!index) return;
            atomic_pending_->census_reserved[0] = reinterpret_cast<uint64_t>(index);
        }
        if (!index->valid || index->nodes) atomic_index_clear(*index);
        index->valid = index->buckets != nullptr || atomic_index_grow(*index);
        // The default engine starts lazily. Backfill oldest first, including
        // grouped records, before exposing the first indexed link.
        for (auto* prior = atomic_pending_->head; prior && index->valid; prior = prior->next)
            if (prior->count) atomic_index_append(*index, *prior);
    }
    if (index->valid) atomic_index_append(*index, entry);
}
void atomic_index_append(AtomicKeyIndex& table, AtomicEntry& entry) {
    auto* index = &table;
    // STRICT10EFF item 4: the link below writes each key's bucket tail node (tail->next), a cold
    // line from an older record; warm every key's tail first so those misses overlap. A hint.
    if (entry.count > 1)
        for (uint32_t i = 0; i < entry.count; ++i)
            if (const AtomicIndexNode* tail =
                    index->buckets[index->bucket_of(atomic_entry_hash(entry, i))].tail)
                __builtin_prefetch(tail, 1, 3);
    for (uint32_t i = 0; i < entry.count; ++i) {
        AtomicIndexNode* node = atomic_index_take(*index);
        if (!node) {
            index->valid = false;  // incomplete from here on: lookups walk until the list empties
            return;
        }
        node->next = nullptr;
        node->entry = &entry;
        node->hash = atomic_entry_hash(entry, i);
        node->index = i;
        node->on_top = 0;
        node->origin_low = static_cast<uint32_t>(entry.origin_conn_id);
        AtomicKeyIndex::Bucket& bucket = index->buckets[index->bucket_of(node->hash)];
        node->prev = bucket.tail;
        if (bucket.tail)
            bucket.tail->next = node;
        else
            bucket.head = node;
        bucket.tail = node;
        ++index->nodes;
    }
    // A failed growth only lengthens the chains.
    // A single grouped link can publish thousands of keys at once.
    while (index->nodes > (uint64_t{2} << index->bits))
        if (!atomic_index_grow(*index)) break;
}
// The node of one name of a linked record. A sweep takes the oldest records, a refused write is one of the
// newest: so look from both ends.
static AtomicIndexNode* atomic_index_node(const AtomicKeyIndex::Bucket& bucket,
                                          const AtomicEntry& entry, uint32_t i) {
    const auto is = [&](const AtomicIndexNode* node) {
        return node->entry == &entry && node->index == i;
    };
    for (AtomicIndexNode *old = bucket.head, *young = bucket.tail; old && young;
         old = old->next, young = young->prev) {
        if (is(old)) return old;
        if (is(young)) return young;
    }
    std::abort();  // a valid index holds every linked occurrence
}
// Collapse, for each record it frees, before the record's group pin can drop.
[[gnu::noinline]] void atomic_index_unlink(const AtomicEntry& entry) {
    AtomicKeyIndex* index = atomic_index();
    if (!index || !index->valid || !index->nodes || !entry.count) return;
    for (uint32_t i = 0; i < entry.count; ++i) {
        AtomicKeyIndex::Bucket& bucket =
            index->buckets[index->bucket_of(atomic_entry_hash(entry, i))];
        AtomicIndexNode* node = atomic_index_node(bucket, entry, i);
        (node->prev ? node->prev->next : bucket.head) = node->next;
        (node->next ? node->next->prev : bucket.tail) = node->prev;
        atomic_index_give(*index, node);
        --index->nodes;
    }
}
void atomic_index_destroy() {
    AtomicKeyIndex* index = atomic_index();
    if (!index) return;
    delete[] index->buckets;
    while (index->slabs) {
        AtomicKeyIndex::Slab* next = index->slabs->next;
        delete index->slabs;
        index->slabs = next;
    }
    delete index->pins;
    delete index;
    atomic_pending_->census_reserved[0] = 0;
}
// Forced-check audit (atomic_index_audit, public): the index is complete and ordered, i.e.
// walking the list and walking each key's chain visit the same occurrences in the same order.
// Returns the occurrences checked, or UINT64_MAX on a mismatch.
uint64_t atomic_index_audit_impl() const {
    const AtomicKeyIndex* index = atomic_index_ready();
    if (!index || !atomic_pending_) return 0;
    uint64_t occurrences = 0;
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        for (uint32_t i = 0; i < entry->count; ++i) {
            ++occurrences;
            const uint64_t hash = atomic_source_hash(*entry, i);
            if (hash != atomic_entry_hash(*entry, i)) return UINT64_MAX;
            const Slice key = atomic_entry_key(*entry, i);
            // The k-th occurrence of this key in list order must be the k-th matching node.
            uint32_t rank = 0;
            for (AtomicEntry* scan = atomic_pending_->head; scan != entry->next; scan = scan->next)
                for (uint32_t j = 0; j < scan->count && !(scan == entry && j > i); ++j)
                    rank += atomic_source_hash(*scan, j) == hash &&
                            atomic_entry_key(*scan, j).key_eq(key);
            const AtomicIndexNode* node = index->chain(hash);
            for (uint32_t seen = 0; node; node = node->next) {
                if (node->hash != hash || !atomic_entry_key(*node->entry, node->index).key_eq(key))
                    continue;
                if (++seen == rank) break;
            }
            if (!node || node->entry != entry || node->index != i ||
                node->origin_low != uint32_t(entry->origin_conn_id))
                return UINT64_MAX;
        }
    }
    // The links back, and every mark still holds (atomic_from).
    for (size_t b = 0; b < size_t{1} << index->bits; ++b) {
        const AtomicIndexNode* previous = nullptr;
        for (const auto* node = index->buckets[b].head; node; previous = node, node = node->next) {
            if (node->prev != previous || (node->on_top && !atomic_epoch(*node->entry)))
                return UINT64_MAX;
            for (const auto* old = node->on_top ? previous : nullptr; old; old = old->prev)
                if (old->hash == node->hash && !atomic_refused(*old->entry) &&
                    (!atomic_epoch(*old->entry) ||
                     atomic_epoch(*old->entry) > atomic_epoch(*node->entry)))
                    return UINT64_MAX;
        }
        if (index->buckets[b].tail != previous) return UINT64_MAX;
    }
    return occurrences == index->nodes ? occurrences : UINT64_MAX;
}

bool atomic_key_pending(uint64_t hash, Slice key) const {
    if (!atomic_pending_ || !atomic_pending_->live) return false;
    const uint64_t bit = atomic_membership_bit(hash);
    // MKOPT3 item 1: with no range record linked every candidate is a keyed occurrence.
    if (const AtomicKeyIndex* index = atomic_index_ready(); index && !atomic_pending_->ranges) {
        for (const AtomicIndexNode* node = index->chain(hash); node; node = node->next) {
            TOMO_EXECLIN_VISIT(pending);
#ifndef TOMO_MKOPT3_NC_INDEX_ANY_KEY
            if (node->hash != hash || !(node->entry->membership & bit) ||
                !atomic_entry_key(*node->entry, node->index).key_eq(key))
                continue;
#endif
            return true;
        }
        return false;
    }
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        TOMO_EXECLIN_VISIT(pending);
        if (!(entry->membership & bit)) continue;
        if (__builtin_expect(!entry->count, false)) {
            if (atomic_range_covers(*entry, key)) return true;
            continue;
        }
        for (uint32_t i = 0; i < entry->count; i++)
            if (atomic_entry_hash(*entry, i) == hash && atomic_entry_key(*entry, i).key_eq(key))
                return true;
    }
    return false;
}

// AtomicEntry::range_padding: the newer end of a run of one EXEC's records in a connection bucket
// (bit 0 is the cancellation census; collapse marks its prefix with the two bits between).
static constexpr uint16_t kRunNewest = 8;
[[gnu::always_inline]] void atomic_link_entry(AtomicEntry& entry) {
    if (entry.linked) std::abort();
#if !TOMO_STRICT_BUILD
    // A cache line of pointers fits the small list. Once built, keep the
    // index complete until drain, including a small tail after collapse.
    if ((atomic_index() && atomic_index()->nodes) ||
        atomic_pending_->live >= AtomicKeyIndex::kInline || entry.count > AtomicKeyIndex::kInline)
#endif
        atomic_index_link(entry);
    const bool first = atomic_pending_->live == 0 && atomic_pending_->intents() == 0;
    entry.prev = atomic_pending_->tail;
    if (atomic_pending_->tail)
        atomic_pending_->tail->next = &entry;
    else
        atomic_pending_->head = &entry;
    atomic_pending_->tail = &entry;
    const uint32_t bucket = static_cast<uint32_t>(mix64(entry.origin_conn_id)) & 63;
    entry.conn_next = atomic_pending_->conn_heads[bucket];
    if (auto* head = entry.conn_next) {
        head->conn_prev = &entry;
        // The connection-wide order probe needs one answer per decision.
        // Only coalesce parent layers with identical decision and abort words.
        // The keyed probes still see every record through conn_next. A range is
        // left out: it can leave in any order.
        if (entry.plain() && entry.group_epoch && head->plain() &&
            head->group_epoch == entry.group_epoch && head->group_aborted == entry.group_aborted &&
            head->origin_conn_id == entry.origin_conn_id && !entry.namespace_range &&
            !head->namespace_range) {
            auto* oldest = head->pool_next ? head->pool_next : head;
            head->pool_next = nullptr;
            head->range_padding &= static_cast<uint16_t>(~kRunNewest);
            oldest->pool_next = &entry;
            entry.pool_next = oldest;
            entry.range_padding |= kRunNewest;
        }
    }
    atomic_pending_->conn_heads[bucket] = &entry;
    if (entry.plain() && entry.group_epoch) entry.range_padding |= 1;
#ifndef TOMO_ATOMHOT_MISSING_INSTALL
    if (entry.range_padding & 1) ++atomic_pending_->cancel_targets;
#endif
    entry.linked = true;
    atomic_pending_->live++;
    if (atomic_entries_) owner_increment(*atomic_entries_);
    if (atomic_chain_max_ && atomic_pending_->live > owner_load(*atomic_chain_max_))
        std::atomic_ref(*atomic_chain_max_).store(atomic_pending_->live, std::memory_order_relaxed);
    if (first && atomic_activity_) atomic_activity_->fetch_add(1, std::memory_order_release);
}
void atomic_unlink_conn(AtomicEntry& entry) {
    if (entry.range_padding & 1) {
        if (!atomic_pending_->cancel_targets) std::abort();
        --atomic_pending_->cancel_targets;
    }
    if (entry.group) --atomic_pending_->group_records;
    if (entry.conn_next != &entry) atomic_leave_conn(entry);
    entry.conn_next = entry.conn_prev = nullptr;
}
// Out of its connection's list, but still a record: it points to itself then.
void atomic_leave_conn(AtomicEntry& entry) const {
    const uint32_t bucket = static_cast<uint32_t>(mix64(entry.origin_conn_id)) & 63;
    // One end of a run of an EXEC's records leaves: its neighbour inside the run is the end now.
    // Move the endpoint before the detached entry can return to its pool.
    if (auto* other = entry.pool_next) {
        const uint16_t newest = entry.range_padding & kRunNewest;
        auto* inner = newest ? entry.conn_next : entry.conn_prev;
        if (inner == other) {
            other->pool_next = nullptr;
            other->range_padding &= static_cast<uint16_t>(~kRunNewest);
        } else {
            other->pool_next = inner;
            inner->pool_next = other;
            inner->range_padding |= newest;
        }
        entry.pool_next = nullptr;
    }
    if (entry.conn_prev)
        entry.conn_prev->conn_next = entry.conn_next;
    else {
        if (atomic_pending_->conn_heads[bucket] != &entry) std::abort();
        atomic_pending_->conn_heads[bucket] = entry.conn_next;
    }
    if (entry.conn_next) entry.conn_next->conn_prev = entry.conn_prev;
    entry.conn_next = entry.conn_prev = &entry;
}

KvObj* atomic_find_physical(uint64_t hash, Slice key) const {
    if (KvObj* object = find_in(0, hash, key)) return object;
    return rehashing() ? find_in(1, hash, key) : nullptr;
}

// Does a reader at this cut find the version? It is shown there, or the connection that reads has made
// it, or has changed it where it is (PlainWriters). Both resolvers ask here: the one below and that for
// a key under a flush (flush.cc).
bool atomic_finds(const AtomicEntry& version, uint64_t epoch, uint64_t cut) const {
    return epoch <= cut ||
           (atomic_read_origin_conn_id_ && version.written_by(atomic_read_origin_conn_id_));
}
// Resolve an owner-thread read at snapshot using the store's connection context. Returns
// a borrowed physical/predecessor pointer, filtered by the cached expiry clock; no ownership
// moves. Acquire-load group epochs and abort flags, hide foreign undecided candidates and
// prefer the connection's private overlay. The caller must keep records/objects valid and
// bind the logical read context. Missing/expired answers return null; no allocation or
// retirement occurs. An armed diagnostic can bounded-poll an undecided ticket below.
AtomicResolved atomic_resolve_internal(uint64_t hash, Slice key, uint64_t snapshot,
                                       bool count_predecessor) {
    AtomicResolved found =
        atomic_newest_state(hash, key, atomic_find_physical(hash, key), snapshot, count_predecessor);
    found.value = atomic_live_value(found.value);
    return found;
}
// The same for a value of any age: what the key holds at the cut, also if its lifetime is over.
[[gnu::always_inline]] inline AtomicResolved atomic_newest_state(uint64_t hash, Slice key,
                                                                 KvObj* physical_value,
                                                                 uint64_t snapshot,
                                                                 bool count_predecessor) {
    // Phase 1: select the physical fast path or range-aware resolver.
#if TOMO_STRICT_BUILD
    // Range resolution (FLUSH lifetimes) does not expose a version identity.
    order::resolved_ticket = atomic_pending_ && atomic_pending_->live && atomic_pending_->ranges
                                 ? order::kUnknownTicket
                                 : 0;
    order::resolved_versioned = atomic_pending_ && atomic_pending_->live && atomic_pending_->ranges;
    // MKOPT3 item 4: a range lifetime has no remote proof (its group goes to the owner wave).
    order::resolved_undecided = order::resolved_versioned;
    order::resolved_horizon = UINT64_MAX;
    order::resolved_above = 0;
#endif
    if (!atomic_pending_ || !atomic_pending_->live)
        return AtomicResolved{physical_value, false, true};
#if TOMO_STRICT_BUILD
    // At least as new as what an earlier command of this connection has found here (Looks).
    if (const uint64_t look = atomic_look(atomic_read_origin_conn_id_, hash);
        __builtin_expect(look > snapshot, false))
        order::resolved_above = snapshot = look;
#endif
    if (__builtin_expect(atomic_pending_->ranges != 0, false))
        return atomic_resolve_range(hash, key, physical_value, snapshot, count_predecessor);
    const uint64_t bit = atomic_membership_bit(hash);
    AtomicEntry* previous = nullptr;
    KvObj* base = nullptr;
    KvObj* winner = nullptr;
    uint64_t winner_epoch = 0;
    bool winner_set = false;
    bool winner_physical = false;
    bool winner_private = false;
    AtomicEntry* winner_entry = nullptr;
    bool matched = false;
    // Apply the same adjacent same-connection epoch repair as atomic_collapse_impl. A read
    // can reach these records before post-batch cleanup and must not prefer an older group
    // over a younger same-connection install merely because commit tickets inverted.
    uint64_t prev_conn_id = 0;
    uint64_t prev_epoch = 0;
    // Phase 2: rank visible occurrences, including the connection's private overlay.
    auto consider = [&](AtomicEntry& owner, KvObj* candidate, bool is_physical) {
        uint64_t epoch = atomic_epoch(owner);
        if (atomic_refused(owner)) return;
#if TOMO_STRICT_BUILD
        // MKOPT3 item 4 (raw tickets, before the repair below). An undecided version (including a
        // cancelled one not yet flagged aborted) can still be decided at a ticket above the cut;
        // a decided one above the cut becomes visible once M covers it: the smallest such ticket
        // is the key's horizon. Aborted versions (above) stay invisible, decided tickets are final.
#ifndef TOMO_MKOPT3_NC_REMOTE_UNDECIDED
        if (!epoch) order::resolved_undecided = true;
#endif
#ifndef TOMO_MKOPT3_NC_NO_HORIZON
        if (epoch > snapshot && epoch < order::resolved_horizon) order::resolved_horizon = epoch;
#endif
#endif
        // Applied BEFORE the visibility tests below: a snapshot excluding a connection's
        // earlier record must exclude its later one too, which is what lifting the epoch
        // does. Epoch 0 is an own still-private candidate -- it carries no ticket, so it
        // neither repairs nor becomes the floor, and prev_epoch==0 doubles as "none yet".
        if (__builtin_expect(prev_epoch != 0, false)) {
            if (epoch && epoch < prev_epoch && owner.origin_conn_id == prev_conn_id)
                epoch = prev_epoch;
        }
        if (epoch) {
            prev_conn_id = owner.origin_conn_id;
            prev_epoch = epoch;
        }
        const bool own_committed =
            atomic_read_origin_conn_id_ != 0 && owner.origin_conn_id == atomic_read_origin_conn_id_;
        // A transaction's own still-private installs are its RYOW overlay.  Foreign epoch-zero
        // candidates remain invisible; ordinary pipelined commands still
        // defer on their own undecided predecessor before reaching this resolver.
        if (owner.group_epoch && epoch == 0 && !own_committed) {
            // Armed-only: the undecided-foreign skip. Under a single-connection workload the
            // entry IS the reader's own earlier write, so landing here means the read failed
            // the own_committed test, exposing a missing or mismatched connection context.
            if (__builtin_expect(atomic_tripwire_enabled(), false))
                atomic_tripwire_excluded(hash, snapshot, 0, atomic_read_origin_conn_id_,
                                         owner.origin_conn_id);
            return;
        }
        if (!atomic_finds(owner, epoch, snapshot)) {
            // Armed-only: latch WHY a candidate was invisible. Under a single-connection
            // workload every entry is the reader's own, so any exclusion here is either a
            // read that carried no origin conn (context never set on its path) or a stale
            // one. The diagnostic distinguishes these connection-context failures.
            if (__builtin_expect(atomic_tripwire_enabled(), false))
                atomic_tripwire_excluded(hash, snapshot, epoch, atomic_read_origin_conn_id_,
                                         owner.origin_conn_id);
            return;
        }
        // An own private candidate has epoch zero because no ticket is published yet; it must
        // outrank committed versions. Otherwise a second RPUSH/APPEND/INCRBY in the transaction
        // could mutate a parked predecessor and lose its write when collapse discards it.
        // Later private occurrences win; committed candidates use the repaired epoch, with
        // later occurrences winning ties so repeated installs expose the command's final value.
        const bool own_private = owner.group_epoch && epoch == 0;
        if (!winner_set || (own_private ? true : (!winner_private && epoch >= winner_epoch))) {
            winner = candidate;
            winner_epoch = epoch;
            winner_set = true;
            winner_physical = is_physical;
            winner_private = own_private;
            winner_entry = &owner;
        }
    };
    // Phase 3: reconstruct each installed candidate from its successor or the physical slot.
    // MKOPT3 item 1: only this key's occurrences, from its index chain, in list order (the same
    // filters as the walk below: full hash, membership word, exact key).
    if (const AtomicKeyIndex* index = atomic_index_ready()) {
        for (const AtomicIndexNode* node = atomic_from(*index, hash, key, snapshot); node;
             node = node->next) {
            TOMO_EXECLIN_VISIT(resolve);
            AtomicEntry* entry = node->entry;
            const uint32_t i = node->index;
#ifndef TOMO_MKOPT3_NC_INDEX_ANY_KEY
            if (node->hash != hash || !(entry->membership & bit) ||
                !atomic_entry_key(*entry, i).key_eq(key))
                continue;
#endif
            if (!matched)
                base = entry->parked()[i];
            else
                consider(*previous, entry->parked()[i], false);
            previous = entry;
            matched = true;
        }
    } else
        for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
            TOMO_EXECLIN_VISIT(resolve);
            if (!(entry->membership & bit)) continue;
            for (uint32_t i = 0; i < entry->count; i++) {
                if (atomic_entry_hash(*entry, i) != hash ||
                    !atomic_entry_key(*entry, i).key_eq(key))
                    continue;
                if (!matched)
                    base = entry->parked()[i];
                else
                    consider(*previous, entry->parked()[i], false);
                previous = entry;
                matched = true;
            }
        }
    if (!matched) return AtomicResolved{physical_value, false, true};
#if TOMO_STRICT_BUILD
    order::resolved_versioned = true;  // MKOPT: this key's visible state depends on M
#endif
    consider(*previous, physical_value, true);
    KvObj* value = winner_set ? winner : base;
    const bool from_physical = winner_set && winner_physical;
    if (!from_physical && count_predecessor && atomic_predecessor_reads_)
        owner_increment(*atomic_predecessor_reads_);
    // Phase 4: diagnose predecessor answers when the explicit tripwire is armed.
    // For a finite cut, count a parked answer alongside a decided group with an older ticket;
    // the process-global one-shot retains the first answer/ticket pair. This observes geometry,
    // not a correctness verdict. The arming check precedes the extra list walks/atomic work.
    if (__builtin_expect(!from_physical && snapshot != UINT64_MAX && atomic_tripwire_enabled(),
                         false)) {
        const uint64_t answer_ticket = winner_entry ? atomic_epoch(*winner_entry) : 0;
        uint64_t smaller_ticket = 0;
        for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
            if (!entry->group_epoch ||
                (entry->group_aborted && entry->group_aborted->load(std::memory_order_acquire)))
                continue;
            const uint64_t ticket = atomic_epoch(*entry);
            if (ticket && ticket < snapshot && (!smaller_ticket || ticket < smaller_ticket))
                smaller_ticket = ticket;
        }
        if (smaller_ticket)
            atomic_tripwire_chain_smaller(hash, snapshot, answer_ticket, smaller_ticket);
        // Same-key discrimination for the geometry above.  The chain walk filtered entries by
        // membership bit; re-walk WITHOUT that filter and compare full hash+key.  Only an
        // entry strictly newer than the answered version matters -- an older visible version
        // losing is ordinary MVCC.  A qualifying entry the walk never saw (bit clear) is the
        // mask inconsistency; one the walk did see indicates a ranking discrepancy; a matched
        // foreign group with its ticket still unpublished is the publication-race window.
        for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
            const bool walked = (entry->membership & bit) != 0;
            for (uint32_t i = 0; i < entry->count; i++) {
                if (atomic_entry_hash(*entry, i) != hash ||
                    !atomic_entry_key(*entry, i).key_eq(key))
                    continue;
                if (!entry->group_epoch ||
                    (entry->group_aborted && entry->group_aborted->load(std::memory_order_acquire)))
                    break;
                uint64_t ticket = atomic_epoch(*entry);
                if (ticket == 0) {
                    // Bounded re-poll (armed path only): distinguish "ticket not drawn yet"
                    // (will draw above our cut -- correct skip) from "ticket drawn at or
                    // below our cut but its store not yet visible" (a write this cut was
                    // required to see -- the publication-race miss).
                    for (int spin = 0; spin < 4096 && ticket == 0; spin++) {
                        __builtin_ia32_pause();
                        ticket = atomic_epoch(*entry);
                    }
                    if (ticket == 0)
                        atomic_tripwire_samekey(AtomicTripwireSamekey::Undecided);
                    else if (ticket <= snapshot)
                        atomic_tripwire_samekey(AtomicTripwireSamekey::UndecidedLeCut);
                    else
                        atomic_tripwire_samekey(AtomicTripwireSamekey::UndecidedGtCut);
                } else if (ticket <= snapshot && ticket > answer_ticket) {
                    atomic_tripwire_samekey(walked ? AtomicTripwireSamekey::VisibleLost
                                                   : AtomicTripwireSamekey::MaskedOut);
                }
                break;
            }
        }
    }
#if TOMO_STRICT_BUILD
    // Commit tickets are unique and monotone; the base image has none. An own
    // still-private candidate has no stable identity.
    order::resolved_ticket = !winner_set      ? 0
                             : winner_private ? order::kUnknownTicket
                                              : winner_epoch;
    if (winner_set && winner_epoch > snapshot) order::resolved_above = winner_epoch;
#endif
    return AtomicResolved{value, true, from_physical};
}

KvObj* atomic_live_value(KvObj* value) const {
    if (!value) return nullptr;
    const int64_t deadline = value->expire_at_ms();
    if (deadline >= 0 && deadline < cached_now_ms_) {  // live at now == at
#if TOMO_STRICT_BUILD
        const_cast<FlatStore*>(this)->strict_expired(cached_now_ms_);
#endif
        return nullptr;
    }
    judged_alive(value, deadline);
    return value;
}

template <typename Fn>
void atomic_for_each_unique_key(Fn&& fn) {
#if TOMO_STRICT_BUILD
    atomic_unique_occurrences([](uint64_t) { return true; }, fn);
#else
    if (!atomic_pending_) return;
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        for (uint32_t i = 0; i < entry->count; i++) {
            const uint64_t hash = atomic_entry_hash(*entry, i);
            const Slice key = atomic_entry_key(*entry, i);
            bool later = false;
            for (AtomicEntry* scan = entry; scan && !later; scan = scan->next) {
                const uint32_t first = scan == entry ? i + 1 : 0;
                if (!(scan->membership & atomic_membership_bit(hash))) continue;
                for (uint32_t j = first; j < scan->count; j++)
                    if (atomic_entry_hash(*scan, j) == hash &&
                        atomic_entry_key(*scan, j).key_eq(key)) {
                        later = true;
                        break;
                    }
            }
            if (!later) fn(hash, key);
        }
    }
#endif
}

// Owner-side armed exchange for install/collapse. Requires capacity for a new key and the
// caller's key exclusion. Takes the replacement into the table and returns the displaced
// pointer to the caller without freeing it. Release slot stores and the topology guard
// publish the physical change; MVCC decides logical visibility separately. Missing deletes
// return null; missing insertion capacity aborts. Expiry/accounting follow the slot change.
KvObj* atomic_exchange_physical_read_local(uint64_t hash, Slice key, KvObj* replacement) {
    // Prepare published this key before installation. The entry stays
    // visible to readers until the last collapse or rollback exchange.
    if (maxmemory_enabled_) hold_prepared_deadline(replacement, false);
    uint32_t insertion_slot = 0;
    bool have_insertion_slot = false;
    bool insertion_reuses_tomb = false;
    auto exchange = [&](int table) -> KvObj* {
        if (!tab_[table]) return nullptr;
        const uint16_t tag = tag_of(hash);
        uint32_t slot = slot_start(table, hash);
        uint32_t first_tomb = 0;
        bool have_first_tomb = false;
        const bool retain_insertion = replacement && table == 0;
        for (uint32_t probes = 0; probes <= cap_[table]; probes++) {
            const uint64_t word = tab_[table][slot];
            if (word == 0) {
                if (retain_insertion) {
                    insertion_slot = have_first_tomb ? first_tomb : slot;
                    insertion_reuses_tomb = have_first_tomb;
                    have_insertion_slot = true;
                }
                return nullptr;
            }
            KvObj* object = ptr_of(word);
            if (retain_insertion && !object && !have_first_tomb) {
                first_tomb = slot;
                have_first_tomb = true;
            }
            if (object && tag_of_word(word) == tag && !slot_hidden(table, slot, object) &&
                object->key().key_eq(key)) {
                displaced_expiries(hash, object, replacement);
                obj_bytes_ -= storesize_state()->displaced_bytes = kvobj_charged_size(object);
                if (replacement && table == 0) {
                    if constexpr (!kSingleDatabase) storesize_replace(object, replacement);
                    read_local_slot_store(&tab_[table][slot], make_word(tag, replacement));
                    obj_bytes_ += storesize_state()->installed_bytes = kvobj_charge(replacement);
                } else {
                    if constexpr (!kSingleDatabase) storesize_replace(object, nullptr, table, slot);
                    read_local_slot_store(&tab_[table][slot], kTombBit);
                    flush_index(table).unlink(slot, object->key_namespace());
                    live_[table]--;
                    tombs_[table]++;
                }
                return object;
            }
            slot = (slot + 1) & mask_[table];
        }
        return nullptr;
    };
    auto insert_replacement = [&] {
        if (!replacement) return;
        if (!have_insertion_slot) std::abort();
        if constexpr (!kSingleDatabase) storesize_replace(nullptr, replacement, 0, insertion_slot);
        read_local_slot_store(&tab_[0][insertion_slot], make_word(tag_of(hash), replacement));
        if (insertion_reuses_tomb) tombs_[0]--;
        flush_index(0).attach(insertion_slot, replacement->key_namespace());
        live_[0]++;
        obj_bytes_ += storesize_state()->installed_bytes = kvobj_charge(replacement);
    };
    KvObj* object = exchange(0);
    if (!object) {
        if (rehashing()) object = exchange(1);
        insert_replacement();
    }
    if (__builtin_expect(slots_watched_, false)) {
        if (object)
            slot_changed(hash, object, replacement);
        else if (replacement)
            copy_new(hash, replacement);
    }
    return object;
}

// Owner-side physical exchange for atomic install/collapse, with capacity preflighted.
// Takes replacement ownership and returns the displaced pointer to its MVCC caller;
// ordinary insert_into retirement is deliberately bypassed. Remember the first tombstone
// and terminal empty while probing so insertion needs no second current-table lookup.
// Missing deletes return null; absent insertion capacity aborts. Armed calls delegate to
// release slot publication under that exclusion; logical epoch publication is separate.
KvObj* atomic_exchange_physical(uint64_t hash, Slice key, KvObj* replacement) {
#if TOMO_STRICT_BUILD
    StrictMemberMark strict_mark(*this, hash);
#endif
    if (__builtin_expect(read_local_enabled_, false))
        return atomic_exchange_physical_read_local(hash, key, replacement);
    if (maxmemory_enabled_) hold_prepared_deadline(replacement, false);
    uint32_t insertion_slot = 0;
    bool have_insertion_slot = false;
    bool insertion_reuses_tomb = false;
    auto exchange = [&](int table) -> KvObj* {
        if (!tab_[table]) return nullptr;
        const uint16_t tag = tag_of(hash);
        uint32_t slot = slot_start(table, hash);
        uint32_t first_tomb = 0;
        bool have_first_tomb = false;
        const bool retain_insertion = replacement && table == 0;
        for (uint32_t probes = 0; probes <= cap_[table]; probes++) {
            const uint64_t word = tab_[table][slot];
            if (word == 0) {
                if (retain_insertion) {
                    insertion_slot = have_first_tomb ? first_tomb : slot;
                    insertion_reuses_tomb = have_first_tomb;
                    have_insertion_slot = true;
                }
                return nullptr;
            }
            KvObj* object = ptr_of(word);
            if (retain_insertion && !object && !have_first_tomb) {
                first_tomb = slot;
                have_first_tomb = true;
            }
            if (object && tag_of_word(word) == tag && !slot_hidden(table, slot, object) &&
                object->key().key_eq(key)) {
                displaced_expiries(hash, object, replacement);
                obj_bytes_ -= storesize_state()->displaced_bytes = kvobj_charged_size(object);
                if (replacement && table == 0) {
                    if constexpr (!kSingleDatabase) storesize_replace(object, replacement);
                    tab_[table][slot] = make_word(tag, replacement);
                    obj_bytes_ += storesize_state()->installed_bytes = kvobj_charge(replacement);
                } else {
                    if constexpr (!kSingleDatabase) storesize_replace(object, nullptr, table, slot);
                    tab_[table][slot] = kTombBit;
                    flush_index(table).unlink(slot, object->key_namespace());
                    live_[table]--;
                    tombs_[table]++;
                }
                return object;
            }
            slot = (slot + 1) & mask_[table];
        }
        return nullptr;
    };
    auto insert_replacement = [&] {
        if (!replacement) return;
        if (!have_insertion_slot) std::abort();
        if constexpr (!kSingleDatabase) storesize_replace(nullptr, replacement, 0, insertion_slot);
        tab_[0][insertion_slot] = make_word(tag_of(hash), replacement);
        if (insertion_reuses_tomb) tombs_[0]--;
        flush_index(0).attach(insertion_slot, replacement->key_namespace());
        live_[0]++;
        obj_bytes_ += storesize_state()->installed_bytes = kvobj_charge(replacement);
    };
    KvObj* object = exchange(0);
    if (!object) {
        if (rehashing()) object = exchange(1);
        insert_replacement();
    }
    if (__builtin_expect(slots_watched_, false)) {
        if (object)
            slot_changed(hash, object, replacement);
        else if (replacement)
            copy_new(hash, replacement);
    }
    return object;
}
bool atomic_cache_value_block(void* memory, size_t allocation) {
    const uint32_t cls = atomic_pool_class(allocation);
    if (cls >= AtomicPendingState::kPoolClasses ||
        (maxmemory_enabled_ &&
         atomic_pending_->cached_value_bytes + allocation > storesize_state()->spare_room))
        return false;
    auto& size = storesize_state()->spare_values[cls];
    if (size.held >= size.wanted()) return false;
    if (size.held == size.room) {
        const uint32_t room = std::max<uint32_t>(64 / sizeof(void*), 2 * size.room);
        void** const more = new (std::nothrow) void*[room];
        if (!more) return false;
        auto& blocks = atomic_pending_->free_values[cls];
        std::copy_n(blocks, size.held, more);
        delete[] std::exchange(blocks, more);
        size.room = room;
        size.bytes = allocation;
    }
    atomic_pending_->free_values[cls][size.held++] = memory;
    atomic_pending_->cached_value_bytes += allocation;
    return true;
}

bool atomic_recycle_value(KvObj* object) {
    if (!object || !atomic_pending_ || static_cast<Type>(object->type) != Type::String)
        return false;
    const Enc encoding = static_cast<Enc>(object->enc);
    if (encoding != Enc::Raw && encoding != Enc::Int && encoding != Enc::Extern) return false;
    if (encoding != Enc::Int && outstanding_borrows_ && is_borrowed(object->str_data()))
        return false;
    const size_t allocation = kvobj_capacity(object);
    if (encoding != Enc::Extern) return atomic_cache_value_block(object, allocation);
    // Armed external strings use the owner's post-grace cache. Unarmed
    // versions can return both owned blocks to this shard's existing pool.
    if (read_local_enabled_ || !(object->flags & KvObjFlags::OwnsExtern)) return false;
    void* payload = object->external_ptr();
    const size_t bytes = good_size(object->vlen);
    if (!atomic_cache_value_block(payload, bytes)) free_sized(payload, bytes);
    if (!atomic_cache_value_block(object, allocation)) free_sized(object, allocation);
    return true;
}

// ---- armed-write block cache (src/store/kv_block_cache.h) ---------------
//
// The cache itself belongs to the fused OWNER and is reached through the retire sink this store
// is already bound to; the store contributes only the eligibility a shard can judge (object
// shape and the borrow registry) and whether it still has live objects. The sink
// binding is validated when armed and rebound at quiesced ownership handoff, so the armed
// path needs no null test.

// Post-grace return. `capacity` is the retire-time kvobj_capacity: the exact class this block
// was requested at. Returns false when the block was not cached and the caller must free it.
bool read_local_cache_put(KvObj* object, size_t capacity) {
    KvBlockCache* cache = read_local_store_state_armed().retire_sink.block_cache;
    if (static_cast<Type>(object->type) != Type::String) return false;
    const Enc encoding = static_cast<Enc>(object->enc);
    if (encoding != Enc::Raw && encoding != Enc::Int && encoding != Enc::Extern) return false;
    if ((encoding == Enc::Raw || encoding == Enc::Extern) && outstanding_borrows_ &&
        is_borrowed(object->str_data()))
        return false;
    const size_t ceiling = obj_bytes_ ? KvBlockCache::kMaxBytes : 0;
    if (encoding == Enc::Extern && (object->flags & KvObjFlags::OwnsExtern)) {
        void* external = object->external_ptr();
        const size_t bytes = good_size(object->vlen);
        if (!cache->put(external, bytes, ceiling)) cache->dispose(external, bytes);
        object->flags &= static_cast<uint8_t>(~KvObjFlags::OwnsExtern);
    }
    if (!cache->put(object, capacity, ceiling)) cache->dispose(object, capacity);
    // Both blocks have been consumed, even if admission rejected either one.
    return true;
}

// Armed write path. `allocation` is already good_size()-rounded.
void* read_local_cache_take(size_t allocation) {
    KvBlockCache* cache = read_local_store_state_armed().retire_sink.block_cache;
    return cache->take(allocation);
}

// Release the owner's cached blocks on FLUSH or allocation/admission refusal. These bytes
// are outside obj_bytes_, so this is not a logical accounting event. The cache also holds
// blocks contributed by sibling shards; releasing it returns that physical memory too.
void read_local_cache_release_all() {
    if (!read_local_enabled_) return;
    read_local_store_state_armed().retire_sink.block_cache->release_all();
}

void read_local_cache_trim_on_pressure() { read_local_cache_release_all(); }

// Carry the full retained footprint. Reclaim obtains the header class from the object.
void retire_detached_obj_read_local(KvObj* object) {
    if (!object) return;
    // Detachment bypasses ordinary slot retirement. Drop the view before
    // queueing its source, even when a future prepare path did not drop it.
    hash_view_on_retire(object, nullptr);
    retire_read_local_value<&FlatStore::read_local_reclaim_atomic_object>(
        object, retirement_footprint(object));
}

void retire_detached_obj(KvObj* object) {
    if (!object) return;
    if (atomic_recycle_value(object)) return;
    if (needs_destruction(object)) return queue_destroy(object);
    if (outstanding_borrows_ == 0) {
        kvobj_free(object);
        return;
    }
    const char* ptr = (static_cast<Type>(object->type) == Type::String && !object->is_int())
                          ? object->str_data()
                          : nullptr;
    const uint32_t at = ptr ? borrow_find(ptr) : kNoBorrow;
    if (at != kNoBorrow) {
        borrows_[at].retired = object;
        pending_bytes_ += kvobj_size(object);
        return;
    }
    kvobj_free(object);
}

// The object that a record held as its name `i` goes, and with it its part of the versions. If the exchange
// has left its size in the record, nobody looks at it, and its block goes back as it lies.
template <bool ReadLocal>
[[gnu::always_inline]] void atomic_drop_displaced(AtomicEntry& entry, uint32_t i, KvObj* object) {
    if constexpr (!ReadLocal)
        if (const size_t block = outstanding_borrows_ ? 0 : entry.seen_block(i, object)) {
            atomic_gauge_sub(block);
            if (!atomic_cache_value_block(object, block)) free_sized(object, block);
            return;
        }
    atomic_gauge_sub(kvobj_size(object));
    if constexpr (ReadLocal)
        retire_detached_obj_read_local(object);
    else
        retire_detached_obj(object);
}

// An undo puts back what was there, also when it has lapsed: an open unit may still see it
// (expiry_held). The timer or the next lookup ends it like any other, with count and event.
bool atomic_prepare_rollback_capacity(AtomicEntry* end) {
    uint64_t restore = 0;
    for (AtomicEntry* entry = atomic_pending_->head; entry != end; entry = entry->next) {
        if (!entry->group_epoch || !entry->group_aborted ||
            !entry->group_aborted->load(std::memory_order_acquire))
            continue;
        for (uint32_t i = 0; i < entry->count; i++) {
            if (entry->parked()[i] &&
                !atomic_find_physical(atomic_entry_hash(*entry, i), atomic_entry_key(*entry, i)))
                restore++;
        }
    }
    // A later boundary may retain some predecessors in the chain. Reserving for those too
    // is conservative; no record or predecessor is released if this preflight fails.
    if (restore && (restore > UINT32_MAX || !atomic_take_capacity(restore))) return false;
    for (AtomicEntry* entry = atomic_pending_->head; entry != end; entry = entry->next) {
        if (!entry->group_epoch || !entry->group_aborted ||
            !entry->group_aborted->load(std::memory_order_acquire))
            continue;
        for (uint32_t i = 0; i < entry->count; i++) {
            if (atomic_prepare_deadline(entry->parked()[i])) continue;
            // No physical value has changed yet. Remove the successful prefix's temporary
            // registrations; leave all records available for a later owner cleanup pass.
            for (AtomicEntry* undo = atomic_pending_->head; undo != end; undo = undo->next) {
                if (!undo->group_epoch || !undo->group_aborted ||
                    !undo->group_aborted->load(std::memory_order_acquire))
                    continue;
                for (uint32_t j = 0; j < undo->count; j++)
                    atomic_unprepare_deadline(undo->parked()[j]);
            }
            return false;
        }
    }
    return true;
}
bool atomic_collapse(uint64_t floor, uint64_t cleanup_cutoff, uint32_t budget = UINT32_MAX,
                     uint32_t* visits = nullptr) {
    if (__builtin_expect(read_local_enabled_, false))
        return atomic_collapse_read_local(floor, cleanup_cutoff, budget, visits);
    return atomic_collapse_impl<false>(floor, cleanup_cutoff, budget, visits);
}

bool atomic_collapse_read_local(uint64_t floor, uint64_t cleanup_cutoff,
                                uint32_t budget = UINT32_MAX, uint32_t* visits = nullptr) {
    return atomic_collapse_impl<true>(floor, cleanup_cutoff, budget, visits);
}

// A collapsed winner becomes an epoch-less base. Do not leave a lower-ticket candidate
// for the same key in the retained suffix: it would outrank that base in reads and later
// collapse. Inspect the entire suffix, including occurrences beyond the first match.
// Refusing the prefix preserves floor, cutoff, winner-selection and QSBR requirements.
__attribute__((noinline)) bool atomic_collapse_preserves_tickets(
    const AtomicEntry* boundary) const {
    if (!boundary) return true;
    auto decided = [](const AtomicEntry& entry) {
        return entry.group_epoch && entry.group_aborted &&
                       entry.group_aborted->load(std::memory_order_acquire)
                   ? uint64_t{0}
                   : atomic_epoch(entry);
    };
    uint64_t maximum = 0, minimum = UINT64_MAX;
    for (auto* entry = atomic_pending_->head; entry != boundary; entry = entry->next)
        maximum = std::max(maximum, decided(*entry));
    for (auto* entry = boundary; entry; entry = entry->next) {
        const uint64_t epoch = decided(*entry);
        if (epoch) minimum = std::min(minimum, epoch);
    }
    if (minimum >= maximum) return true;
    for (auto* later = boundary; later; later = later->next) {
        const uint64_t epoch = decided(*later);
        if (!epoch || epoch >= maximum) continue;
        for (auto* earlier = atomic_pending_->head; earlier != boundary; earlier = earlier->next) {
            if (decided(*earlier) <= epoch || !(earlier->membership & later->membership)) continue;
            for (uint32_t i = 0; i < earlier->count; ++i) {
                const auto hash = atomic_entry_hash(*earlier, i);
                if (!(later->membership & atomic_membership_bit(hash))) continue;
                const auto key = atomic_entry_key(*earlier, i);
                if (later->namespace_range && atomic_range_covers(*later, key)) return false;
                for (uint32_t j = 0; j < later->count; ++j)
                    if (atomic_entry_hash(*later, j) == hash &&
                        atomic_entry_key(*later, j).key_eq(key))
                        return false;
            }
        }
    }
    return true;
}

// ---- MKOPT3: collapse's key questions from the index chains (index valid, no range linked) ----
// atomic_collapse_impl marks its prefix (range_padding bit 1, owner-local, cleared on every exit;
// bit 0 is the cancellation census). Same-key nodes of a chain are in list order, so a key's
// prefix occurrences precede its suffix occurrences.
static constexpr uint16_t kCollapsePrefixMark = 2;
static constexpr uint16_t kCollapseUnique = 4;
// atomic_collapse_preserves_tickets: false iff some suffix record holds an occurrence of a prefix
// record's key with a decided ticket below that prefix record's decided ticket (the list version
// refuses exactly then: its max/min pass is a shortcut and, with no range, an overlap is a shared
// key).
__attribute__((noinline)) bool atomic_collapse_preserves_tickets_indexed(
    const AtomicKeyIndex& index, const AtomicEntry* boundary) const {
    if (!boundary) return true;
    auto decided = [](const AtomicEntry& entry) {
        return entry.group_epoch && entry.group_aborted &&
                       entry.group_aborted->load(std::memory_order_acquire)
                   ? uint64_t{0}
                   : atomic_epoch(entry);
    };
    for (const AtomicEntry* entry = atomic_pending_->head; entry != boundary; entry = entry->next) {
        for (uint32_t i = 0; i < entry->count; ++i) {
            const auto hash = atomic_entry_hash(*entry, i);
            const auto& bucket = index.buckets[index.bucket_of(hash)];
            const auto* head = bucket.head;
            // A complete bucket is in install order. Visit it once, at its
            // first occurrence, and only if it straddles the boundary.
            if (head == bucket.tail || head->entry != entry || head->index != i ||
                (bucket.tail->entry->range_padding & kCollapsePrefixMark))
                continue;
            uint64_t maximum = decided(*entry);
            auto* suffix = head->next;
            while (suffix->entry->range_padding & kCollapsePrefixMark) {
                maximum = std::max(maximum, decided(*suffix->entry));
                suffix = suffix->next;
            }
            // A bucket maximum is only a rejection filter. For any lower
            // suffix ticket verify the full hash, the exact prefix ticket
            // and the namespaced key, even behind a newer occurrence.
            for (const auto* later = suffix; later; later = later->next) {
                if (suffix == head->next && later->hash != hash) continue;
                const uint64_t ticket = decided(*later->entry);
                if (!ticket || ticket >= maximum) continue;
                for (const auto* prior = head; prior != suffix; prior = prior->next) {
                    if (prior->hash == later->hash && decided(*prior->entry) > ticket &&
                        atomic_entry_key(*prior->entry, prior->index)
                            .key_eq(atomic_entry_key(*later->entry, later->index)))
                        return false;
                }
            }
        }
    }
    return true;
}
// Phase 2's pairwise proof: is there a prefix pair (earlier before later, different records)
// sharing a key whose tickets invert, or an aborted prefix record? Anything before `later` in
// the list is in the prefix, and a later record's own first node ends its key's earlier nodes.
__attribute__((noinline)) bool atomic_collapse_direct_indexed(const AtomicKeyIndex& index,
                                                              const AtomicEntry* boundary) const {
    for (const AtomicEntry* later = atomic_pending_->head; later != boundary; later = later->next) {
        if (later->group_epoch && later->group_aborted &&
            later->group_aborted->load(std::memory_order_acquire))
            return false;
        const uint64_t later_epoch = atomic_epoch(*later);
        for (uint32_t j = 0; j < later->count; ++j) {
            const uint64_t hash = atomic_entry_hash(*later, j);
            Slice key;  // STRICT10EFF item 4: read only for a node of the same full hash
            bool have_key = false;
            for (const AtomicIndexNode* node = index.chain(hash); node; node = node->next) {
                // Every earlier record precedes even the first node
                // of this record in the bucket, including hash collisions
                // and duplicate keys within a single group.
                const AtomicEntry* earlier = node->entry;
                if (earlier == later) break;
                if (node->hash != hash || atomic_epoch(*earlier) <= later_epoch) continue;
                if (!have_key) {
                    key = atomic_entry_key(*later, j);
                    have_key = true;
                }
                if (atomic_entry_key(*earlier, node->index).key_eq(key)) return false;
            }
        }
    }
    return true;
}
// The first suffix occurrence of a key (the list scan from first_unselected), or nullptr.
AtomicEntry* atomic_index_suffix_first(const AtomicKeyIndex& index, uint64_t hash, Slice key,
                                       uint32_t& at) const {
    for (const AtomicIndexNode* node = index.chain(hash); node; node = node->next) {
        AtomicEntry* entry = node->entry;
        if (node->hash != hash || (entry->range_padding & kCollapsePrefixMark) ||
            !atomic_entry_key(*entry, node->index).key_eq(key))
            continue;
        at = node->index;
        return entry;
    }
    return nullptr;
}
// One inversion can put a whole prefix through winner selection. A
// committed one-key record whose hash occurs just once in that prefix
// is already in its final slot (physical or the first suffix predecessor).
// No other key can own its parked object. Leave ambiguous hashes, repeated
// keys and multi-key records together for the ordinary election and dedup.
[[gnu::noinline]] uint64_t atomic_mark_unique_prefix(const AtomicKeyIndex& index,
                                                     const AtomicEntry* boundary) {
    uint64_t unique = 0;
    for (auto* entry = atomic_pending_->head; entry != boundary; entry = entry->next) {
        if (entry->count != 1) continue;
        const auto hash = entry->plain_hash;
        const auto* other = index.chain(hash);
        while (other && (other->hash != hash || other->entry == entry)) other = other->next;
        if (other && (other->entry->range_padding & kCollapsePrefixMark)) continue;
        entry->range_padding |= kCollapseUnique;
        ++unique;
    }
    return unique;
}
struct AtomicCollapsePrefixMarks {
    AtomicPendingState* pending;
    AtomicEntry* end;
    bool armed;
    // After a successful collapse the head is `end`: nothing is left to clear.
    ~AtomicCollapsePrefixMarks() {
        if (!armed) return;
        for (AtomicEntry* entry = pending->head; entry != end; entry = entry->next)
            entry->range_padding &= ~(kCollapsePrefixMark | kCollapseUnique);
    }
};

// Owner cleanup (or post-join shutdown) of a reclaimable prefix. Live cleanup samples cutoff
// with atomic_snapshot() before floor with atomic_read_floor(); the floor protects registered
// scatter/transaction snapshots only, not unregistered plain reads. Acquire-load decisions,
// preserve suffix ticket ordering, select winners and transfer/free predecessors, closing filter
// cells before release-decrementing group pins. ReadLocal selects QSBR retirement at compile time.
// False means no eligible work or failed capacity/allocation preflight; records remain for
// a later pass, though preflight may advance rehash. Armed retirement can wait for sink
// capacity. This routine does not establish a per-call work bound.
template <bool ReadLocal>
__attribute__((always_inline)) bool atomic_collapse_impl(uint64_t floor, uint64_t cleanup_cutoff,
                                                         uint32_t budget = UINT32_MAX,
                                                         uint32_t* visits = nullptr) {
    constexpr auto retire =
        ReadLocal ? &FlatStore::retire_detached_obj_read_local : &FlatStore::retire_detached_obj;
    constexpr auto free_entry =
        ReadLocal ? &FlatStore::atomic_free_entry_read_local : &FlatStore::atomic_free_entry;
    constexpr auto exchange = ReadLocal ? &FlatStore::atomic_exchange_physical_read_local
                                        : &FlatStore::atomic_exchange_physical;
    if (!atomic_pending_ || !atomic_pending_->live) return false;
    // A save that captures this shard is no reason to wait. It marked a settled table
    // (atomic_settled): cleanup of the records of that time changes no slot any more. A key that
    // got a record later had its old value saved by the write gate before that.
    // Phase 1: select a decided prefix strictly below the registered-snapshot floor and at or
    // below cleanup_cutoff. Aborted entries bypass these bounds; plain-read cuts are not tracked.
    uint64_t occurrences = 0, newest = 0;
    AtomicEntry* first_unselected = atomic_pending_->head;
    // Split only at a safe ticket boundary. Rollback and overlapping
    // inversions can require a single indivisible winner election. Keep
    // their original preflight, including alias and loser deduplication.
    bool rollback = false, boundary_checked = false;
    uint32_t selected = 0, split = budget;
    // MKOPT3: with a valid index and no range linked, the per-key questions below read the key
    // chains instead of walking the list; the prefix is marked for them (cleared on every exit).
    const AtomicKeyIndex* index = atomic_pending_->ranges ? nullptr : atomic_index_ready();
    auto mark = [&] {
        for (AtomicEntry* entry = atomic_pending_->head; entry != first_unselected;
             entry = entry->next)
            entry->range_padding =
                static_cast<uint16_t>(entry->range_padding | kCollapsePrefixMark);
    };
    auto splits_here = [&] {
        if (!index) return atomic_collapse_preserves_tickets(first_unselected);
        AtomicCollapsePrefixMarks marks{atomic_pending_, first_unselected, true};
        mark();
        return atomic_collapse_preserves_tickets_indexed(*index, first_unselected);
    };
    while (first_unselected) {
        AtomicEntry* entry = first_unselected;
        if (entry->namespace_range) break;  // its phase-two task owns reclamation
        const bool aborted = entry->group_epoch && entry->group_aborted &&
                             entry->group_aborted->load(std::memory_order_acquire);
        const uint64_t epoch = atomic_epoch(*entry);
        if (!aborted && (!epoch || epoch >= floor || epoch > cleanup_cutoff)) break;
        if (occurrences > UINT64_MAX - entry->count) return false;
        occurrences += entry->count;
        first_unselected = entry->next;
        rollback |= aborted;
        if (!aborted) newest = std::max(newest, epoch);
        if (++selected == split && first_unselected && !rollback) {
            if (splits_here()) {
                boundary_checked = true;
                break;
            }
            split =
                split > UINT32_MAX / 2 ? UINT32_MAX : 2 * split;  // an inversion: try further on
        }
    }
    if (visits) *visits = selected + (first_unselected && !boundary_checked);
    if (!occurrences) return false;
    AtomicCollapsePrefixMarks prefix_marks{atomic_pending_, first_unselected, index != nullptr};
    if (index) mark();
    if (!boundary_checked &&
        !(index ? atomic_collapse_preserves_tickets_indexed(*index, first_unselected)
                : atomic_collapse_preserves_tickets(first_unselected)))
        return false;
    atomic_note_cleaned(newest);

    // Phase 2: prove whether the prefix can be freed without selecting per-key winners.
    // Only an actual key overlap whose commit tickets invert needs argmax collapse. Masks reject
    // almost all inverted entry pairs; when no such pair exists, the prefix reduces to freeing
    // parked predecessors and unlinking group entries. The usual monotonic case touches no key,
    // hash, table slot, or transient map.
    bool direct = true;
    uint64_t previous_epoch = 0;
    for (AtomicEntry* entry = atomic_pending_->head; entry != first_unselected;
         entry = entry->next) {
        if ((entry->group_epoch && entry->group_aborted &&
             entry->group_aborted->load(std::memory_order_acquire)) ||
            atomic_epoch(*entry) < previous_epoch) {
            direct = false;
            break;
        }
        previous_epoch = atomic_epoch(*entry);
    }
    // Install order and ticket order are normally the same. Only an inversion needs the
    // pairwise membership/exact-key proof that the inverted entries do not overlap.
    if (!direct && index)
        direct = atomic_collapse_direct_indexed(*index, first_unselected);
    else if (!direct) {
        direct = true;
        for (AtomicEntry* later = atomic_pending_->head; later != first_unselected && direct;
             later = later->next) {
            if (later->group_epoch && later->group_aborted &&
                later->group_aborted->load(std::memory_order_acquire)) {
                direct = false;
                break;
            }
            const uint64_t later_epoch = atomic_epoch(*later);
            for (AtomicEntry* earlier = atomic_pending_->head; earlier != later;
                 earlier = earlier->next) {
                if (atomic_epoch(*earlier) <= later_epoch ||
                    !(earlier->membership & later->membership))
                    continue;
                for (uint32_t i = 0; i < earlier->count && direct; i++) {
                    const uint64_t hash = atomic_entry_hash(*earlier, i);
                    if (!(later->membership & atomic_membership_bit(hash))) continue;
                    const Slice key = atomic_entry_key(*earlier, i);
                    for (uint32_t j = 0; j < later->count; j++) {
                        if (atomic_entry_hash(*later, j) == hash &&
                            atomic_entry_key(*later, j).key_eq(key)) {
                            direct = false;
                            break;
                        }
                    }
                }
                if (!direct) break;
            }
        }
    }
    // Phase 3: retire the direct prefix and close its group references.
    if (direct) {
        atomic_pending_->cleanup_fast += occurrences;
        AtomicEntry* entry = atomic_pending_->head;
        while (entry != first_unselected) {
            AtomicEntry* next = entry->next;
            for (uint32_t i = 0; i < entry->count; i++) {
                if (KvObj* parked = std::exchange(entry->parked()[i], nullptr))
                    atomic_drop_displaced<ReadLocal>(*entry, i, parked);
            }
            atomic_index_unlink(*entry);  // MKOPT3 item 1: grouped hashes, as below
            // Grouped hashes live in ScatterState; close before its last owner pin can drop.
            read_local_pending_unpublish(*entry);
            if (entry->group_refs && (!entry->owner_refs || --*entry->owner_refs == 0))
                entry->group_refs->fetch_sub(1, std::memory_order_release);
            if (atomic_records_freed_) owner_increment(*atomic_records_freed_);
            atomic_drop_live();
            atomic_unlink_conn(*entry);
            (this->*free_entry)(entry);
            entry = next;
        }
        atomic_pending_->head = first_unselected;
        if (first_unselected)
            first_unselected->prev = nullptr;
        else
            atomic_pending_->tail = nullptr;
        if (!atomic_pending_->live && !atomic_pending_->intents() && atomic_activity_)
            atomic_activity_->fetch_sub(1, std::memory_order_release);
        if (atomic_promotions_) owner_increment(*atomic_promotions_, occurrences);
        return true;
    }

    // Phase 4: handle disjoint keys, restoring aborted candidates where necessary.
    // Detect overlap only inside the reclaimable prefix. A successor after the prefix already
    // parks the prefix's last installed candidate, so a committed non-overlapping entry needs
    // no table probe or chain surgery at all.
    // With no abort, failure of the indexed direct proof already found
    // an exact, inverted pair. No second search for an overlap is needed.
    bool overlap = index && !rollback;
    uint64_t seen_bits = 0;
    if (!index) {
        if (occurrences > atomic_seen_keys_.max_size()) return false;
        try {
            atomic_seen_keys_.clear();
            atomic_seen_keys_.reserve(static_cast<size_t>(occurrences));
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    for (AtomicEntry* entry = atomic_pending_->head; entry != first_unselected && !overlap;
         entry = entry->next) {
        for (uint32_t i = 0; i < entry->count; i++) {
            const uint64_t hash = atomic_entry_hash(*entry, i);
            const Slice key = atomic_entry_key(*entry, i);
            const uint64_t bit = atomic_membership_bit(hash);
            if (index) {
                for (auto* node = index->chain(hash); node; node = node->next) {
                    if (node->entry == entry && node->index == i) break;
                    if (node->hash == hash &&
                        atomic_entry_key(*node->entry, node->index).key_eq(key)) {
                        overlap = true;
                        break;
                    }
                }
                if (overlap) break;
                continue;
            }
            if (seen_bits & bit) {
                for (const AtomicSeenKey& seen : atomic_seen_keys_) {
                    if (seen.hash == hash && seen.key.key_eq(key)) {
                        overlap = true;
                        break;
                    }
                }
            }
            if (overlap) break;
            atomic_seen_keys_.push_back(AtomicSeenKey{hash, key});
            seen_bits |= bit;
        }
    }
    if (!overlap) {
        if (!atomic_prepare_rollback_capacity(first_unselected)) return false;
        atomic_pending_->cleanup_slow += occurrences;
        uint64_t promoted = 0;
        AtomicEntry* entry = atomic_pending_->head;
        while (entry != first_unselected) {
            AtomicEntry* next = entry->next;
            const bool aborted = entry->group_epoch && entry->group_aborted &&
                                 entry->group_aborted->load(std::memory_order_acquire);
            for (uint32_t i = 0; i < entry->count; i++) {
                const uint64_t hash = atomic_entry_hash(*entry, i);
                const Slice key = atomic_entry_key(*entry, i);
                KvObj* parked = entry->parked()[i];
                if (aborted) {
                    AtomicEntry* boundary = nullptr;
                    uint32_t boundary_index = 0;
                    const uint64_t bit = atomic_membership_bit(hash);
                    // MKOPT3: the key's first suffix occurrence from its chain (prefix marked).
                    if (index)
                        boundary = atomic_index_suffix_first(*index, hash, key, boundary_index);
                    else
                        for (AtomicEntry* scan = first_unselected; scan && !boundary;
                             scan = scan->next) {
                            if (!(scan->membership & bit)) continue;
                            for (uint32_t j = 0; j < scan->count; j++) {
                                if (atomic_entry_hash(*scan, j) == hash &&
                                    atomic_entry_key(*scan, j).key_eq(key)) {
                                    boundary = scan;
                                    boundary_index = j;
                                    break;
                                }
                            }
                        }
                    if (boundary) {
                        atomic_unprepare_deadline(parked);
                        KvObj* loser = boundary->parked()[boundary_index];
                        if (loser) atomic_gauge_sub(kvobj_size(loser));
                        if (loser != parked) (this->*retire)(loser);
                        boundary->parked()[boundary_index] = parked;
                    } else {
                        KvObj* physical = atomic_find_physical(hash, key);
                        if (physical != parked) {
                            if (__builtin_expect(atomic_tripwire_enabled(), false))
                                atomic_tripwire_collapse_write(hash, physical == nullptr,
                                                               parked == nullptr,
                                                               atomic_epoch(*entry));
                            restore_meta(parked);
                            KvObj* loser = (this->*exchange)(hash, key, parked);
                            if (loser != physical) std::abort();
                            (this->*retire)(loser);
                        }
                        if (parked) atomic_gauge_sub(kvobj_size(parked));
                    }
                } else if (parked) {
                    atomic_drop_displaced<ReadLocal>(*entry, i, parked);
                }
                entry->parked()[i] = nullptr;
                promoted++;
            }
            atomic_index_unlink(*entry);  // MKOPT3 item 1: grouped hashes, as below
            // Grouped hashes live in ScatterState; close before its last owner pin can drop.
            read_local_pending_unpublish(*entry);
            if (entry->group_refs && (!entry->owner_refs || --*entry->owner_refs == 0))
                entry->group_refs->fetch_sub(1, std::memory_order_release);
            if (atomic_records_freed_) owner_increment(*atomic_records_freed_);
            atomic_drop_live();
            atomic_unlink_conn(*entry);
            (this->*free_entry)(entry);
            entry = next;
        }
        atomic_pending_->head = first_unselected;
        if (first_unselected)
            first_unselected->prev = nullptr;
        else
            atomic_pending_->tail = nullptr;
        if (!atomic_pending_->live && !atomic_pending_->intents() && atomic_activity_)
            atomic_activity_->fetch_sub(1, std::memory_order_release);
        if (atomic_promotions_) owner_increment(*atomic_promotions_, promoted);
        return true;
    }

    // Phase 5: allocate the overlap map and reconstruct each key's winning candidate.
    // Install order and commit-ticket order may invert. Collapse
    // the prefix by committed argmax, then splice its winner into the first unselected
    // occurrence (or the physical table when no successor exists).
    const uint64_t candidates =
        index && !rollback ? occurrences - atomic_mark_unique_prefix(*index, first_unselected)
                           : occurrences;
    uint64_t table_cap = 8;
    if (candidates > UINT64_MAX / uint64_t{2}) return false;
    const uint64_t wanted_slots = candidates * uint64_t{2};
    while (table_cap < wanted_slots) {
        table_cap *= uint64_t{2};
        if (table_cap > UINT32_MAX) return false;
    }
    if (candidates > UINT64_MAX - candidates / uint64_t{2}) return false;
    const uint64_t retire_slots = candidates + candidates / uint64_t{2};
    if (candidates > atomic_collapse_keys_.max_size() ||
        table_cap > atomic_collapse_slots_.max_size() ||
        retire_slots > atomic_collapse_retire_.max_size())
        return false;
    try {
        atomic_collapse_keys_.clear();
        atomic_collapse_keys_.reserve(static_cast<size_t>(candidates));
        atomic_collapse_slots_.assign(static_cast<size_t>(table_cap), AtomicCollapseSlot{});
        atomic_collapse_retire_.clear();
        atomic_collapse_retire_.reserve(static_cast<size_t>(retire_slots));
    } catch (const std::bad_alloc&) {
        return false;
    }
    atomic_pending_->cleanup_slow += occurrences;
    const uint32_t table_mask = static_cast<uint32_t>(table_cap - 1);
    auto key_index = [&](uint64_t hash, Slice key, KvObj* base) -> uint32_t {
        uint32_t slot = static_cast<uint32_t>(mix64(hash)) & table_mask;
        for (;;) {
            AtomicCollapseSlot& item = atomic_collapse_slots_[slot];
            if (!item.index) {
                atomic_collapse_keys_.push_back(AtomicCollapseKey{hash, key, base});
                item.hash = hash;
                item.index = static_cast<uint32_t>(atomic_collapse_keys_.size());
                return item.index - 1;
            }
            AtomicCollapseKey& found = atomic_collapse_keys_[item.index - 1];
            if (item.hash == hash && found.key.key_eq(key)) return item.index - 1;
            slot = (slot + 1) & table_mask;
        }
    };
    auto consider = [&](AtomicCollapseKey& key, AtomicEntry& owner, KvObj* candidate) {
        const bool aborted = owner.group_epoch && owner.group_aborted &&
                             owner.group_aborted->load(std::memory_order_acquire);
        if (aborted) return;
        uint64_t epoch = atomic_epoch(owner);
        // For one connection on this key, list order is program order: owner tasks are posted to
        // this shard in arrival order and drained in order, with parked tasks holding later
        // same-key tasks behind them. A later same-key command cannot install ahead of an
        // earlier one on this owner. A wide MSET/DEL can wait on its last shard while a later
        // MULTI/EXEC obtains a ticket first; raw ticket ranking could then restore the older
        // group over an acknowledged transaction.
        // When consecutive considered records share a connection, raise the later epoch to
        // the preceding epoch. Different-connection comparisons keep their ticket ordering.
        if (key.prev_set && owner.origin_conn_id == key.prev_conn_id && epoch < key.prev_epoch)
            epoch = key.prev_epoch;
        key.prev_conn_id = owner.origin_conn_id;
        key.prev_epoch = epoch;
        key.prev_set = true;
        if (!key.winner_set || epoch >= key.winner_epoch) {
            key.winner = candidate;
            key.winner_epoch = epoch;
            key.winner_set = true;
        }
    };
    for (AtomicEntry* entry = atomic_pending_->head; entry != first_unselected;
         entry = entry->next) {
        if (entry->range_padding & kCollapseUnique) continue;
        for (uint32_t i = 0; i < entry->count; i++) {
            const uint64_t hash = atomic_entry_hash(*entry, i);
            const Slice key = atomic_entry_key(*entry, i);
            const uint32_t index = key_index(hash, key, entry->parked()[i]);
            AtomicCollapseKey& collapse = atomic_collapse_keys_[index];
            if (collapse.previous) consider(collapse, *collapse.previous, entry->parked()[i]);
            collapse.previous = entry;
        }
    }

    uint32_t restore = 0;
    for (AtomicCollapseKey& key : atomic_collapse_keys_) {
        const uint64_t bit = atomic_membership_bit(key.hash);
        // MKOPT3: the key's first suffix occurrence from its chain (prefix marked).
        if (index)
            key.boundary = atomic_index_suffix_first(*index, key.hash, key.key, key.boundary_index);
        else
            for (AtomicEntry* scan = first_unselected; scan && !key.boundary; scan = scan->next) {
                if (!(scan->membership & bit)) continue;
                for (uint32_t i = 0; i < scan->count; i++) {
                    if (atomic_entry_hash(*scan, i) == key.hash &&
                        atomic_entry_key(*scan, i).key_eq(key.key)) {
                        key.boundary = scan;
                        key.boundary_index = i;
                        break;
                    }
                }
            }
        key.physical = key.boundary ? key.boundary->parked()[key.boundary_index]
                                    : atomic_find_physical(key.hash, key.key);
        consider(key, *key.previous, key.physical);
        if (!key.winner_set) key.winner = key.base;
        if (!key.boundary && key.winner && !key.physical) restore++;
    }
    if (restore && !atomic_take_capacity(restore)) return false;

    for (AtomicCollapseKey& key : atomic_collapse_keys_) {
        if (key.boundary || key.physical == key.winner || atomic_prepare_deadline(key.winner))
            continue;
        for (AtomicCollapseKey& undo : atomic_collapse_keys_)
            if (!undo.boundary && undo.physical != undo.winner)
                atomic_unprepare_deadline(undo.winner);
        return false;
    }

    // Phase 6: install winners, then retire the deduplicated losing objects.
    for (AtomicCollapseKey& key : atomic_collapse_keys_) {
        if (key.boundary) {
            KvObj*& slot = key.boundary->parked()[key.boundary_index];
            if (slot != key.winner) {
                if (__builtin_expect(atomic_tripwire_enabled(), false))
                    atomic_tripwire_collapse_write(key.hash, slot == nullptr, key.winner == nullptr,
                                                   key.winner_epoch);
                if (slot) {
                    atomic_gauge_sub(kvobj_size(slot));
                    atomic_collapse_retire_.push_back(slot);
                }
                slot = key.winner;
            }
        } else if (key.physical != key.winner) {
            if (__builtin_expect(atomic_tripwire_enabled(), false))
                atomic_tripwire_collapse_write(key.hash, key.physical == nullptr,
                                               key.winner == nullptr, key.winner_epoch);
            restore_meta(key.winner);
            key.physical_loser = (this->*exchange)(key.hash, key.key, key.winner);
            if (key.physical_loser != key.physical) std::abort();
        }
    }
    for (AtomicEntry* entry = atomic_pending_->head; entry != first_unselected;
         entry = entry->next) {
        if (entry->range_padding & kCollapseUnique) continue;
        for (uint32_t i = 0; i < entry->count; i++) {
            KvObj* parked = entry->parked()[i];
            if (!parked) continue;
            AtomicCollapseKey& key = atomic_collapse_keys_[key_index(
                atomic_entry_hash(*entry, i), atomic_entry_key(*entry, i), nullptr)];
            if (!(key.boundary && parked == key.winner)) atomic_gauge_sub(kvobj_size(parked));
            if (parked != key.winner) atomic_collapse_retire_.push_back(parked);
            entry->parked()[i] = nullptr;
        }
    }
    for (AtomicCollapseKey& key : atomic_collapse_keys_)
        if (key.physical_loser) atomic_collapse_retire_.push_back(key.physical_loser);
    std::sort(atomic_collapse_retire_.begin(), atomic_collapse_retire_.end());
    atomic_collapse_retire_.erase(
        std::unique(atomic_collapse_retire_.begin(), atomic_collapse_retire_.end()),
        atomic_collapse_retire_.end());
    for (KvObj* object : atomic_collapse_retire_) (this->*retire)(object);

    // Phase 7: close filter cells before dropping group pins and unlinking the prefix.
    AtomicEntry* entry = atomic_pending_->head;
    uint32_t freed_entries = 0;
    while (entry != first_unselected) {
        AtomicEntry* next = entry->next;
        // All preflight and installation succeeded. Use Phase 3's retirement
        // for the isolated objects, with the same read-local sink and gauge.
        if (entry->range_padding & kCollapseUnique) {
            if (KvObj* parked = std::exchange(entry->parked()[0], nullptr))
                atomic_drop_displaced<ReadLocal>(*entry, 0, parked);
        }
        atomic_index_unlink(*entry);  // MKOPT3 item 1: grouped hashes, as below
        // Grouped hashes live in ScatterState; close before its last owner pin can drop.
        read_local_pending_unpublish(*entry);
        if (entry->group_refs && (!entry->owner_refs || --*entry->owner_refs == 0))
            entry->group_refs->fetch_sub(1, std::memory_order_release);
        if (atomic_records_freed_) owner_increment(*atomic_records_freed_);
        freed_entries++;
        atomic_unlink_conn(*entry);
        (this->*free_entry)(entry);
        entry = next;
    }
    atomic_pending_->head = first_unselected;
    if (first_unselected)
        first_unselected->prev = nullptr;
    else
        atomic_pending_->tail = nullptr;
    atomic_drop_live(freed_entries);
    if (!atomic_pending_->live && !atomic_pending_->intents() && atomic_activity_)
        atomic_activity_->fetch_sub(1, std::memory_order_release);
    if (atomic_promotions_) owner_increment(*atomic_promotions_, occurrences);
    return true;
}
// Cleanup from any place in the list (docs/design/versions.md, "When a value goes"). The prefix walk
// above stops at the first record that has to stay: its write is undecided, for example because
// another owner of it is busy, or a read point still needs what it holds. The records behind it do
// not have to wait with it. Each goes by the same rule:
// - a refused write takes back what it installed;
// - a decided write below every read point goes with the value that nobody can ask for any more.
//   For its oldest record of a key that is the value it replaced. Behind an older record of the
//   key it is its own value, once the next version is below every read point too; what it holds is
//   then the older record's value, and passes on to the next one.
// No later version of the key may have a lower ticket: it would outrank what is left. A connection
// never writes a key while an earlier write of its own to it is undecided (its task parks), so
// here its order is the order of the tickets.
struct AtomicAround {
    bool behind = false;           // an older record of the key is in the list
    AtomicEntry* newer = nullptr;  // the next record of the key
    uint32_t newer_index = 0;
    bool twice = false;  // the record itself names the key more than once
};
AtomicAround atomic_around(const AtomicKeyIndex& index, const AtomicEntry& entry, uint32_t i,
                           bool look_for_twice = false) const {
    AtomicAround around;
    const uint64_t hash = atomic_entry_hash(entry, i);
    const Slice key = atomic_entry_key(entry, i);
    const AtomicIndexNode* const here =
        atomic_index_node(index.buckets[index.bucket_of(hash)], entry, i);
    // Another record's name of the key. The names of one record lie side by side in the chain. They can
    // be gone already, except on the first look.
    const auto other = [&](const AtomicIndexNode* node) {
        if (node->hash != hash) return false;
        if (node->entry != &entry) return atomic_entry_key(*node->entry, node->index).key_eq(key);
        if (look_for_twice) around.twice |= atomic_entry_key(entry, node->index).key_eq(key);
        return false;
    };
    for (const AtomicIndexNode* node = here->prev; node && !around.behind; node = node->prev)
        around.behind = other(node);
    for (const AtomicIndexNode* node = here->next; node; node = node->next)
        if (other(node)) {
            around.newer = node->entry;
            around.newer_index = node->index;
            break;
        }
    return around;
}
// Has its command given it up? Ask after its ticket (atomic_epoch): a command that has failed can still get
// one, with its batch or with the EXEC around it, and has said so before.
static bool atomic_refused(const AtomicEntry& entry) {
    return entry.group_epoch && entry.group_aborted &&
           entry.group_aborted->load(std::memory_order_acquire);
}
bool atomic_may_leave(const AtomicKeyIndex& index, const AtomicEntry& entry, uint64_t floor,
                      uint64_t cleanup_cutoff, AtomicAround& first) const {
    const uint64_t epoch = atomic_epoch(entry);
    for (uint32_t i = 0; i < entry.count; ++i) {
        const uint64_t hash = atomic_entry_hash(entry, i);
        Slice key;
        bool have_key = false, passed = false, needs_next = false;
        for (const AtomicIndexNode* node = index.chain(hash); node; node = node->next) {
            if (node->hash != hash) continue;
            const AtomicEntry& other = *node->entry;
            if (&other == &entry) {
                if (passed) return false;  // names the key twice: left to the prefix walk
                passed = true;
                continue;
            }
            // One older occurrence suffices. After this record only the
            // immediate successor for a handoff and lower tickets matter.
            // In particular an ordered suffix need not fetch every key.
            if (!passed && needs_next) continue;
            const uint64_t ticket = passed && !atomic_refused(other) ? atomic_epoch(other) : 0;
            if (passed && !needs_next && (!ticket || ticket >= epoch)) continue;
            if (!have_key) {
                key = atomic_entry_key(entry, i);
                have_key = true;
            }
            if (!atomic_entry_key(other, node->index).key_eq(key)) continue;
            if (!passed) {
                needs_next = true;
                continue;
            }
            if (ticket && ticket < epoch) return false;
            if (!ticket || ticket >= floor || ticket > cleanup_cutoff) return false;
            // The owner keeps the index unchanged until the handoff. Save
            // the first answer, enough for every single-key record.
            if (!i) first = {true, node->entry, node->index};
            needs_next = false;
        }
        if (needs_next) return false;  // no successor to take the parked value
    }
    return true;
}
// Takes back what a refused write installed. False: no room to put a value back, or a key named
// twice. The prefix walk or a later sweep does it.
template <bool ReadLocal>
bool atomic_withdraw(const AtomicKeyIndex& index, AtomicEntry& entry) {
    constexpr auto retire =
        ReadLocal ? &FlatStore::retire_detached_obj_read_local : &FlatStore::retire_detached_obj;
    constexpr auto exchange = ReadLocal ? &FlatStore::atomic_exchange_physical_read_local
                                        : &FlatStore::atomic_exchange_physical;
    uint32_t restore = 0;
    for (uint32_t i = 0; i < entry.count; ++i) {
        const AtomicAround around = atomic_around(index, entry, i, true);
        if (around.twice) return false;
        if (around.newer) continue;
        const uint64_t hash = atomic_entry_hash(entry, i);
        restore += entry.parked()[i] && !atomic_find_physical(hash, atomic_entry_key(entry, i));
    }
    if (restore && !atomic_take_capacity(restore)) return false;
    for (uint32_t i = 0; i < entry.count; ++i) {
        if (atomic_around(index, entry, i).newer || atomic_prepare_deadline(entry.parked()[i]))
            continue;
        while (i--)
            if (!atomic_around(index, entry, i).newer) atomic_unprepare_deadline(entry.parked()[i]);
        return false;
    }
    for (uint32_t i = 0; i < entry.count; ++i) {
        const AtomicAround around = atomic_around(index, entry, i);
        KvObj* const parked = std::exchange(entry.parked()[i], nullptr);
        if (around.newer) {
            KvObj* const installed =
                std::exchange(around.newer->parked()[around.newer_index], parked);
            if (installed) atomic_gauge_sub(kvobj_size(installed));
            if (installed != parked) (this->*retire)(installed);
            continue;
        }
        const uint64_t hash = atomic_entry_hash(entry, i);
        const Slice key = atomic_entry_key(entry, i);
        KvObj* const installed = atomic_find_physical(hash, key);
        if (installed != parked) {
            restore_meta(parked);
            if ((this->*exchange)(hash, key, parked) != installed) std::abort();
            (this->*retire)(installed);
        }
        if (parked) atomic_gauge_sub(kvobj_size(parked));
    }
    return true;
}
template <bool ReadLocal>
uint32_t atomic_release_behind_impl(uint64_t floor, uint64_t cleanup_cutoff, uint32_t budget,
                                    uint32_t& visits) {
    constexpr auto free_entry =
        ReadLocal ? &FlatStore::atomic_free_entry_read_local : &FlatStore::atomic_free_entry;
    // A list too short to have an index is no pile.
    if (!budget || !atomic_pending_ || !atomic_pending_->live || atomic_pending_->ranges ||
        !atomic_index_ready())
        return 0;
    AtomicKeyIndex& index = *atomic_index();
    AtomicEntry* const head = atomic_pending_->head;
    // The prefix walk has just left this head. In a steady flow the next sweep takes it, and all
    // behind it for less than this walk costs. Only a head that was there at the last sweep is stuck.
    if (std::exchange(index.stuck, head) != head) {
        index.sweep = nullptr;
        return 0;
    }
    const auto freed_records = [&] {
        return atomic_records_freed_ ? owner_load(*atomic_records_freed_) : 0;
    };
    AtomicEntry* seen = index.resume(head, floor, cleanup_cutoff,
                                     atomic_records_freed_ && index.sweep_freed == freed_records());
    uint32_t freed = 0;
    uint64_t occurrences = 0;
    while (AtomicEntry* const entry = budget ? seen->next : nullptr) {
        --budget;
        ++visits;
        const uint64_t epoch = atomic_epoch(*entry);
        const bool refused = atomic_refused(*entry);
        if (!refused && epoch && (epoch >= floor || epoch > cleanup_cutoff)) {
            // Installation order need not be ticket order. Account for each new record,
            // even after the first one above the bound, before skipping a settled run.
            index.sweep_min = std::min(index.sweep_min, epoch);
            seen = entry;
            continue;
        }
        AtomicAround first;
        const bool leaves =
            refused ? atomic_withdraw<ReadLocal>(index, *entry)
                    : epoch && entry->count &&
                          atomic_may_leave(index, *entry, floor, cleanup_cutoff, first);
        if (!leaves) {
            index.keep(seen, epoch, refused, floor);
            seen = entry;
            continue;
        }
        if (!refused)
            for (uint32_t i = 0; i < entry->count; i++) {
                KvObj* gone = std::exchange(entry->parked()[i], nullptr);
                AtomicEntry* from = entry;
                uint32_t place = i;
                const AtomicAround around = i ? atomic_around(index, *entry, i) : first;
                if (around.behind) {
                    from = around.newer;
                    place = around.newer_index;
                    gone = std::exchange(from->parked()[place], gone);
                }
                if (gone) atomic_drop_displaced<ReadLocal>(*from, place, gone);
            }
        if (!refused) atomic_note_cleaned(std::min(cleanup_cutoff, floor - 1));
        occurrences += entry->count;
        atomic_index_unlink(*entry);
        // Grouped hashes live in ScatterState; close before its last owner pin can drop.
        read_local_pending_unpublish(*entry);
        if (entry->group_refs && (!entry->owner_refs || --*entry->owner_refs == 0))
            entry->group_refs->fetch_sub(1, std::memory_order_release);
        if (atomic_records_freed_) owner_increment(*atomic_records_freed_);
        seen->next = entry->next;  // never the head
        if (entry->next)
            entry->next->prev = seen;
        else
            atomic_pending_->tail = seen;
        atomic_drop_live();
        atomic_unlink_conn(*entry);
        (this->*free_entry)(entry);
        ++freed;
        index.sweep_again = true;  // an earlier record can have waited for this one
    }
    index.sweep = seen;
    index.sweep_freed = freed_records();
    if (freed) {
        atomic_pending_->cleanup_fast += occurrences;
        if (atomic_promotions_) owner_increment(*atomic_promotions_, occurrences);
    }
    return freed;
}
uint32_t atomic_release_behind(uint64_t floor, uint64_t cleanup_cutoff, uint32_t budget,
                               uint32_t& visits) {
    if (__builtin_expect(read_local_enabled_, false))
        return atomic_release_behind_impl<true>(floor, cleanup_cutoff, budget, visits);
    return atomic_release_behind_impl<false>(floor, cleanup_cutoff, budget, visits);
}
void atomic_promote_all_for_shutdown() {
    if (slot_promises()) std::abort();  // no pass outlives the workers
    if (!atomic_pending_) return;
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next)
        if (entry->group_epoch && atomic_epoch(*entry) == 0 && entry->group_aborted)
            entry->group_aborted->store(true, std::memory_order_relaxed);
    // No observer survives shutdown; remove range lifetimes before reclaiming
    // the ordinary chains and the physical tables.
    for (auto* entry = atomic_pending_->head; entry;) {
        auto* next = entry->next;
        if (entry->namespace_range) atomic_flush_release(entry);
        entry = next;
    }
    if (atomic_pending_->live && !atomic_collapse(UINT64_MAX, UINT64_MAX)) std::abort();
    atomic_destroy_pending();
    atomic_version_bytes_ = 0;
}

// Owner-written atomic state through atomic_read_origin_conn_id_. Foreign probes use
// atomic_pending_ in flatstore.h's topology range, not these accounting/scratch fields.
// FlatStoreLayoutLock keeps those named ranges at least 64 offset bytes apart; maintain
// its endpoints when adding fields on either side.
size_t atomic_version_bytes_ = 0;
std::vector<AtomicCollapseKey> atomic_collapse_keys_;
std::vector<AtomicCollapseSlot> atomic_collapse_slots_;
std::vector<KvObj*> atomic_collapse_retire_;
std::vector<AtomicSeenKey> atomic_seen_keys_;
uint64_t atomic_read_epoch_ = UINT64_MAX;
// LAST owner-written word of the atomic block; FlatStoreLayoutLock::atomic_owner_last names it.
uint64_t atomic_read_origin_conn_id_ = 0;

// Counter bindings and ticket callback, installed by bind_atomic_state during shard setup.
// The 80-byte binding range separates atomic owner state from foreign topology. The
// atomic_separator_first assertion fixes its start at the end of the named owner range;
// it does not detect per-operation writes to fields inside this separator.
AtomicTicketFn atomic_ticket_fn_ = nullptr;
void* atomic_ticket_ctx_ = nullptr;
std::atomic<uint64_t>* atomic_activity_ = nullptr;
std::atomic<uint64_t>* atomic_script_intents_ = nullptr;
uint64_t* atomic_predecessor_reads_ = nullptr;
uint64_t* atomic_chain_max_ = nullptr;
uint64_t* atomic_promotions_ = nullptr;
uint64_t* atomic_records_freed_ = nullptr;
uint64_t* atomic_entries_ = nullptr;
// Bound counter target: atomic_gauge_sub increments it on clamping; INFO reports it.
uint64_t* atomic_gauge_underflows_ = nullptr;

public:
#include "flatstore_flush.inc"

// May a read replace or remove the value that it has found, without a version of its own? It reaps
// fields whose time is up, and PFCOUNT stores its count. Not while an undecided group of somebody
// else covers the key. And not while the record of any group, decided or not, takes the name of the
// key from this very object (KeyRef::stable_object): it has to stay until the record is gone.
// The caller holds shard ownership; another thread may publish a group decision, but does not
// install or move this owner's local objects. This predicate is separate from the resolver and
// ordinary string bodies.
bool atomic_read_owns_value(uint64_t hash, Slice key, const KvObj* value) const {
    if (!atomic_has_record(hash, key)) return true;
    if (atomic_find_physical(hash, key) != value) return false;
    const uint64_t bit = atomic_membership_bit(hash);
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        if (!(entry->membership & bit)) continue;
        const bool undecided =
            entry->group_epoch && entry->origin_conn_id != atomic_read_origin_conn_id_ &&
            entry->group_epoch->load(std::memory_order_acquire) == 0 &&
            !(entry->group_aborted && entry->group_aborted->load(std::memory_order_acquire));
        if (undecided && atomic_range_covers(*entry, key)) return false;
        if (!undecided && (entry->plain() || entry->copied_group_keys || entry->namespace_range))
            continue;
        for (uint32_t i = 0; i < entry->count; ++i) {
            if (atomic_entry_hash(*entry, i) != hash) continue;
            const Slice name = atomic_entry_key(*entry, i);
            if (name.key_eq(key) && (undecided || name.p == value->key().p)) return false;
        }
    }
    return true;
}
