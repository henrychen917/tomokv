// Optimistic reads in strict order and their precise validation. Included in xshard.cc's
// command namespace after MultiExecState.
//
// A certificate accepts an optimistic collection when, on every participant
// owner, every observed key kept the same visible state from its sample to the
// validation: the key's change mark is unchanged (no physical change and no
// non-read lookup that could precede an in-place edit), the shard epoch is
// unchanged (FLUSH, SWAPDB, DEBUG RELOAD), re-resolving the key at the CURRENT
// M returns the same object and the same visible commit ticket (a collapse into
// the physical slot changes the ticket), and the key's own deadline does not
// fall in [read.now, now at validation). Whole-owner readers additionally need
// the same membership serial, the same M (or no MVCC records at both ends), and
// no TTL population at first entry if time advanced. Unrelated commits, polls,
// maintenance, other readers and TTL keys elsewhere on the shard do not fail it.
template <typename ReadClock>
std::pair<uint64_t, int64_t> strict_claim_instant(Server& server, ReadClock&& read_clock) {
    // Claims freeze physical mutation, but M and expiry time still advance.
    // Bracket M by equal millisecond clocks so an old prefix cannot be paired
    // with an expiry that happened only after that prefix advanced. This waits
    // for no writer or stable M: only a clock-boundary crossing resamples.
    auto before = read_clock();
    for (;;) {
        const auto cut = server.atomic_snapshot();
        const auto after = read_clock();
        if (before == after) return {cut, after};
        before = after;
    }
}

void strict_collect_enter(order::ReadCollect& read, Shard& shard, uint64_t cut,
                           int64_t now, bool fallback) {
    auto& store = shard.store();
    if (read.started) {
        // A later invocation of the same participant (a multi-stage reader):
        // its reads are validated individually; nothing is counted per task.
        if (read.store != &store) read.failed = true; // the shard moved stores: fail shut
        if (read.invocations != UINT32_MAX) ++read.invocations;
        return;
    }
    read.started = true;
    read.invocations = 1;
    read.store = &store;
    read.cut = cut;
    if (!store.strict_marks_usable()) read.failed = true;
    read.membership = store.strict_membership();
    read.epoch = store.strict_epoch();
    // The TTL population at FIRST entry, not at validation (a reap in the
    // window can empty the shard's TTL index).
    read.ttl_count = store.expire_count();
    read.field_ttl_count = store.field_expire_count();
    read.had_records = store.atomic_has_records();
    // The last claim placer already sampled the maximum watermark with
    // its common cut. A later expiry observation on another key must not
    // advance just this participant's expiry instant.
    read.now = fallback ? now : std::max(now, store.strict_expired_through());
    read.recording = !fallback;
}

// A reader has all that it wants from this owner. A part of it may not be shown yet: what its own connection
// has written or found, and with it whatever that stands on (order::resolved_above). M gets there before the
// sample counts as complete. So every check that comes after all the samples looks from a point that covers them,
// and finds a key on which the same commit was missing.
void strict_collect_covered(order::ReadCollect& read, Server& server) {
    if (__builtin_expect(read.above != 0, false)) server.atomic_commit_reach(read.above);
}

Slice txn_claim_slice(const TxnClaim&);
// The same for a reader that has claims on its keys, before the last of its owners draws the one cut of
// all of them. Nobody writes these keys now, and what its connection sent before has run.
void strict_claims_covered(const std::vector<TxnClaim>& claims, Shard& shard, Server& server,
                           uint64_t origin) {
    FlatStore& store = shard.store();
    if (!store.atomic_has_records()) return;
    const uint64_t cut = server.atomic_snapshot();
    uint64_t ticket = 0;
    for (const auto& claim : claims)
        if (!claim.key.empty())
            ticket = std::max(ticket, store.atomic_newest_seen(claim.hash, txn_claim_slice(claim),
                                                               origin, cut));
    server.atomic_commit_reach(ticket);
}

