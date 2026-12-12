// FlatStore's owner-local epoch-MVCC methods and state. Included inside the class in
// flatstore.h, in every translation unit using it; this is not a standalone header.
// Entries retain displaced objects and group references until collapse/shutdown releases
// them. Group epochs/abort flags are acquire-loaded; entry lists and accounting are owner
// state. Armed physical exchanges release-publish slots inside a topology bracket, and
// retired objects reach the owner's QSBR sink before reuse. Preparation may fail; cleanup can
// defer for an undecided entry, snapshot capture, capacity/allocation failure or a ticket at or
// above atomic_read_floor(). That floor protects registered scatter/transaction snapshots;
// plain-read cuts are unregistered and do not hold cleanup back. See
// /home/user/Projects/round6-read/atomic-torn-plain-read-analysis.md for that limitation.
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
        std::free(intent);
        if (!atomic_pending_->script_intent_count) std::abort();
        atomic_pending_->script_intent_count--;
        released = true;
    }
    if (!released) return;
    if (atomic_script_intents_) atomic_script_intents_->fetch_sub(1, std::memory_order_release);
    if (!atomic_pending_->script_intent_count && !atomic_pending_->live && atomic_activity_)
        atomic_activity_->fetch_sub(1, std::memory_order_release);
}

// Shard ownership hand-off (collapse11). A group record's owner_refs names the counter of the
// executor that installed it (OwnerRecordRefs / MultiOwnerRecordRefs::nodes in the group's state);
// that executor counts its records there without atomics, and the counter's drop to zero releases
// its one reference on the state (group_refs). Records travel with their shard, so after an LB or
// FLIP transfer the NEW owner's atomic_collapse would decrement the OLD owner's counter while the
// old owner decrements it for the same group's records on the shards it kept: a lost decrement
// leaves the state referenced forever, and the owner that does not reach zero publishes nothing to
// the state's reaper. Server::adopt_shard_owner_state calls this for every moved shard while every
// executor is held at its drain acknowledgement: each pending record takes its own group reference
// (the form of records without an owner counter) and returns its share of the old counter,
// releasing the old owner's reference if it was that counter's last record. The new reference is
// taken first, so group_refs never passes through zero. Returns the records converted.
uint32_t atomic_rehome_owner_refs() {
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
    if (auto* marks = strict_marks_ensure()) order::KeyMarks::bump(marks->bucket[order::KeyMarks::index(hash)]);
#endif
#else
    (void)hash; // negative-control: the former invocation serial no longer exists
#endif
}
// A lookup outside a declared read may precede an in-place edit of the
// returned object (HSET, LPUSH, INCR, SETRANGE ...): count it as a change.
void strict_mark_lookup(uint64_t hash) const {
#ifndef TOMO_STRICT4MK_NC_NO_INPLACE_MARK
    if (!order::lookup_read_depth) strict_mark_key(hash);
#else
    (void)hash; // negative-control: in-place edits leave the mark unchanged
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
    return static_cast<int64_t>(std::atomic_ref<uint64_t>(
        atomic_pending_->census_reserved[1]).load(std::memory_order_acquire));
}
void strict_expired(int64_t now) {
    if (now <= strict_expired_through()) return;
    // Also invalidate a read-local capture taken before this expired answer.
    // The existing topology bracket is nestable; it never waits for readers.
    ReadLocalTableGuard publication(*this, read_local_enabled_);
    std::atomic_ref<uint64_t>(atomic_pending_->census_reserved[1])
        .store(static_cast<uint64_t>(now), std::memory_order_release);
}
bool strict_local_ttl_refused(const KvObj* object) const {
    const auto flags = object->read_local_flags();
    if (!(flags & KvObjFlags::HasTtl)) return false;
    const auto at = object->read_local_expire_at_ms(flags);
    if (at < 0) return false;
    // Fresh clock sampling bounds quantization, not scheduler suspension.
    // The sticky owner watermark handles arbitrarily lagging cached clocks.
    return at < strict_expired_through() ||
           at <= order::read_wall_ms() + order::kExpirySkewMarginMs;
}
// Whole-shard pins (broad readers, scripts) and key pins (claimed fallback
// readers, F4). A key pin is a counting cell: a collision only delays a reap.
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
        return false; // caller unpins the whole shard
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
        if (needed) ++atomic_pending_->cancel_walks_taken;
        else ++atomic_pending_->cancel_walks_skipped;
    }
    return needed;
}
uint64_t atomic_cancel_targets() const { return atomic_pending_ ? atomic_pending_->cancel_targets : 0; }
uint64_t atomic_cancel_walks_skipped() const { return atomic_pending_ ? atomic_pending_->cancel_walks_skipped : 0; }
uint64_t atomic_cancel_walks_taken() const { return atomic_pending_ ? atomic_pending_->cancel_walks_taken : 0; }
uint32_t atomic_pending_entries() const { return atomic_pending_ ? atomic_pending_->live : 0; }
uint64_t atomic_cleanup_fast() const { return atomic_pending_ ? atomic_pending_->cleanup_fast : 0; }
uint64_t atomic_cleanup_slow() const { return atomic_pending_ ? atomic_pending_->cleanup_slow : 0; }
bool atomic_has_record(uint64_t hash, Slice key) const { return atomic_key_pending(hash, key); }
template <typename Visit>
[[gnu::cold, gnu::noinline]]
void atomic_visit_range_key(AtomicEntry& entry, Slice key, Visit& visit) {
    if (atomic_range_covers(entry, key)) visit(entry);
}
template <typename Visit>
__attribute__((noinline)) void atomic_visit_key_groups(uint64_t hash, Slice key, Visit&& visit) {
    if (!atomic_pending_) return;
    const uint64_t bit = atomic_membership_bit(hash);
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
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
bool atomic_has_script_intent(uint64_t hash, Slice key) const {
    if (!atomic_pending_ || !atomic_pending_->script_intent_count) return false;
    for (AtomicScriptIntent* intent = atomic_pending_->script_intents; intent;
         intent = intent->next) {
        if (intent->hash == hash && intent->key_ns == key.ns && intent->key_len == key.n &&
            bytes_equal(intent->key_data(), key.p, key.n))
            return true;
    }
    return false;
}
// Version admission covers both pending records and script intents. A cross-owner script
// PIN needs every subsequent write on its declared keys to leave an epoch for APPLY-side
// validation, even when the key has no version record yet. Callers deciding whether to
// materialize a plain version use this shared predicate.
[[gnu::always_inline]] bool atomic_needs_version(uint64_t hash, Slice key) const {
    return atomic_has_record(hash, key) || atomic_has_script_intent(hash, key);
}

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
bool atomic_script_pin(uint64_t hash, Slice key) {
    if (!atomic_ensure_pending()) return false;
    for (AtomicScriptIntent* intent = atomic_pending_->script_intents; intent;
         intent = intent->next) {
        if (intent->kind != 0 || intent->hash != hash || intent->key_ns != key.ns ||
            intent->key_len != key.n || !bytes_equal(intent->key_data(), key.p, key.n))
            continue;
        intent->refs++;
        return true;
    }
    const size_t bytes = sizeof(AtomicScriptIntent) + key.n;
    void* memory = std::malloc(bytes);
    if (!memory) return false;
    auto* intent = new (memory) AtomicScriptIntent;
    intent->hash = hash;
    intent->refs = 1;
    intent->key_len = key.n;
    intent->key_ns = key.ns;
    if (key.n) std::memcpy(intent->key_data(), key.p, key.n);
    const bool first_activity =
        atomic_pending_->live == 0 && atomic_pending_->script_intent_count == 0;
    const bool first_pin = !atomic_has_script_pins();
    intent->next = atomic_pending_->script_intents;
    atomic_pending_->script_intents = intent;
    atomic_pending_->script_intent_count++;
    if (first_pin && atomic_script_intents_)
        atomic_script_intents_->fetch_add(1, std::memory_order_release);
    if (first_activity && atomic_activity_)
        atomic_activity_->fetch_add(1, std::memory_order_release);
    return true;
}

void atomic_script_unpin(uint64_t hash, Slice key) {
    if (!atomic_pending_) std::abort();
    AtomicScriptIntent** link = &atomic_pending_->script_intents;
    while (*link) {
        AtomicScriptIntent* intent = *link;
        if (intent->kind != 0 || intent->hash != hash || intent->key_ns != key.ns ||
            intent->key_len != key.n || !bytes_equal(intent->key_data(), key.p, key.n)) {
            link = &intent->next;
            continue;
        }
        if (!intent->refs) std::abort();
        if (--intent->refs) return;
        *link = intent->next;
        std::free(intent);
        if (!atomic_pending_->script_intent_count) std::abort();
        atomic_pending_->script_intent_count--;
        if (!atomic_has_script_pins() && atomic_script_intents_)
            atomic_script_intents_->fetch_sub(1, std::memory_order_release);
        if (!atomic_pending_->script_intent_count && !atomic_pending_->live && atomic_activity_)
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
int atomic_unit_pin(const UnitRef& unit, uint64_t hash, Slice key, bool wildcard = false) {
#if TOMO_STRICT_BUILD
    order::assert_install("unit intent install");
#endif
    if (!atomic_ensure_pending()) return -1;
    AtomicScriptIntent** insertion = &atomic_pending_->script_intents;
    while (*insertion && (*insertion)->kind == 0) insertion = &(*insertion)->next;
    for (auto* intent = *insertion; intent; intent = intent->next) {
        if (atomic_intent_unit(*intent).unit != unit.unit) continue;
        if (intent->kind == 2 ||
            (!wildcard && intent->hash == hash && intent->key_ns == key.ns &&
             intent->key_len == key.n && bytes_equal(intent->key_data(), key.p, key.n)))
            return 0;
    }
    const size_t bytes = sizeof(UnitRef) + sizeof(AtomicScriptIntent) + (wildcard ? 0 : key.n);
    void* memory = std::malloc(bytes);
    if (!memory) return -1;
    auto* ref = new (memory) UnitRef(unit);
    auto* intent = new (ref + 1) AtomicScriptIntent;
    intent->kind = wildcard ? 2 : 1;
    intent->key_ns = wildcard ? UINT32_MAX : key.ns;
    intent->hash = hash;
    intent->refs = 1;
    intent->key_len = wildcard ? 0 : key.n;
    if (!wildcard && key.n) std::memcpy(intent->key_data(), key.p, key.n);
    const bool first_activity =
        atomic_pending_->live == 0 && atomic_pending_->script_intent_count == 0;
    intent->next = *insertion;
    *insertion = intent;
    ++atomic_pending_->script_intent_count;
    if (unit.unit_kind == UnitRef::Kind::Txn) ++atomic_pending_->cancel_targets;
    if (first_activity && atomic_activity_)
        atomic_activity_->fetch_add(1, std::memory_order_release);
    return 1;
}

template <typename Predicate>
uint32_t atomic_remove_unit_intents(Predicate&& remove) {
    if (!atomic_pending_) return 0;
    uint32_t removed = 0;
    auto** link = &atomic_pending_->script_intents;
    while (*link) {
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
        atomic_free_unit_intent(&atomic_intent_unit(*intent));
        if (!atomic_pending_->script_intent_count) std::abort();
        --atomic_pending_->script_intent_count;
        ++removed;
    }
    if (removed && !atomic_pending_->script_intent_count && !atomic_pending_->live &&
        atomic_activity_)
        atomic_activity_->fetch_sub(1, std::memory_order_release);
    return removed;
}
uint32_t atomic_unit_unpin(const void* unit, bool keys_only = false) {
    return atomic_remove_unit_intents([&](const UnitRef& ref) {
        return ref.unit == unit &&
               (!keys_only || reinterpret_cast<const AtomicScriptIntent*>(&ref + 1)->kind != 2);
    });
}
uint32_t atomic_cleanup_unit_intents() {
    return atomic_remove_unit_intents([](const UnitRef& ref) {
        return ref.epoch->load(std::memory_order_acquire) != 0 ||
               ref.aborted->load(std::memory_order_acquire);
    });
}
template <typename Visit>
void atomic_visit_unit_intents(uint64_t hash, Slice key, bool wildcard, Visit&& visit) {
    if (!atomic_pending_) return;
    for (auto* intent = atomic_pending_->script_intents; intent; intent = intent->next) {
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
    for (auto* entry = atomic_pending_->tail; entry; entry = entry->prev) {
        TOMO_EXEC1S_VISIT();
        if (!(entry->membership & bit)) continue;
        for (uint32_t i = 0; i < entry->count; ++i)
            if (atomic_entry_hash(*entry, i) == hash && atomic_entry_key(*entry, i).key_eq(key))
                return entry->plain() && entry->group_epoch == epoch &&
                       entry->group_aborted == aborted;
    }
    return false;
}
// A conservative blind-group count: includes script/TO-B/EXEC children.
// Those extra positives cost a scan, never remove a required one.
bool atomic_may_have_blind_records() const {
    return atomic_pending_ && (atomic_pending_->group_records || atomic_pending_->live >= 256);
}
template <typename Visit>
void atomic_visit_unit_records(uint64_t hash, Slice key, bool wildcard, Visit&& visit) {
    if (!atomic_pending_) return;
    const uint64_t bit = atomic_membership_bit(hash);
    for (auto* entry = atomic_pending_->head; entry; entry = entry->next) {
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
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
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
    const uint64_t bit = atomic_membership_bit(hash);
    const uint32_t bucket = static_cast<uint32_t>(mix64(origin_conn_id)) & 63;
    for (AtomicEntry* entry = atomic_pending_->conn_heads[bucket]; entry;
         entry = entry->conn_next) {
        if (!(entry->membership & bit) || !entry->group_epoch ||
            entry->origin_conn_id != origin_conn_id || entry->group == ignore_group)
            continue;
        if (entry->group_epoch->load(std::memory_order_acquire) != 0) continue;
        if (entry->group_aborted && entry->group_aborted->load(std::memory_order_acquire)) continue;
        if (__builtin_expect(!entry->count, false)) {
            if (atomic_flush_covers(*entry, key)) return true;
            continue;
        }
        for (uint32_t i = 0; i < entry->count; i++)
            if (atomic_entry_hash(*entry, i) == hash && atomic_entry_key(*entry, i).key_eq(key))
                return true;
    }
    return false;
}
template <typename KeyAt>
bool atomic_group_has_own_undecided(const ScatterState* group, uint32_t count,
                                    uint64_t origin_conn_id, uint64_t membership,
                                    KeyAt&& key_at) const {
    if (!atomic_pending_ || !group || !count) return false;
    if (!membership)
        for (uint32_t i = 0; i < count; i++) membership |= atomic_membership_bit(key_at(i).first);
#if TOMO_STRICT_BUILD
    // MKOPT3: with a valid index and no range linked, the same question from the keys' chains (a
    // linked record of this connection is in its connection bucket and, holding the key, in the
    // key's chain): an undecided, unaborted record of another unit of this connection on a key.
    if (const AtomicKeyIndex* index = atomic_index_ready(); index && !atomic_pending_->ranges) {
        for (uint32_t i = 0; i < count; i++) {
            const auto [hash, key] = key_at(i);
            if (!(membership & atomic_membership_bit(hash))) continue;
            for (const AtomicIndexNode* node = index->chain(hash); node; node = node->next) {
                const AtomicEntry* entry = node->entry;
                if (node->hash != hash || !entry->group_epoch ||
                    entry->origin_conn_id != origin_conn_id || entry->group == group ||
                    !(entry->membership & membership))
                    continue;
                if (entry->group_epoch->load(std::memory_order_acquire) != 0) continue;
                if (entry->group_aborted && entry->group_aborted->load(std::memory_order_acquire))
                    continue;
                if (atomic_entry_key(*entry, node->index).key_eq(key)) return true;
            }
        }
        return false;
    }
#endif
    const uint32_t bucket = static_cast<uint32_t>(mix64(origin_conn_id)) & 63;
    for (AtomicEntry* entry = atomic_pending_->conn_heads[bucket]; entry;
         entry = entry->conn_next) {
        if (!entry->group_epoch || entry->origin_conn_id != origin_conn_id ||
            entry->group == group || !(entry->membership & membership))
            continue;
        if (entry->group_epoch->load(std::memory_order_acquire) != 0) continue;
        if (entry->group_aborted && entry->group_aborted->load(std::memory_order_acquire)) continue;
        for (uint32_t i = 0; i < count; i++) {
            const auto [hash, key] = key_at(i);
            if (!(entry->membership & atomic_membership_bit(hash))) continue;
            if (__builtin_expect(!entry->count, false)) {
                if (atomic_flush_covers(*entry, key)) return true;
                continue;
            }
            for (uint32_t j = 0; j < entry->count; j++)
                if (atomic_entry_hash(*entry, j) == hash && atomic_entry_key(*entry, j).key_eq(key))
                    return true;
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
    for (AtomicEntry* entry = atomic_pending_->conn_heads[bucket]; entry;
         entry = entry->conn_next) {
        if (!entry->group_epoch || entry->origin_conn_id != origin_conn_id ||
            is_own(entry->group_epoch))
            continue;
        if (entry->group_epoch->load(std::memory_order_acquire) != 0) continue;
        if (entry->group_aborted && entry->group_aborted->load(std::memory_order_acquire)) continue;
        return true;
    }
    return false;
}
bool atomic_has_any_own_undecided(uint64_t origin_conn_id,
                                  const ScatterState* ignore_group = nullptr) const {
    if (!atomic_pending_) return false;
    const uint32_t bucket = static_cast<uint32_t>(mix64(origin_conn_id)) & 63;
    for (AtomicEntry* entry = atomic_pending_->conn_heads[bucket]; entry;
         entry = entry->conn_next) {
        if (!entry->group_epoch || entry->origin_conn_id != origin_conn_id ||
            entry->group == ignore_group)
            continue;
        if (entry->group_epoch->load(std::memory_order_acquire) != 0) continue;
        if (entry->group_aborted && entry->group_aborted->load(std::memory_order_acquire)) continue;
        return true;
    }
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
// READ THE CONTEXT BACK. The read cut and the originating connection are per-STORE, so a
// command that has to resolve a key on a second shard of the same executor (SORT's BY/GET
// dereference is the only one) must carry its own context across rather than read the second
// shard at "latest, no connection" -- which loses read-your-own-writes and answers from before
// this connection's last committed group.
uint64_t atomic_read_epoch() const { return atomic_read_epoch_; }
uint64_t atomic_read_origin_conn_id() const { return atomic_read_origin_conn_id_; }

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
    const uint64_t offsets_bytes =
        copy_keys ? static_cast<uint64_t>(capacity) * sizeof(uint32_t) : 0;
    if (key_bytes > UINT64_MAX - offsets_bytes) return nullptr;
    AtomicEntry* entry = atomic_alloc_entry(capacity, offsets_bytes + key_bytes);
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
    if (copy_keys) entry->key_len = static_cast<uint32_t>(key_bytes);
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
KvObj* atomic_install_group(void* opaque, uint64_t hash, Slice key, KvObj* value) {
#if TOMO_STRICT_BUILD
    order::assert_install("group candidate install");
#endif
    auto* entry = static_cast<AtomicEntry*>(opaque);
    if (!entry || entry->count >= entry->capacity) std::abort();
    const uint32_t index = entry->count;
    if (entry->copied_group_keys) {
        entry->key_ns = key.ns;
        uint32_t* offsets = entry->group_key_offsets();
        const uint32_t begin = index ? offsets[index - 1] : 0;
        const uint64_t end = static_cast<uint64_t>(begin) + key.n;
        if (end > entry->key_len) std::abort();
        if (key.n) std::memcpy(entry->group_key_data() + begin, key.p, key.n);
        offsets[index] = static_cast<uint32_t>(end);
    }
    KvObj* old = atomic_exchange_physical(hash, key, value);
    entry->parked()[index] = old;
    entry->count = index + 1;
    atomic_pending_->group_installing = true;
    if (value) note_loaded_object(hash, value);
    return old;
}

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
        if (atomic_gauge_underflows_) (*atomic_gauge_underflows_)++;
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

// Guarantee room in table 0 for a whole owner install pass of `additional` keys, running the
// SAME resize discipline as the ordinary insert() path so the atomic path shares its two hard
// guarantees: (1) grow at kLoadPct (70%), not at 100% -- a table run to full has no free slot
// and insert_into would fail; (2) reclaim tombstones. Every atomic detach leaves a tombstone,
// and DELETE passes attach nothing, so without a reclaiming trigger on every pass (this is
// called for deletes too) tombstones fill the table.
// Once it returns true, the group's physical install pass cannot hit a capacity
// failure. A busy rehash can refuse a pass until bounded progress frees the old table.
bool atomic_prepare_capacity(uint32_t additional) {
    if (__builtin_expect(read_local_enabled_, false))
        return atomic_prepare_capacity_read_local(additional);
    if (rehashing()) {
        if (!snapshot_active_) {
            // Match ordinary insert's eight old slots PER new key. Advancing only one slot
            // per new key lets an empty old prefix consume the budget while table 0 fills.
            uint64_t steps = static_cast<uint64_t>(additional) + 1;
            while (steps-- && rehashing()) rehash_step();
        }
        if (rehashing()) {
            const uint64_t need =
                static_cast<uint64_t>(live_[0]) + tombs_[0] + live_[1] + additional;
            return need < cap_[0];
        }
        // fell through: rehash completed, re-evaluate against the merged table below.
    }
    if ((static_cast<uint64_t>(live_[0]) + tombs_[0] + additional) * 100 <
        static_cast<uint64_t>(cap_[0]) * kLoadPct)
        return true;
    if (snapshot_prepared_)
        return static_cast<uint64_t>(live_[0]) + tombs_[0] + additional < cap_[0];
    // Size for the LIVE set plus the pass (tombstones are dropped by the coming rehash). When
    // tombstones dominate and the live set is small this leaves `wanted == cap_[0]`: a same-size
    // rehash that reclaims them, exactly maybe_start_grow()'s policy.
    uint64_t wanted = cap_[0];
    const uint64_t need = static_cast<uint64_t>(live_[0]) + additional;
    while (need * 100 >= wanted * kLoadPct) {
        wanted *= uint64_t{2};
        if (wanted > UINT32_MAX) return false;
    }
    auto* fresh = static_cast<uint64_t*>(
        flatstore_table_calloc(static_cast<size_t>(wanted), sizeof(uint64_t)));
    if (!fresh) return false;
    tab_[1] = tab_[0];
    cap_[1] = cap_[0];
    mask_[1] = mask_[0];
    live_[1] = live_[0];
    tombs_[1] = tombs_[0];
    tab_[0] = fresh;
    cap_[0] = static_cast<uint32_t>(wanted);
    mask_[0] = cap_[0] - 1;
    live_[0] = tombs_[0] = 0;
    rehash_pos_ = 0;
    return true;
}

// An owner admits its entire install pass before exchanging any pointers. Reserve deadline
// registrations in that same fallible phase, and withdraw them on admission/prepare failure.
// No expiry sweep runs between admission and install/unadmit. Eviction sampling in a later
// admission must preserve these reserved hashes while their predecessors are still physical.
bool atomic_prepare_deadline(const KvObj* incoming) {
    return !incoming || incoming->expire_at_ms() < 0 ||
           expires_.insert(hash_key(incoming->key()), incoming->expire_at_ms());
}

void atomic_unprepare_deadline(const KvObj* incoming) {
    if (!incoming || incoming->expire_at_ms() < 0) return;
    const Slice key = incoming->key();
    const uint64_t hash = hash_key(key);
    const KvObj* physical = atomic_find_physical(hash, key);
    if (!physical || physical->expire_at_ms() < 0) untrack_expire(hash);
}

bool atomic_admit(Slice protected_key, const KvObj* incoming) {
    const size_t bytes = incoming ? kvobj_size(incoming) : 0;
    if (!__builtin_expect(maxmemory_enabled_, false)) {
        if (!atomic_prepare_deadline(incoming)) return false;
        atomic_version_bytes_ += bytes;
        return true;
    }
    return atomic_admit_with_idle(protected_key, incoming, bytes);
}

[[gnu::noinline]] bool atomic_admit_with_idle(Slice protected_key, const KvObj* incoming,
                                              size_t bytes) {
    const size_t extra = incoming ? object_idle_allocation_bytes(incoming) : 0;
    if (bytes > SIZE_MAX - extra) return false;
    const size_t total = bytes + extra;
    const auto admit = [&] {
        if (incoming && !object_idle_install(hash_key(protected_key), incoming)) return false;
        if (!atomic_prepare_deadline(incoming)) return false;
        atomic_version_bytes_ += bytes;
        return true;
    };
    if (snapshot_active_) return admit();
    auto fits = [&] {
        const size_t used = accounted_bytes();
        return total <= maxmemory_limit_ && used <= maxmemory_limit_ - total;
    };
    if (fits()) return admit();
    if (maxmemory_policy_ == MaxmemoryPolicy::NoEviction) return false;
    // Earlier candidates in this owner pass are absent from the pending list. Refuse further
    // growth under pressure until the whole installed prefix is published (also on abort).
    if (atomic_pending_ && atomic_pending_->group_installing) return false;
    uint32_t budget = kEvictionsPerOp;
    while (budget-- && !fits()) {
        KvObj* victim = choose_victim(protected_key);
        if (!victim) return false;
        const uint64_t hash = hash_key(victim->key());
        const Slice key = victim->key();
        // A key an in-flight group or a staged cross-owner script depends on is not a legal
        // victim: evicting it would destroy the predecessor those readers resolve against.
        if (atomic_needs_version(hash, key)) continue;
        (void)aof_.record_delete(key);
        const uint32_t before = size();
        const bool live = erase(hash, key);
        if (size() == before) return false;
        if (live && evicted_counter_) (*evicted_counter_)++;
    }
    if (!fits()) return false;
    return admit();
}

void atomic_unadmit(const KvObj* incoming) {
    atomic_unprepare_deadline(incoming);
    if (incoming) atomic_gauge_sub(kvobj_size(incoming));
}

void* atomic_acquire_value_block(size_t allocation) {
    allocation = good_size(allocation);
    if (!atomic_ensure_pending()) return nullptr;
    const uint32_t cls = atomic_pool_class(allocation);
    if (cls < AtomicPendingState::kPoolClasses && atomic_pending_->free_values[cls]) {
        auto* block = atomic_pending_->free_values[cls];
        if (block->allocation != allocation) std::abort();
        atomic_pending_->free_values[cls] = block->next;
#if TOMO_STRICT_BUILD
        // STRICT10EFF item 4: an MSET owner pass takes one recycled block per key; the cached
        // blocks are cold (recycled at collapse), so each pop missed on the next block's header.
        // Warm the next one (write intent: its header is read here, then the object is built in
        // it) while this key's object is built. A hint: the list is owner-local.
        if (block->next) __builtin_prefetch(block->next, 1, 3);
#endif
        atomic_pending_->cached_value_bytes -= allocation;
        return block;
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

void atomic_install_plain(uint64_t hash, Slice key, void*& opaque, KvObj*& value, uint64_t epoch) {
#if TOMO_STRICT_BUILD
    order::assert_install("plain candidate install");
#endif
    auto* entry = static_cast<AtomicEntry*>(opaque);
    opaque = nullptr;
    if (!entry || !entry->plain() || entry->key_len != key.n ||
        !Slice(entry->plain_key_data(), entry->key_len, entry->key_ns).key_eq(key))
        std::abort();
    entry->epoch = epoch;
    if (entry->plain_hash != hash) std::abort();
    KvObj* old = atomic_exchange_physical(hash, key, value);
    entry->parked()[0] = old;
    entry->count = 1;
    if (old) atomic_version_bytes_ += kvobj_size(old);
    if (value) atomic_gauge_sub(kvobj_size(value));
    value = nullptr;
    atomic_link_entry(*entry);
    atomic_read_epoch_ = epoch;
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
    KvObj* old = atomic_exchange_physical(hash, key, value);
    entry->parked()[0] = old;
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

KvObj* atomic_resolve(uint64_t hash, Slice key, uint64_t snapshot) {
#if TOMO_STRICT_BUILD
    strict_mark_lookup(hash);
    auto* value = atomic_resolve_internal(hash, key, snapshot, true).value;
    order::observe_read(this, hash, key, value, snapshot, order::resolved_ticket,
                        strict_key_mark(hash));
    return value;
#else
    return atomic_resolve_internal(hash, key, snapshot, true).value;
#endif
}

// A scatter owner hoists atomic_has_records() once before its per-key read loop. Like find(),
// this direct lookup must not retire a rehash table; it only avoids reloading and retesting the
// pending-list pointer for every key in the group.
KvObj* atomic_find_tracked(uint64_t hash, Slice key) {
    KvObj* found = atomic_resolve(hash, key, atomic_read_epoch_);
    if (__builtin_expect(maxmemory_enabled_, false) && found) touch(found);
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
// the census's registered cut kept every list growing meanwhile (docs/strict/info11).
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

#if TOMO_STRICT_BUILD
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
#endif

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
    if (!atomic_key_pending(hash, key)) return find_resident(hash, key);
    return atomic_resolve(hash, key, atomic_read_epoch_);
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
    const uint64_t low = scan_cursor_reverse_bits(from & mask);
    const uint64_t high = scan_cursor_reverse_bits(to);
#if TOMO_STRICT_BUILD
    // STRICT11INFO: the step's range, then the linear duplicate rule (atomic_unique_occurrences).
    atomic_unique_occurrences(
        [&](uint64_t hash) {
            const uint64_t at = scan_cursor_reverse_bits(mix64(hash));
            return at >= low && (!to || at < high);
        },
        [&](uint64_t hash, Slice key) {
            if (!atomic_find_physical(hash, key) && atomic_resolve(hash, key, atomic_read_epoch_))
                fn(key);
        });
#else
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        for (uint32_t i = 0; i < entry->count; i++) {
            const uint64_t hash = atomic_entry_hash(*entry, i);
            const uint64_t at = scan_cursor_reverse_bits(mix64(hash));
            if (at < low || (to && at >= high)) continue;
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
            if (!later && !atomic_find_physical(hash, key) &&
                atomic_resolve(hash, key, atomic_read_epoch_))
                fn(key);
        }
    }
#endif
}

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
#if TOMO_STRICT_BUILD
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
#endif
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

uint32_t atomic_sweep(uint64_t floor, uint64_t cleanup_cutoff, uint32_t budget) {
    if (!budget) return 0;
    return atomic_collapse(floor, cleanup_cutoff) ? 1 : 0;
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
    const uint64_t offsets_bytes =
        copy_keys ? static_cast<uint64_t>(capacity) * sizeof(uint32_t) : 0;
    if (key_bytes > UINT64_MAX - offsets_bytes) return nullptr;
    AtomicEntry* entry = atomic_alloc_entry(capacity, offsets_bytes + key_bytes);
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
    if (copy_keys) entry->key_len = static_cast<uint32_t>(key_bytes);
    // Publish every key occurrence before returning the prepared handle: no caller can perform
    // a physical exchange until an acquiring read-local probe can see its filter cell.
    read_local_pending_publish(*entry);
    return entry;
}

bool atomic_prepare_capacity_read_local(uint32_t additional) {
    if (rehashing()) {
        if (!snapshot_active_) {
            uint64_t steps = static_cast<uint64_t>(additional) + 1;
            while (steps-- && rehashing()) rehash_step_read_local();
        }
        if (rehashing()) {
            const uint64_t need =
                static_cast<uint64_t>(live_[0]) + tombs_[0] + live_[1] + additional;
            return need < cap_[0];
        }
    }
    if ((static_cast<uint64_t>(live_[0]) + tombs_[0] + additional) * 100 <
        static_cast<uint64_t>(cap_[0]) * kLoadPct)
        return true;
    if (snapshot_prepared_)
        return static_cast<uint64_t>(live_[0]) + tombs_[0] + additional < cap_[0];
    uint64_t wanted = cap_[0];
    const uint64_t need = static_cast<uint64_t>(live_[0]) + additional;
    while (need * 100 >= wanted * kLoadPct) {
        wanted *= uint64_t{2};
        if (wanted > UINT32_MAX) return false;
    }
    auto* fresh = static_cast<uint64_t*>(
        flatstore_table_calloc(static_cast<size_t>(wanted), sizeof(uint64_t)));
    if (!fresh) return false;
    // Same admission as start_rehash_read_local(): completion hands the old table to the
    // owner's QSBR FIFO with this record and cannot allocate one then (resize_retirement.h).
    if (!prepare_resize_retirement()) {
        std::free(fresh);
        return false;
    }
    ReadLocalTableGuard table_change(*this);
    read_local_topology_store(&tab_[1], tab_[0]);
    read_local_topology_store(&cap_[1], cap_[0]);
    read_local_topology_store(&mask_[1], mask_[0]);
    live_[1] = live_[0];
    tombs_[1] = tombs_[0];
    read_local_topology_store(&tab_[0], fresh);
    read_local_topology_store(&cap_[0], static_cast<uint32_t>(wanted));
    read_local_topology_store(&mask_[0], static_cast<uint32_t>(wanted) - 1);
    live_[0] = tombs_[0] = 0;
    rehash_pos_ = 0;
    return true;
}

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
    if (cls < AtomicPendingState::kPoolClasses && atomic_pending_->free_entries[cls]) {
        entry = atomic_pending_->free_entries[cls];
        atomic_pending_->free_entries[cls] = entry->pool_next;
        atomic_pending_->cached_entries--;
        atomic_pending_->cached_entry_bytes -= entry->allocation;
        *entry = AtomicEntry{};
    } else {
        void* memory = alloc_raw(allocation);
        if (!memory) return nullptr;
        entry = new (memory) AtomicEntry;
    }
    entry->allocation = allocation;
    return entry;
}

void atomic_free_entry(AtomicEntry* entry) {
    if (!entry) return;
    if (entry->foreign_read_unsafe_published) std::abort();
    const size_t allocation = entry->allocation;
    const uint32_t cls = atomic_pool_class(allocation);
    static constexpr uint32_t kEntryCache = 4096;
    static constexpr size_t kEntryCacheBytes = 4 * 1024 * 1024;
    if (atomic_pending_ && cls < AtomicPendingState::kPoolClasses &&
        atomic_pending_->cached_entries < kEntryCache &&
        atomic_pending_->cached_entry_bytes + allocation <= kEntryCacheBytes) {
        entry->pool_next = atomic_pending_->free_entries[cls];
        atomic_pending_->free_entries[cls] = entry;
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
    if (atomic_pending_->live || atomic_pending_->script_intent_count) std::abort();
    const bool read_local_extended = atomic_pending_->read_local_extended;
    for (uint32_t cls = 0; cls < AtomicPendingState::kPoolClasses; cls++) {
        while (atomic_pending_->free_values[cls]) {
            auto* block = atomic_pending_->free_values[cls];
            atomic_pending_->free_values[cls] = block->next;
            free_sized(block, block->allocation);
        }
        while (atomic_pending_->free_entries[cls]) {
            AtomicEntry* entry = atomic_pending_->free_entries[cls];
            atomic_pending_->free_entries[cls] = entry->pool_next;
            free_sized(entry, entry->allocation);
        }
    }
#if TOMO_STRICT_BUILD
    strict_marks_destroy();
    atomic_index_destroy();
#endif
    if (read_local_extended)
        delete reinterpret_cast<ReadLocalStoreState*>(atomic_pending_);
    else
        delete atomic_pending_;
    atomic_pending_ = nullptr;
}

uint64_t atomic_entry_hash(const AtomicEntry& entry, uint32_t index) const {
    return entry.plain() ? entry.plain_hash
                         : xshard_atomic_key_hash(entry.group, entry.begin + index);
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

#if TOMO_STRICT_BUILD
// ---- MKOPT3 item 1: the per-key index of the pending list (AtomicKeyIndex, atomic_mvcc.h) ----
// Owner-only, like the list it indexes. Census word 0 (unused in strict builds) holds the
// pointer; the boot conversion to the read-local sidecar copies the census words while no
// record is linked, and the index moves with its store on a shard transfer. The index is
// COMPLETE (every linked keyed occurrence has exactly one node) whenever it is valid: it starts
// (or restarts after an allocation failure) only when the list is empty, every link adds the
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
    return index && index->valid && index->buckets ? index : nullptr;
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
    if (atomic_pending_->live == 0) {
        // Nothing is linked: the index (re)starts empty, hence complete.
        if (!index) {
            index = new (std::nothrow) AtomicKeyIndex;
            if (!index) return;  // no index: every lookup walks the list
            atomic_pending_->census_reserved[0] = reinterpret_cast<uint64_t>(index);
        }
        if (!index->valid || index->nodes) atomic_index_clear(*index);
        index->valid = index->buckets != nullptr || atomic_index_grow(*index);
    }
    if (!index || !index->valid) return;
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
        AtomicKeyIndex::Bucket& bucket = index->buckets[index->bucket_of(node->hash)];
        if (bucket.tail)
            bucket.tail->next = node;
        else
            bucket.head = node;
        bucket.tail = node;
        ++index->nodes;
    }
    // A failed growth only lengthens the chains.
    if (index->nodes > (uint64_t{2} << index->bits)) (void)atomic_index_grow(*index);
}
// Collapse, for each record it frees, before the record's group pin can drop.
[[gnu::noinline]] void atomic_index_unlink(const AtomicEntry& entry) {
    AtomicKeyIndex* index = atomic_index();
    if (!index || !index->valid || !entry.count) return;
    for (uint32_t i = 0; i < entry.count; ++i) {
        AtomicKeyIndex::Bucket& bucket = index->buckets[index->bucket_of(atomic_entry_hash(entry, i))];
        AtomicIndexNode* previous = nullptr;
        AtomicIndexNode* node = bucket.head;
        while (node && !(node->entry == &entry && node->index == i)) {
            previous = node;
            node = node->next;
        }
        if (!node) std::abort();  // a valid index holds every linked occurrence
        if (previous)
            previous->next = node->next;
        else
            bucket.head = node->next;
        if (bucket.tail == node) bucket.tail = previous;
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
            const uint64_t hash = atomic_entry_hash(*entry, i);
            const Slice key = atomic_entry_key(*entry, i);
            // The k-th occurrence of this key in list order must be the k-th matching node.
            uint32_t rank = 0;
            for (AtomicEntry* scan = atomic_pending_->head; scan != entry->next; scan = scan->next)
                for (uint32_t j = 0; j < scan->count && !(scan == entry && j > i); ++j)
                    rank += atomic_entry_hash(*scan, j) == hash &&
                            atomic_entry_key(*scan, j).key_eq(key);
            const AtomicIndexNode* node = index->chain(hash);
            for (uint32_t seen = 0; node; node = node->next) {
                if (node->hash != hash || !atomic_entry_key(*node->entry, node->index).key_eq(key))
                    continue;
                if (++seen == rank) break;
            }
            if (!node || node->entry != entry || node->index != i) return UINT64_MAX;
        }
    }
    return occurrences == index->nodes ? occurrences : UINT64_MAX;
}
#endif

bool atomic_key_pending(uint64_t hash, Slice key) const {
    if (!atomic_pending_ || !atomic_pending_->live) return false;
    const uint64_t bit = atomic_membership_bit(hash);
#if TOMO_STRICT_BUILD
    // MKOPT3 item 1: with no range record linked every candidate is a keyed occurrence.
    if (const AtomicKeyIndex* index = atomic_index_ready(); index && !atomic_pending_->ranges) {
        for (const AtomicIndexNode* node = index->chain(hash); node; node = node->next) {
#ifndef TOMO_MKOPT3_NC_INDEX_ANY_KEY
            if (node->hash != hash || !(node->entry->membership & bit) ||
                !atomic_entry_key(*node->entry, node->index).key_eq(key))
                continue;
#endif
            return true;
        }
        return false;
    }
#endif
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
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

[[gnu::always_inline]] void atomic_link_entry(AtomicEntry& entry) {
    if (entry.linked) std::abort();
#if TOMO_STRICT_BUILD
    atomic_index_link(entry);  // MKOPT3 item 1: before live counts the record
#endif
    const bool first = atomic_pending_->live == 0 && atomic_pending_->script_intent_count == 0;
    entry.prev = atomic_pending_->tail;
    if (atomic_pending_->tail)
        atomic_pending_->tail->next = &entry;
    else
        atomic_pending_->head = &entry;
    atomic_pending_->tail = &entry;
    const uint32_t bucket = static_cast<uint32_t>(mix64(entry.origin_conn_id)) & 63;
    entry.conn_next = atomic_pending_->conn_heads[bucket];
    if (entry.conn_next) entry.conn_next->conn_prev = &entry;
    atomic_pending_->conn_heads[bucket] = &entry;
    if (entry.plain() && entry.group_epoch) entry.range_padding |= 1;
#ifndef TOMO_ATOMHOT_MISSING_INSTALL
    if (entry.range_padding & 1) ++atomic_pending_->cancel_targets;
#endif
    entry.linked = true;
    atomic_pending_->live++;
    if (atomic_entries_) (*atomic_entries_)++;
    if (atomic_chain_max_ && atomic_pending_->live > *atomic_chain_max_)
        *atomic_chain_max_ = atomic_pending_->live;
    if (first && atomic_activity_) atomic_activity_->fetch_add(1, std::memory_order_release);
}

void atomic_unlink_conn(AtomicEntry& entry) {
    if (entry.range_padding & 1) {
        if (!atomic_pending_->cancel_targets) std::abort();
        --atomic_pending_->cancel_targets;
    }
    if (entry.group) --atomic_pending_->group_records;
    const uint32_t bucket = static_cast<uint32_t>(mix64(entry.origin_conn_id)) & 63;
    if (entry.conn_prev)
        entry.conn_prev->conn_next = entry.conn_next;
    else {
        if (atomic_pending_->conn_heads[bucket] != &entry) std::abort();
        atomic_pending_->conn_heads[bucket] = entry.conn_next;
    }
    if (entry.conn_next) entry.conn_next->conn_prev = entry.conn_prev;
    entry.conn_next = entry.conn_prev = nullptr;
}

KvObj* atomic_find_physical(uint64_t hash, Slice key) const {
    if (KvObj* object = find_in(0, hash, key)) return object;
    return rehashing() ? find_in(1, hash, key) : nullptr;
}

// Resolve an owner-thread read at snapshot using the store's connection context. Returns
// a borrowed physical/predecessor pointer, filtered by the cached expiry clock; no ownership
// moves. Acquire-load group epochs and abort flags, hide foreign undecided candidates and
// prefer the connection's private overlay. The caller must keep records/objects valid and
// bind the logical read context. Missing/expired answers return null; no allocation or
// retirement occurs. An armed diagnostic can bounded-poll an undecided ticket below.
AtomicResolved atomic_resolve_internal(uint64_t hash, Slice key, uint64_t snapshot,
                                       bool count_predecessor) {
    // Phase 1: select the physical fast path or range-aware resolver.
    KvObj* physical_value = atomic_find_physical(hash, key);
#if TOMO_STRICT_BUILD
    // Range resolution (FLUSH lifetimes) does not expose a version identity.
    order::resolved_ticket = atomic_pending_ && atomic_pending_->live && atomic_pending_->ranges
                                 ? order::kUnknownTicket : 0;
    order::resolved_versioned = atomic_pending_ && atomic_pending_->live && atomic_pending_->ranges;
    // MKOPT3 item 4: a range lifetime has no remote proof (its group goes to the owner wave).
    order::resolved_undecided = order::resolved_versioned;
    order::resolved_horizon = UINT64_MAX;
#endif
    if (!atomic_pending_ || !atomic_pending_->live)
        return AtomicResolved{atomic_live_value(physical_value), false, true};
    if (__builtin_expect(atomic_pending_->ranges != 0, false))
        return atomic_resolve_range(hash, key, snapshot, count_predecessor);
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
        if (owner.group_epoch && owner.group_aborted &&
            owner.group_aborted->load(std::memory_order_acquire))
            return;
        uint64_t epoch = atomic_epoch(owner);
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
        if (!(epoch <= snapshot || own_committed)) {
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
#if TOMO_STRICT_BUILD
    // MKOPT3 item 1: only this key's occurrences, from its index chain, in list order (the same
    // filters as the walk below: full hash, membership word, exact key).
    if (const AtomicKeyIndex* index = atomic_index_ready()) {
        for (const AtomicIndexNode* node = index->chain(hash); node; node = node->next) {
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
#endif
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        if (!(entry->membership & bit)) continue;
        for (uint32_t i = 0; i < entry->count; i++) {
            if (atomic_entry_hash(*entry, i) != hash || !atomic_entry_key(*entry, i).key_eq(key))
                continue;
            if (!matched)
                base = entry->parked()[i];
            else
                consider(*previous, entry->parked()[i], false);
            previous = entry;
            matched = true;
        }
    }
    if (!matched) return AtomicResolved{atomic_live_value(physical_value), false, true};
#if TOMO_STRICT_BUILD
    order::resolved_versioned = true;  // MKOPT: this key's visible state depends on M
#endif
    consider(*previous, physical_value, true);
    KvObj* value = winner_set ? winner : base;
    const bool from_physical = winner_set && winner_physical;
    if (!from_physical && count_predecessor && atomic_predecessor_reads_)
        (*atomic_predecessor_reads_)++;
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
    order::resolved_ticket = !winner_set ? 0 : winner_private ? order::kUnknownTicket : winner_epoch;
#endif
    return AtomicResolved{atomic_live_value(value), true, from_physical};
}

KvObj* atomic_live_value(KvObj* value) const {
    if (!value) return nullptr;
    const int64_t deadline = value->expire_at_ms();
#if TOMO_STRICT_BUILD
    if (deadline >= 0 && deadline < cached_now_ms_)
        const_cast<FlatStore*>(this)->strict_expired(cached_now_ms_);
#endif
    if (deadline >= 0 && deadline < cached_now_ms_) return nullptr;  // live at now == at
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
    // The key filter was release-published before this call. Enclose every possible physical
    // exchange or direct insertion in the table sequence so a reader that observed the old
    // empty cell cannot consume an epoch-zero/aborted candidate. The same bracket is what a
    // local MGET compares on a group-free participant.
    ReadLocalTableGuard atomic_change(*this);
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
            if (object && tag_of_word(word) == tag && object->key().key_eq(key)) {
                obj_bytes_ -= kvobj_size(object);
                if (replacement && table == 0) {
                    if constexpr (!kSingleDatabase) storesize_replace(object, replacement);
                    if (replacement->expire_at_ms() < 0) untrack_expire(hash);
                    read_local_slot_store(&tab_[table][slot], make_word(tag, replacement));
                    obj_bytes_ += kvobj_size(replacement);
                } else {
                    if constexpr (!kSingleDatabase) storesize_replace(object, nullptr);
                    if (!replacement || replacement->expire_at_ms() < 0) untrack_expire(hash);
                    read_local_slot_store(&tab_[table][slot], kTombBit);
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
        if constexpr (!kSingleDatabase) storesize_replace(nullptr, replacement);
        read_local_slot_store(&tab_[0][insertion_slot], make_word(tag_of(hash), replacement));
        if (insertion_reuses_tomb) tombs_[0]--;
        live_[0]++;
        const size_t added_bytes = kvobj_size(replacement);
        obj_bytes_ += added_bytes;
        // Admission/rollback preflight registered volatile replacements before this exchange.
        // A persistent replacement still has to clear its predecessor's registration.
        if (replacement->expire_at_ms() < 0) untrack_expire(hash);
    };
    if (KvObj* object = exchange(0)) return object;
    if (rehashing()) {
        if (KvObj* object = exchange(1)) {
            insert_replacement();
            return object;
        }
    }
    insert_replacement();
    return nullptr;
}

// Owner-side physical exchange for atomic install/collapse, with capacity preflighted.
// Takes replacement ownership and returns the displaced pointer to its MVCC caller;
// ordinary insert_into retirement is deliberately bypassed. Remember the first tombstone
// and terminal empty while probing so insertion needs no second current-table lookup.
// Missing deletes return null; absent insertion capacity aborts. Armed calls delegate to
// release slot publication and the topology bracket; logical epoch publication is separate.
KvObj* atomic_exchange_physical(uint64_t hash, Slice key, KvObj* replacement) {
#if TOMO_STRICT_BUILD
    StrictMemberMark strict_mark(*this, hash);
#endif
    if (__builtin_expect(read_local_enabled_, false))
        return atomic_exchange_physical_read_local(hash, key, replacement);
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
            if (object && tag_of_word(word) == tag && object->key().key_eq(key)) {
                obj_bytes_ -= kvobj_size(object);
                if (replacement && table == 0) {
                    if constexpr (!kSingleDatabase) storesize_replace(object, replacement);
                    if (replacement->expire_at_ms() < 0) untrack_expire(hash);
                    tab_[table][slot] = make_word(tag, replacement);
                    obj_bytes_ += kvobj_size(replacement);
                } else {
                    if constexpr (!kSingleDatabase) storesize_replace(object, nullptr);
                    if (!replacement || replacement->expire_at_ms() < 0) untrack_expire(hash);
                    tab_[table][slot] = kTombBit;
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
        if constexpr (!kSingleDatabase) storesize_replace(nullptr, replacement);
        tab_[0][insertion_slot] = make_word(tag_of(hash), replacement);
        if (insertion_reuses_tomb) tombs_[0]--;
        live_[0]++;
        obj_bytes_ += kvobj_size(replacement);
        if (replacement->expire_at_ms() < 0) untrack_expire(hash);
    };
    if (KvObj* object = exchange(0)) return object;
    if (rehashing()) {
        if (KvObj* object = exchange(1)) {
            insert_replacement();
            return object;
        }
    }
    insert_replacement();
    return nullptr;
}

bool atomic_recycle_value(KvObj* object) {
    if (!object || !atomic_pending_ || static_cast<Type>(object->type) != Type::String)
        return false;
    const Enc encoding = static_cast<Enc>(object->enc);
    if (encoding != Enc::Raw && encoding != Enc::Int) return false;
    if (encoding == Enc::Raw && outstanding_borrows_ && is_borrowed(object->str_data()))
        return false;
    const size_t allocation = kvobj_capacity(object);
    const uint32_t cls = atomic_pool_class(allocation);
    static constexpr size_t kValueCacheBytes = 4 * 1024 * 1024;
    if (cls >= AtomicPendingState::kPoolClasses ||
        allocation < sizeof(AtomicPendingState::FreeValue) ||
        atomic_pending_->cached_value_bytes + allocation > kValueCacheBytes)
        return false;
    auto* block = reinterpret_cast<AtomicPendingState::FreeValue*>(object);
    block->next = atomic_pending_->free_values[cls];
    block->allocation = allocation;
    atomic_pending_->free_values[cls] = block;
    atomic_pending_->cached_value_bytes += allocation;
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

// The ring's auxiliary word is the retire-time kvobj_capacity: the sized-free length the
// reclaim callback needs, not the accounting footprint (see retire_obj_read_local).
void retire_detached_obj_read_local(KvObj* object) {
    if (!object) return;
    // Detachment bypasses ordinary slot retirement. Drop the view before
    // queueing its source, even when a future prepare path did not run H2.
    hash_view_on_retire(object);
    read_local_store_state_required().retire_sink.retire(
        this, object, kvobj_capacity(object), &FlatStore::read_local_reclaim_atomic_object);
}

void retire_detached_obj(KvObj* object) {
    if (!object) return;
    if (atomic_recycle_value(object)) return;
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

bool atomic_prepare_rollback_capacity(AtomicEntry* end) {
    uint64_t restore = 0;
    for (AtomicEntry* entry = atomic_pending_->head; entry != end; entry = entry->next) {
        if (!entry->group_epoch || !entry->group_aborted ||
            !entry->group_aborted->load(std::memory_order_acquire))
            continue;
        for (uint32_t i = 0; i < entry->count; i++) {
            if (atomic_live_value(entry->parked()[i]) &&
                !atomic_find_physical(atomic_entry_hash(*entry, i), atomic_entry_key(*entry, i)))
                restore++;
        }
    }
    // A later boundary may retain some predecessors in the chain. Reserving for those too
    // is conservative; no record or predecessor is released if this preflight fails.
    if (restore && (restore > UINT32_MAX || !atomic_prepare_capacity(restore))) return false;
    for (AtomicEntry* entry = atomic_pending_->head; entry != end; entry = entry->next) {
        if (!entry->group_epoch || !entry->group_aborted ||
            !entry->group_aborted->load(std::memory_order_acquire))
            continue;
        for (uint32_t i = 0; i < entry->count; i++) {
            if (atomic_prepare_deadline(atomic_live_value(entry->parked()[i]))) continue;
            // No physical value has changed yet. Remove the successful prefix's temporary
            // registrations; leave all records available for a later owner cleanup pass.
            for (AtomicEntry* undo = atomic_pending_->head; undo != end; undo = undo->next) {
                if (!undo->group_epoch || !undo->group_aborted ||
                    !undo->group_aborted->load(std::memory_order_acquire))
                    continue;
                for (uint32_t j = 0; j < undo->count; j++)
                    atomic_unprepare_deadline(atomic_live_value(undo->parked()[j]));
            }
            return false;
        }
    }
    return true;
}

bool atomic_collapse(uint64_t floor, uint64_t cleanup_cutoff) {
    if (__builtin_expect(read_local_enabled_, false))
        return atomic_collapse_read_local(floor, cleanup_cutoff);
    return atomic_collapse_impl<false>(floor, cleanup_cutoff);
}

bool atomic_collapse_read_local(uint64_t floor, uint64_t cleanup_cutoff) {
    return atomic_collapse_impl<true>(floor, cleanup_cutoff);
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

#if TOMO_STRICT_BUILD
// ---- MKOPT3: collapse's key questions from the index chains (index valid, no range linked) ----
// atomic_collapse_impl marks its prefix (range_padding bit 1, owner-local, cleared on every exit;
// bit 0 is the cancellation census). Same-key nodes of a chain are in list order, so a key's
// prefix occurrences precede its suffix occurrences.
static constexpr uint16_t kCollapsePrefixMark = 2;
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
        const uint64_t epoch = decided(*entry);
        if (!epoch) continue;  // no decided ticket can be below zero
        for (uint32_t i = 0; i < entry->count; ++i) {
            const uint64_t hash = atomic_entry_hash(*entry, i);
            // STRICT10EFF item 4: the prefix key is read only for a suffix node of the same full
            // hash (its record's key object is otherwise never dereferenced): same answer, and the
            // common case (no other occurrence of the key) touches no key bytes.
            Slice key;
            bool have_key = false;
            for (const AtomicIndexNode* node = index.chain(hash); node; node = node->next) {
                if (node->hash != hash) continue;
                const AtomicEntry& later = *node->entry;
                if (later.range_padding & kCollapsePrefixMark) continue;
                if (!have_key) {
                    key = atomic_entry_key(*entry, i);
                    have_key = true;
                }
                if (!atomic_entry_key(later, node->index).key_eq(key)) continue;
                const uint64_t ticket = decided(later);
                if (ticket && ticket < epoch) return false;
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
                if (node->hash != hash) continue;
                const AtomicEntry* earlier = node->entry;
                if (!have_key) {
                    key = atomic_entry_key(*later, j);
                    have_key = true;
                }
                if (!atomic_entry_key(*earlier, node->index).key_eq(key)) continue;
                if (earlier == later) break;  // every same-key node after this one is later
                if (atomic_epoch(*earlier) > later_epoch) return false;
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
struct AtomicCollapsePrefixMarks {
    AtomicPendingState* pending;
    AtomicEntry* end;
    bool armed;
    // After a successful collapse the head is `end`: nothing is left to clear.
    ~AtomicCollapsePrefixMarks() {
        if (!armed) return;
        for (AtomicEntry* entry = pending->head; entry != end; entry = entry->next)
            entry->range_padding = static_cast<uint16_t>(entry->range_padding & ~kCollapsePrefixMark);
    }
};
#endif

// Owner cleanup (or post-join shutdown) of a reclaimable prefix. Live cleanup samples cutoff
// with atomic_snapshot() before floor with atomic_read_floor(); the floor protects registered
// scatter/transaction snapshots only, not unregistered plain reads. Snapshot capture blocks
// cleanup unless the range flush caller has prepared pre-images. Acquire-load decisions,
// preserve suffix ticket ordering, select winners and transfer/free predecessors, closing filter
// cells before release-decrementing group pins. ReadLocal selects QSBR retirement at compile time.
// False means no eligible work or failed capacity/allocation preflight; records remain for
// a later pass, though preflight may advance rehash. Armed retirement can wait for sink
// capacity. This routine does not establish a per-call work bound.
template <bool ReadLocal>
__attribute__((always_inline)) bool atomic_collapse_impl(uint64_t floor, uint64_t cleanup_cutoff,
                                                         bool capture_prepared = false) {
    constexpr auto retire =
        ReadLocal ? &FlatStore::retire_detached_obj_read_local : &FlatStore::retire_detached_obj;
    constexpr auto free_entry =
        ReadLocal ? &FlatStore::atomic_free_entry_read_local : &FlatStore::atomic_free_entry;
    constexpr auto exchange = ReadLocal ? &FlatStore::atomic_exchange_physical_read_local
                                        : &FlatStore::atomic_exchange_physical;
    if (!atomic_pending_ || !atomic_pending_->live || (snapshot_active_ && !capture_prepared))
        return false;
    // Phase 1: select a decided prefix strictly below the registered-snapshot floor and at or
    // below cleanup_cutoff. Aborted entries bypass these bounds; plain-read cuts are not tracked.
    uint64_t occurrences = 0;
    AtomicEntry* first_unselected = atomic_pending_->head;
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
    }
    if (!occurrences) return false;
#if TOMO_STRICT_BUILD
    // MKOPT3: with a valid index and no range linked, the per-key questions below read the key
    // chains instead of walking the list; the prefix is marked for them (cleared on every exit).
    const AtomicKeyIndex* index = atomic_pending_->ranges ? nullptr : atomic_index_ready();
    AtomicCollapsePrefixMarks prefix_marks{atomic_pending_, first_unselected, index != nullptr};
    if (index)
        for (AtomicEntry* entry = atomic_pending_->head; entry != first_unselected; entry = entry->next)
            entry->range_padding = static_cast<uint16_t>(entry->range_padding | kCollapsePrefixMark);
    if (!(index ? atomic_collapse_preserves_tickets_indexed(*index, first_unselected)
                : atomic_collapse_preserves_tickets(first_unselected)))
        return false;
#else
    if (!atomic_collapse_preserves_tickets(first_unselected)) return false;
#endif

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
#if TOMO_STRICT_BUILD
    if (!direct && index) direct = atomic_collapse_direct_indexed(*index, first_unselected);
    else
#endif
    if (!direct) {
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
                if (KvObj* parked = entry->parked()[i]) {
                    atomic_gauge_sub(kvobj_size(parked));
                    (this->*retire)(parked);
                    entry->parked()[i] = nullptr;
                }
            }
#if TOMO_STRICT_BUILD
            atomic_index_unlink(*entry);  // MKOPT3 item 1: grouped hashes, as below
#endif
            // Grouped hashes live in ScatterState; close before its last owner pin can drop.
            read_local_pending_unpublish(*entry);
            if (entry->group_refs && (!entry->owner_refs || --*entry->owner_refs == 0))
                entry->group_refs->fetch_sub(1, std::memory_order_release);
            if (atomic_records_freed_) (*atomic_records_freed_)++;
            atomic_pending_->live--;
            atomic_unlink_conn(*entry);
            (this->*free_entry)(entry);
            entry = next;
        }
        atomic_pending_->head = first_unselected;
        if (first_unselected)
            first_unselected->prev = nullptr;
        else
            atomic_pending_->tail = nullptr;
        if (!atomic_pending_->live && !atomic_pending_->script_intent_count && atomic_activity_)
            atomic_activity_->fetch_sub(1, std::memory_order_release);
        if (atomic_promotions_) *atomic_promotions_ += occurrences;
        return true;
    }

    // Phase 4: handle disjoint keys, restoring aborted candidates where necessary.
    // Detect overlap only inside the reclaimable prefix. A successor after the prefix already
    // parks the prefix's last installed candidate, so a committed non-overlapping entry needs
    // no table probe or chain surgery at all.
    bool overlap = false;
    uint64_t seen_bits = 0;
    if (occurrences > atomic_seen_keys_.max_size()) return false;
    try {
        atomic_seen_keys_.clear();
        atomic_seen_keys_.reserve(static_cast<size_t>(occurrences));
    } catch (const std::bad_alloc&) {
        return false;
    }
    for (AtomicEntry* entry = atomic_pending_->head; entry != first_unselected && !overlap;
         entry = entry->next) {
        for (uint32_t i = 0; i < entry->count; i++) {
            const uint64_t hash = atomic_entry_hash(*entry, i);
            const Slice key = atomic_entry_key(*entry, i);
            const uint64_t bit = atomic_membership_bit(hash);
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
                    KvObj* replacement = atomic_live_value(parked);
                    AtomicEntry* boundary = nullptr;
                    uint32_t boundary_index = 0;
                    const uint64_t bit = atomic_membership_bit(hash);
#if TOMO_STRICT_BUILD
                    // MKOPT3: the key's first suffix occurrence from its chain (prefix marked).
                    if (index) boundary = atomic_index_suffix_first(*index, hash, key, boundary_index);
                    else
#endif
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
                        atomic_unprepare_deadline(replacement);
                        KvObj* loser = boundary->parked()[boundary_index];
                        if (loser) atomic_gauge_sub(kvobj_size(loser));
                        if (loser != replacement) (this->*retire)(loser);
                        boundary->parked()[boundary_index] = replacement;
                        if (parked && parked != replacement) {
                            atomic_gauge_sub(kvobj_size(parked));
                            (this->*retire)(parked);
                        }
                    } else {
                        KvObj* physical = atomic_find_physical(hash, key);
                        if (physical != replacement) {
                            if (__builtin_expect(atomic_tripwire_enabled(), false))
                                atomic_tripwire_collapse_write(hash, physical == nullptr,
                                                               replacement == nullptr,
                                                               atomic_epoch(*entry));
                            KvObj* loser = (this->*exchange)(hash, key, replacement);
                            if (loser != physical) std::abort();
                            (this->*retire)(loser);
                        }
                        if (parked) {
                            atomic_gauge_sub(kvobj_size(parked));
                            if (parked != replacement) (this->*retire)(parked);
                        }
                    }
                } else if (parked) {
                    atomic_gauge_sub(kvobj_size(parked));
                    (this->*retire)(parked);
                }
                entry->parked()[i] = nullptr;
                promoted++;
            }
#if TOMO_STRICT_BUILD
            atomic_index_unlink(*entry);  // MKOPT3 item 1: grouped hashes, as below
#endif
            // Grouped hashes live in ScatterState; close before its last owner pin can drop.
            read_local_pending_unpublish(*entry);
            if (entry->group_refs && (!entry->owner_refs || --*entry->owner_refs == 0))
                entry->group_refs->fetch_sub(1, std::memory_order_release);
            if (atomic_records_freed_) (*atomic_records_freed_)++;
            atomic_pending_->live--;
            atomic_unlink_conn(*entry);
            (this->*free_entry)(entry);
            entry = next;
        }
        atomic_pending_->head = first_unselected;
        if (first_unselected)
            first_unselected->prev = nullptr;
        else
            atomic_pending_->tail = nullptr;
        if (!atomic_pending_->live && !atomic_pending_->script_intent_count && atomic_activity_)
            atomic_activity_->fetch_sub(1, std::memory_order_release);
        if (atomic_promotions_) *atomic_promotions_ += promoted;
        return true;
    }

    // Phase 5: allocate the overlap map and reconstruct each key's winning candidate.
    // Install order and commit-ticket order may invert. Collapse
    // the prefix by committed argmax, then splice its winner into the first unselected
    // occurrence (or the physical table when no successor exists).
    uint64_t table_cap = 8;
    if (occurrences > UINT64_MAX / uint64_t{2}) return false;
    const uint64_t wanted_slots = occurrences * uint64_t{2};
    while (table_cap < wanted_slots) {
        table_cap *= uint64_t{2};
        if (table_cap > UINT32_MAX) return false;
    }
    if (occurrences > UINT64_MAX - occurrences / uint64_t{2}) return false;
    const uint64_t retire_slots = occurrences + occurrences / uint64_t{2};
    if (occurrences > atomic_collapse_keys_.max_size() ||
        table_cap > atomic_collapse_slots_.max_size() ||
        retire_slots > atomic_collapse_retire_.max_size())
        return false;
    try {
        atomic_collapse_keys_.clear();
        atomic_collapse_keys_.reserve(static_cast<size_t>(occurrences));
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
#if TOMO_STRICT_BUILD
        // MKOPT3: the key's first suffix occurrence from its chain (prefix marked).
        if (index) key.boundary = atomic_index_suffix_first(*index, key.hash, key.key, key.boundary_index);
        else
#endif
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
        key.winner = atomic_live_value(key.winner);
        if (!key.boundary && key.winner && !key.physical) restore++;
    }
    if (restore && !atomic_prepare_capacity(restore)) return false;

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
            key.physical_loser = (this->*exchange)(key.hash, key.key, key.winner);
            if (key.physical_loser != key.physical) std::abort();
        }
    }
    for (AtomicEntry* entry = atomic_pending_->head; entry != first_unselected;
         entry = entry->next) {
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
#if TOMO_STRICT_BUILD
        atomic_index_unlink(*entry);  // MKOPT3 item 1: grouped hashes, as below
#endif
        // Grouped hashes live in ScatterState; close before its last owner pin can drop.
        read_local_pending_unpublish(*entry);
        if (entry->group_refs && (!entry->owner_refs || --*entry->owner_refs == 0))
            entry->group_refs->fetch_sub(1, std::memory_order_release);
        if (atomic_records_freed_) (*atomic_records_freed_)++;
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
    atomic_pending_->live -= freed_entries;
    if (!atomic_pending_->live && !atomic_pending_->script_intent_count && atomic_activity_)
        atomic_activity_->fetch_sub(1, std::memory_order_release);
    if (atomic_promotions_) *atomic_promotions_ += occurrences;
    return true;
}

void atomic_promote_all_for_shutdown() {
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

// Hash reads may lazily reap the owner-visible physical value when no foreign undecided
// group covers the key. The caller holds shard ownership; another thread may publish a
// group decision, but does not install or move this owner's local objects. This predicate
// is separate from the resolver and ordinary string bodies.
bool atomic_read_owns_value(uint64_t hash, Slice key, const KvObj* value) const {
    if (!atomic_has_record(hash, key)) return true;
    if (atomic_find_physical(hash, key) != value) return false;
    const uint64_t bit = atomic_membership_bit(hash);
    for (AtomicEntry* entry = atomic_pending_->head; entry; entry = entry->next) {
        if (!(entry->membership & bit) || !entry->group_epoch ||
            entry->origin_conn_id == atomic_read_origin_conn_id_ ||
            entry->group_epoch->load(std::memory_order_acquire) != 0 ||
            (entry->group_aborted && entry->group_aborted->load(std::memory_order_acquire)))
            continue;
        if (atomic_range_covers(*entry, key)) return false;
        for (uint32_t i = 0; i < entry->count; ++i)
            if (atomic_entry_hash(*entry, i) == hash && atomic_entry_key(*entry, i).key_eq(key))
                return false;
    }
    return true;
}
