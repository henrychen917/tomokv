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
    int64_t instant = 0;
    uint64_t cut = 0;
};

// xorshift64* covers the nonzero words. Reject the incomplete residue
// class at the top before mapping to [0,bound).
uint64_t random_index(uint64_t bound) {
    const auto limit = UINT64_MAX - UINT64_MAX % bound;
    uint64_t draw;
    do {
        draw = next_random();
    } while (draw > limit);
    return (draw - 1) % bound;
}

// Random slots are the cheap way to one key: a table in use shows one after a few. The search ends
// where a walk would do as well: after as many slots as the table has, or after the time a page of
// a scan takes (slice_target.h).
struct RandomTries {
    uint64_t left;
    uint64_t started = slices::clock_ns();
    bool next() {
        if (!left--) return false;
        return left % 16 || !slices::threshold ||
               slices::clock_ns() - started < slices::Pace::kPage * slices::threshold;
    }
};

// One draw: a random key of the database by its index, else a random slot: a database without a
// complete index has at least a key per 20 slots (index_key). Null: not a key of it.
KvObj* random_slot(uint8_t physical, int& table, uint32_t& slot) {
    if constexpr (!kSingleDatabase) {
        const DbIndex* index = database_index(physical);
        if (index && index->complete()) {
            const uint32_t position =
                index->draw([this](uint64_t bound) { return random_index(bound); });
            // Almost always one key has this position. Of several, each has an entry, so each
            // must be as likely.
            KvObj* found = nullptr;
            uint64_t twins = 0;
            for_each_at(position, [&](int t, uint32_t i, uint64_t, KvObj* object) {
                if (object->key_namespace() != physical || random_index(++twins) != 0) return;
                found = object;
                table = t;
                slot = i;
            });
            return found;
        }
    }
    const uint64_t pos = random_index(capacity());
    table = pos < cap_[0] ? 0 : 1;
    slot = static_cast<uint32_t>(pos - (table ? cap_[0] : 0));
    KvObj* object = visible_ptr(table, slot, tab_[table][slot]);
    return object && object->key_namespace() == physical ? object : nullptr;
}

// Owner-turn sampling for the request's physical namespace at atomic_read_epoch_. Fresh
// non-census requests try random physical slots first; fallback resumes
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
    if (!sample.started) {
        sample.instant = expiry_paused ? -1 : cached_now_ms_;
        sample.cut = atomic_read_epoch_;
    }
    cached_now_ms_ = sample.instant;
    if (!sample.started) {
        sample.started = true;
        if (!database_keys(physical) && !atomic_has_records()) return true;
        if (!census && atomic_has_records()) {
            // Resolve at the read cut and reap nothing. A key that only a version record still
            // holds has no slot and no chance here; the walk below knows it.
            if (random_probe(sample, physical)) return true;
        } else if (!census) {
            for (RandomTries tries{capacity()}; database_keys(physical) && tries.next();) {
                int table;
                uint32_t slot;
                KvObj* object = random_slot(physical, table, slot);
                if (!object) continue;
                const Slice key = object->key();
                const uint64_t hash = hash_key(key);
                if (!expiry_paused) {
                    if (deadline_elapsed(hash, object, cached_now_ms_) &&
                        !(snapshot_active_ && table == 1) && read_retirement_available(object) &&
                        !expiry_held(deadline(hash, object)))
                        notify_flat_store_emit(this, NOTIFY_EXPIRED, NotifyEventId::Expired, key);
                    // Reported above, as a walk's reap: no command named this key.
                    const uint16_t binding = std::exchange(notify_binding_, uint16_t{0});
                    object = live_or_expire(table, hash, key, object);
                    notify_binding_ = binding;
                }
                if (!object) continue;
                sample.key.assign(key.p, key.n);
                sample.seen = 1;
                return true;
            }
            if (!database_keys(physical)) return true;
        }
    }
    const auto started = slices::clock_ns();
    auto& target = slices::targets[slices::Census];
    const auto n = target.issue(capacity(), slices::grant);
    uint64_t progress[2]{};
    sample.cursor =
        atomic_name_keys(physical, sample.cursor, n, sample.cut, progress, [&](Slice key) {
            if (random_index(++sample.seen) == 0) sample.key.assign(key.p, key.n);
        });
    slices::Measurement{slices::Census, progress[0]}.finish(started, slices::clock_ns());
    return !sample.cursor;
}

// One random visible key in one owner invocation, resolved at the bound read cut, so it was visible
// at that instant. Observational: reaps nothing. A miss does not prove the table empty: the caller
// fails its attempt (strict) or walks (random_live).
[[gnu::noinline]] bool random_probe(RandomKeyCursor& sample, uint8_t physical) {
    const bool expiry_paused = client_pause_expiry_held();
    struct ClockGuard {
        int64_t& clock;
        int64_t saved;
        ~ClockGuard() { clock = saved; }
    } clock_guard{cached_now_ms_, cached_now_ms_};
    if (expiry_paused) cached_now_ms_ = -1;
    sample.started = true;
    for (RandomTries tries{capacity()}; database_keys(physical) && tries.next();) {
        int table;
        uint32_t slot;
        KvObj* object = random_slot(physical, table, slot);
        if (!object) continue;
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