bool strict_collect_validate(order::ReadCollect& read, Shard& shard, Server& server,
                              uint64_t origin) {
#ifdef TOMO_STRICT3_READ_NO_VALIDATION
    return true; // negative-control: BUNDLE
#else
    auto& store = shard.store();
    if (!read.started || read.failed || read.store != &store || !store.strict_marks_usable())
        return false;
    if (store.strict_epoch() != read.epoch) return false;
#ifdef TOMO_STRICT3_READ_PHYSICAL_MARKER
    // negative-control: physical marks only, ignores the visible version and M
    for (const auto& key : read.reads)
        if (store.strict_key_mark(key.hash) != key.mark) return false;
    return true;
#else
    // The time first, then the cut (CommandClock).
    const auto now = std::max(CommandClock::now(), store.strict_expired_through());
    const auto cut = server.atomic_snapshot();
    // A clock step backwards cannot show that no deadline was crossed.
    if (now < read.now) return false;
    if (read.broad) {
        // The whole owner scope: presence, absence and cardinality. A record
        // decided in the window can change visible membership without a mark.
        if (store.strict_membership() != read.membership) return false;
#ifndef TOMO_STRICT4MK_NC_OLD_SERIAL
        // INFO keyspace reports the TTL populations: an overwrite that adds or
        // drops a deadline changes them without changing membership.
        if (store.expire_count() != read.ttl_count ||
            store.field_expire_count() != read.field_ttl_count) return false;
#endif
        if (cut != read.cut && (read.had_records || store.atomic_has_records())) return false;
#ifndef TOMO_STRICT4MK_NC_OLD_SERIAL
        if (now != read.now && (read.ttl_count || store.expire_count())) return false;
#else
        // negative-control: the audited serial (no membership bump on a reap
        // outside an owner task) and the TTL population read at validation.
        if (now != read.now && store.expire_count()) return false;
#endif
    }
    // Field deadlines are not per-key observable here (a read-side field reap is
    // a declared read): stay conservative only while the shard holds field TTLs.
    if (now != read.now && (read.field_ttl_count || store.field_expire_count())) return false;
    for (const auto& key : read.reads)
        if (store.strict_key_mark(key.hash) != key.mark) return false;
    const auto saved_cut = store.atomic_read_epoch();
    const auto saved_origin = store.atomic_read_origin_conn_id();
    PinnedNowMs time(shard, now);
    order::ReadCollectScope no_collection(nullptr);
    order::LookupReadScope validation_reads;
    store.atomic_set_read_context(cut, origin);
    bool equal = true;
    for (const auto& key : read.reads) {
        // Validation must be observational. find() could physically reap an
        // expired key without the command's notification sink (even for an
        // INFO census), consuming the later lazy-expiry event.
        const auto* value = store.atomic_resolve(
            key.hash, Slice(key.key.data(), key.key.size(), key.ns), cut);
#ifndef TOMO_STRICT4MK_NC_NO_TICKET
        const bool same_version = key.ticket != order::kUnknownTicket &&
                                  order::resolved_ticket == key.ticket;
#else
        const bool same_version = true; // negative-control: versioned reveal
#endif
        if (!same_version || reinterpret_cast<uintptr_t>(value) != key.value) {
            equal = false;
            break;
        }
        if (value && now != read.now) {
            // Only this key's own deadline matters: live at read.now (deadline
            // >= read.now) and expired by now (deadline < now) is a change.
            const int64_t deadline = store.deadline(key.hash, static_cast<const KvObj*>(value));
            if (deadline >= 0 && deadline >= read.now && deadline < now) {
                equal = false;
                break;
            }
        }
    }
    store.atomic_set_read_context(saved_cut, saved_origin);
    return equal;
#endif
#endif
}

