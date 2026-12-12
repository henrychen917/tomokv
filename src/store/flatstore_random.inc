// Resumable RANDOMKEY sampling members, included inside FlatStore by flatstore.h in each
// using translation unit. The owner visits physical slots and MVCC side keys at the bound
// read cut; the request retains its cursor across owner turns. A probe miss is not emptiness.
//
// Request-owned reservoir: owns the selected key bytes and scan progress, no KvObj pointer.
// GroupAux carries it across retries; its owner task serializes updates.
struct RandomKeyCursor {
    uint64_t cursor = 0;
    uint64_t seen = 0;
    std::string key;
    bool started = false;
};

// Owner-turn sampling for the request's physical namespace at atomic_read_epoch_. Fresh
// non-census requests without records try up to 64 random physical slots; fallback resumes
// SCAN and includes pending-only predecessors in the same reservoir. SCAN budgets limit
// additional home visits, not a long probe chain or the final MVCC side-key walk.
// True completes the sample (seen == 0 means empty); false asks the caller to reschedule.
// The cursor owns the selected key copy; string allocation may throw to the caller.
// ClockGuard restores cached_now_ms_ after pause-aware sampling, including exceptional exit.
[[gnu::noinline]] bool random_live(RandomKeyCursor& sample, uint8_t physical, bool census = false) {
    const bool expiry_paused = client_pause_expiry_held();
    // Borrows the owner's clock for this call and restores it on every scope exit.
    struct ClockGuard {
        int64_t& clock;
        int64_t saved;
        ~ClockGuard() { clock = saved; }
    } clock_guard{cached_now_ms_, cached_now_ms_};
    if (expiry_paused) cached_now_ms_ = -1;
    if (!sample.started) {
        sample.started = true;
        // Pending-only predecessors need the same reservoir as physical keys.
        // Sampling only the table would give those predecessors probability zero.
        if (!census && !atomic_has_records()) {
            for (unsigned attempt = 0; attempt < 64 && size(); ++attempt) {
                const uint64_t pos = next_random() % capacity();
                const int table = pos < cap_[0] ? 0 : 1;
                const uint32_t slot = pos - (table ? cap_[0] : 0);
                KvObj* object = ptr_of(tab_[table][slot]);
                if (!object || object->key_namespace() != physical) continue;
                const Slice key = object->key();
                const uint64_t hash = hash_key(key);
                if (!expiry_paused) {
                    if (deadline_elapsed(hash, object, cached_now_ms_) &&
                        !(snapshot_active_ && table == 1) && read_retirement_available())
                        notify_flat_store_emit(this, NOTIFY_EXPIRED, NotifyEventId::Expired, key);
                    object = live_or_expire(table, hash, key, object);
                }
                if (!object) continue;
                sample.key.assign(key.p, key.n);
                sample.seen = 1;
                return true;
            }
            if (!size()) return true;
        }
#if !TOMO_STRICT_BUILD
        // FIN18: with version records present (an atomic write load) a fresh standalone request no
        // longer walks the shard at once: up to 64 random physical slots, each resolved at the bound
        // read cut, in this one owner invocation (random_probe; observational). Only a miss, or a
        // table without a visible key, falls back to the walk below (which also answers nil). The
        // strict engine's standalone RANDOMKEY probes through its own attempts (bugs15).
        else if (!census && random_probe(sample, physical, kRandomProbeTries)) {
            return true;
        }
#endif
    }
    const auto consider_key = [&](Slice key) {
        if (key.ns == physical && next_random() % ++sample.seen == 0)
            sample.key.assign(key.p, key.n);
    };
#if TOMO_STRICT_BUILD
    // STRICT11INFO: as KEYS (scatter_engine.inc), 4096 home slots per owner step under claims.
    constexpr uint32_t kRandomStep = 4096;
#else
    constexpr uint32_t kRandomStep = 256;
#endif
    sample.cursor = scan(sample.cursor, kRandomStep, [&](KvObj* object) {
        const Slice key = object->key();
        if (key.ns == physical &&
            atomic_physical_key_visible(hash_key(key), key, atomic_read_epoch_))
            consider_key(key);
    });
    if (sample.cursor) return false;
    atomic_for_each_side_key(atomic_read_epoch_, consider_key);
    return true;
}

// BUGS15: strict RANDOMKEY's single-owner sample (FIN18: also the default engine's first try under
// version records, random_live). Up to `tries` uniformly random physical slots of
// the request's namespace, each checked at the bound read cut (atomic_read_epoch_: a version
// record resolves there; otherwise the object itself, live at the pinned read instant), all in
// this one owner invocation: a key found is visible at that owner event's instant. Observational
// (reaps nothing). A miss is not emptiness: the caller fails its attempt (strict) or walks
// (default). Keys present only as a pending predecessor (no physical slot) are not sampled here;
// the census walk includes them.
static constexpr uint32_t kRandomProbeTries = 64;
[[gnu::noinline]] bool random_probe(RandomKeyCursor& sample, uint8_t physical, uint32_t tries) {
    const bool expiry_paused = client_pause_expiry_held();
    struct ClockGuard {
        int64_t& clock;
        int64_t saved;
        ~ClockGuard() { clock = saved; }
    } clock_guard{cached_now_ms_, cached_now_ms_};
    if (expiry_paused) cached_now_ms_ = -1;
    sample.started = true;
    for (uint32_t attempt = 0; attempt < tries && size(); ++attempt) {
        const uint64_t pos = next_random() % capacity();
        const int table = pos < cap_[0] ? 0 : 1;
        const uint32_t slot = static_cast<uint32_t>(pos - (table ? cap_[0] : 0));
        KvObj* object = ptr_of(tab_[table][slot]);
        if (!object || object->key_namespace() != physical) continue;
        const Slice key = object->key();
        const uint64_t hash = hash_key(key);
        const KvObj* visible = atomic_key_pending(hash, key)
                                   ? atomic_resolve(hash, key, atomic_read_epoch_)
                                   : atomic_live_value(object);
        if (!visible) continue;
        sample.key.assign(key.p, key.n);
        sample.seen = 1;
        return true;
    }
    return false;
}