// True when the unit reads under claims: one that names all its keys at once
// (strict_claim_first), any other after its one optimistic attempt.
bool strict_read_fallback(const MultiExecState& state) {
#ifdef TOMO_STRICT3_READ_NO_FALLBACK
    return false; // negative-control: hot-writer retry cycle
#else
    return state.strict_reads &&
           (state.strict_claim_first || state.attempt >= order::kReadCollectAttempts);
#endif
}
bool multi_uses_claims(const MultiExecState& state) {
    return !state.read_only || strict_read_fallback(state);
}
// Item 2: which strict read-only units need no bookkeeping ticket.
bool strict_read_decides_without_ticket(const MultiExecState& state) {
#ifdef TOMO_STRICT4MK_NC_READ_TICKET
    return false;
#else
    if (!state.strict_reads || !state.read_only || state.has_publication || !state.watched.empty() ||
        state.database_publish || state.aof_group || state.kind != MultiStateKind::Execute)
        return false;
    for (const auto& command : state.commands)
        if (command->kind == MultiCommandKind::IoLocal) return false;
    return true;
#endif
}

// The ordinary owner retry nodes remain alive until both collections join.
// No accepted result, notification or reply is published by a failed attempt.
// A participant waiting here parks (multi_exec_wait_ready) and is rung only
// when the counter it waits for reaches zero.
bool strict_multi_read_join(MultiExecState& state, Shard& shard) {
    auto& read = state.strict_reads[state.slot(shard.id())];
    if (!read.collected) {
        read.collected = true;
        strict_collect_covered(read, *state.server);
        if (state.strict_collect_pending.fetch_sub(1, std::memory_order_acq_rel) == 1)
            multi_ring_participants(state, state.server->worker_of_shard(shard.id()));
    }
    if (state.strict_collect_pending.load(std::memory_order_acquire)) return false;
    if (!read.validated) {
        // SWAPDB: a database map published after this unit was routed makes
        // its physical namespaces stale for any instant after the publication.
        // Checked on every participant (optimistic, claimed and single-owner),
        // so an accepted read validated entirely before the publication.
#ifndef TOMO_STRICT4MK_NC_NO_MAP_EPOCH
        if (DatabaseMap::Read(state.server->databases()).epoch() != state.strict_map_epoch)
            state.strict_collect_failed.store(true, std::memory_order_release);
#endif
        // A watched key was alive when its owner looked at it, but has ended by the time of these reads. The next
        // attempt finds it gone. That is its answer: nothing has been read, and it does not start over.
        if (state.watch_until.load(std::memory_order_acquire) < read.now &&
            !state.watch_failed.load(std::memory_order_acquire))
            state.strict_collect_failed.store(true, std::memory_order_release);
        // A single participant that collected in one invocation, every read
        // under one MVCC cut, is one owner event: no other task interleaved
        // with its reads and M did not move between them. (Not if one of them lies above that cut.)
        bool single = state.shards.size() == 1 && read.invocations == 1 && !read.failed &&
                      !read.above;
#ifndef TOMO_STRICT4MK_NC_ALWAYS_VALIDATE
        for (const auto& key : read.reads) single &= key.cut == read.reads.front().cut;
#else
        single = false;
#endif
        if (!strict_read_fallback(state) && !single &&
            !strict_collect_validate(read, shard, *state.server, state.origin_conn_id))
            state.strict_collect_failed.store(true, std::memory_order_release);
        read.validated = true;
        if (state.strict_validate_pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (state.strict_collect_failed.load(std::memory_order_acquire)) {
                state.decision.epoch.store(kAtomicCancelledEpoch, std::memory_order_release);
                state.decision.aborted.store(true, std::memory_order_release);
            }
            multi_ring_participants(state, state.server->worker_of_shard(shard.id()));
        }
    }
    return state.strict_validate_pending.load(std::memory_order_acquire) == 0;
}

// Parked join predicate: true once the counter this participant waits for is zero.
bool strict_multi_read_join_ready(const MultiExecState& state, uint32_t slot) {
    const auto& read = state.strict_reads[slot];
    if (!read.collected) return true;
    if (!read.validated) return state.strict_collect_pending.load(std::memory_order_acquire) == 0;
    return state.strict_validate_pending.load(std::memory_order_acquire) == 0;
}
