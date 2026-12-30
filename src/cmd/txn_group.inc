// Bare atomic groups with read dependencies use the EXEC conflict visitor and
// cold IO retry lane. Included after multi.inc in the scatter translation unit.
namespace tomo {
namespace {
std::atomic<bool> txn_barrier_witness_armed{false};

// This runs on the connection's IO during MSETNX retirement. A following MULTI
// is still unparsed behind the actual Scatter barrier claim. Merely preparing
// a barrier, or an EXEC parked on an owner after it was parsed, cannot count.
void txn_group_barrier_witness(ScatterState& state, Client& client) {
    if (!txn_barrier_witness_armed.load(std::memory_order_relaxed) || state.kind != Kind::Msetnx ||
        !state.atomic_write || !state.barrier || !client.barrier_held_by(BarrierOwner::Scatter))
        return;
    auto& conn = client;
    constexpr char next[] = "*1\r\n$5\r\nMULTI\r\n";
    if (conn.rlen() - conn.rpos() < sizeof(next) - 1 ||
        std::memcmp(conn.rbuf() + conn.rpos(), next, sizeof(next) - 1) != 0)
        return;
    state.server->note_txn(state.owner_io, TxnCounter::GroupBarriers);
}

bool txn_store_destination(const ScatterState& state) {
    return is_store_setop(state.kind) || is_store_zsetop(state.kind) ||
           state.kind == Kind::Bitop || state.kind == Kind::Pfmerge ||
           state.kind == Kind::Zrangestore || is_geo_kind(state.kind) ||
           (state.kind == Kind::Sort && state.sort_options.store);
}

TxnClaimMode txn_group_mode(Kind kind, bool store, uint32_t i) {
    return (store && i != 0) || (kind == Kind::Copy && i == 0) ? TxnClaimMode::Read
                                                             : TxnClaimMode::Write;
}

// The router has already made a distinct range for each deleting shard.
// Other short lists need only the same small duplicate scan as MultiClaimIndex.
// Keep one backing array for the whole attempt, including keys longer than
// a short string. Neither claims nor names may borrow the connection buffer
// after the reply. Wider indexed lists and dynamic claims keep their builder.
void txn_group_pack(ScatterState& state, TxnGroupAttempt& attempt, Op& op) {
    if ((!state.atomic_write && !state.atomic_apply) || !state.key_count ||
        (state.kind == Kind::Sort && state.sort_options.deref))
        return;
    const bool deleting = state.kind == Kind::Del || state.kind == Kind::Unlink;
    uint32_t positions = 0;
    size_t bytes = 0;
    if (deleting) {
        TOMO_ASSERT(attempt.slots.count == state.nsub);
        for (uint32_t i = 0; i < state.nsub; ++i) {
            const auto& group = state.groups[i];
            if (group.count > kTxnClaimsPerShard) return;
            positions += group.count;
            for (uint32_t j = 0; j < group.count; ++j)
                bytes += op.arg(state.keys[state.key_order[group.begin + j]].arg).n;
        }
    } else if (state.key_count > MultiClaimIndex::kInline) {
        return;
    } else {
        positions = state.key_count;
        for (uint32_t i = 0; i < positions; ++i) bytes += op.arg(state.keys[i].arg).n;
    }
    attempt.claim_bytes = std::make_unique_for_overwrite<char[]>(bytes);
    attempt.packed = std::make_unique<TxnClaim[]>(positions);
    char* next = attempt.claim_bytes.get();
    auto* out = attempt.packed.get();
    const bool store = txn_store_destination(state);
    for (uint32_t n = 0; n < attempt.slots.count; ++n) {
        auto* first = out;
        const auto add = [&](uint32_t i) {
            const auto& ref = state.keys[i];
            const auto name = op.arg(ref.arg);
            const auto mode = txn_group_mode(state.kind, store, i);
            if (!deleting) {
                for (auto* prior = first; prior != out; ++prior) {
                    if (prior->hash != ref.hash || !prior->key.slice().key_eq(name)) continue;
                    if (mode == TxnClaimMode::Write) prior->mode = mode;
                    return;
                }
            }
            if (name.n) std::memcpy(next, name.p, name.n);
            out->key = TxnKeyName::borrowed(Slice(next, name.n, name.ns), ref.hash);
            next += name.n;
            out->hash = ref.hash;
            out->mode = mode;
            ++out;
        };
        if (deleting) {
            const auto& group = state.groups[n];
            for (uint32_t i = 0; i < group.count; ++i) add(state.key_order[group.begin + i]);
        } else {
            for (uint32_t i = 0; i < state.key_count; ++i)
                if (attempt.slots.index[state.keys[i].shard] == n) add(i);
        }
        // The compact slot order need not match the route order.
        auto& slot = deleting ? attempt.slots.at(state.groups[n].shard) : attempt.slots.data[n];
        slot.packed = {first, out};
        slot.arrived |= 8u;
    }
}

bool txn_group_prepare(ScatterState& state, Server& server, uint32_t io, ScatterArenaPool* pool,
                       Op* op) {
    // Only non-forced script activations reach this call; each takes its optimistic slot
    // here. Escalated attempts and EXEC children take none.
    if (state.kind == Kind::Script) return script_window_admit(state);
    // Dependency-bearing writes (including deletes), pops, and MSET on a refused key.
    if (!state.atomic_apply && !state.atomic_write && !state.atomic_pop) return true;
    try {
        auto attempt = std::make_unique<TxnGroupAttempt>();
        attempt->retry.unit = &state;
        attempt->retry.owner_io = io;
        attempt->age_ns = now_ns();
        attempt->age_io = io;
        attempt->age_seq = ++server.multi_retry_lane(io).age_seq;
        // STORE destinations and dynamic SORT reads need a placement task even
        // when phase one has no source to materialize on that shard. Allocate
        // only in this cold sidecar; the arena layout and destruction stay intact.
        bool participant[256] = {};
        for (uint32_t i = 0; i < state.nsub; ++i) participant[state.groups[i].shard] = true;
        for (uint32_t i = 0; i < state.key_count; ++i) participant[state.keys[i].shard] = true;
        if (state.kind == Kind::Sort && state.sort_options.deref)
            std::fill_n(participant, server.nshards(), true);
        const auto count = std::count(participant, participant + server.nshards(), true);
        // Allocate before rebinding state.groups to attempt-owned storage. An
        // OOM must not leave the caller pointing at a destroyed placement array.
        attempt->slots.init(count, nullptr, participant);
        if (op) txn_group_pack(state, *attempt, *op);
        if (count > state.group_cap) {
            attempt->placement_groups = std::make_unique<ShardGroup[]>(server.nshards());
            std::copy_n(state.groups, state.nsub, attempt->placement_groups.get());
            state.groups = attempt->placement_groups.get();
            state.group_cap = server.nshards();
        }
        for (uint32_t sid = 0; sid < server.nshards(); ++sid) {
            // (A pop asks its owners in an order of its own.)
            if (!participant[sid] || state.atomic_pop || group_for(state, sid)) continue;
            auto& group = state.groups[state.nsub];
            group.shard = sid;
            if (state.shard_groups) state.shard_groups[sid] = state.nsub;
            ++state.nsub;
        }
        attempt->participants = state.nsub;
        // Atomic MSETNX already included every key owner and has sentinels.
        // APPLY phase one has no record wave and can safely widen its join here.
        // Direct RENAME already runs its record wave: its pending count names
        // owners, not shards. Two shards on one owner must keep a count of one.
        if (!state.atomic_write && !state.atomic_direct)
            state.pending.store(state.nsub, std::memory_order_relaxed);
        // Keep ordinary prepare's read-cut computation unchanged. A bare
        // dependency-bearing group releases that temporary cut before dispatch
        // and protects its newest-committed reads with owner intents instead.
        if (state.snapshot_registered) {
            if (!pool) std::abort();
            pool->unregister_snapshot(server, &state, io);
        }
        state.snapshot = UINT64_MAX;
        state.barrier = true;
        state.group_attempt_storage = attempt.release();
        state.watch_refs.fetch_or(ScatterState::kGroupAttemptRef, std::memory_order_relaxed);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

// Called only after an existing lifetime predicate found a nonzero count.
// The ownership bit keeps the arena on its IO's deferred list until both kinds
// of owner pin have drained, including lazy intents on read-only source shards.
// No owner can acquire a new pin after retirement and the last pin's release.
bool txn_group_release(ScatterState& state) {
    if (state.record_refs.load(std::memory_order_acquire) ||
        state.watch_refs.load(std::memory_order_acquire) != ScatterState::kGroupAttemptRef)
        return false;
    delete state.group_attempt_storage;
    state.watch_refs.store(0, std::memory_order_relaxed);
    return true;
}

// BUGS15: FLUSH's arrival and placement wait, shard by shard, for an instant at which the shard
// holds no undecided blind group (txn_blind_scan: an MSET/MSETNX/DEL... group that no claim
// orders). Under continuous multi-key writes every shard always held one, so FLUSHALL/FLUSHDB
// waited until the load stopped (20-24 s, both engines). A FLUSH refused
// that way raises the admission barrier (Server::census_barrier_raise, one count per FLUSH): new
// atomic groups wait for admission, the admitted ones decide, the shards clear and the FLUSH
// places. The count is held through phase two as well (its collapse waits for every reader
// registered below its ticket, atomic_flush_ready, and such a reader can itself wait for the
// undecided blind groups of its keys) and drops when the FLUSH completes (flush_complete) or its
// state is destroyed (xshard_destroy). Its ordering rules are unchanged: it is still the one
// claimed unit it was; only admission of new atomic groups waits while it runs.
void flush_barrier_raise(ScatterState& state) {
    auto* attempt = state.group_attempt();
    if (state.kind != Kind::Flush || !attempt ||
        attempt->flush_barrier.load(std::memory_order_acquire))
        return;
    if (!state.server->census_barrier_raise()) return;  // saturated: waits without a count
    if (attempt->flush_barrier.exchange(true, std::memory_order_acq_rel))
        state.server->census_barrier_lower();  // another owner raised it first: one count
}

// The dispatch half: does a refused unit still wait for one of these keys?
bool txn_keys_refused(const Server& server, const RouteKey* routes, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i)
        if (server.txn_key_refused(routes[i].hash)) return true;
    return false;
}

// The owner's half: an undecided blind group refused this unit's arrival or placement here. The unit
// lists its keys, so only groups that were on their way already can refuse it again. A placement that is
// given up starts over at once, and its arrival waits here for the decision of that group: the step that
// rings. No time is needed between two attempts, and there are no more of them than such groups.
[[gnu::cold, gnu::noinline]] void txn_group_refused(ScatterState& state) {
    if (state.kind == Kind::Flush) return flush_barrier_raise(state);
    state.group_attempt()->refusal.list(*state.server, [&](auto&& key, auto&& whole_shard) {
        for (uint32_t i = 0; i < state.key_count; ++i) key(state.keys[i].hash);
        // A dereferencing SORT and a capped claim list (txn_cap_claims) claim whole shards.
        if (state.key_count > kTxnClaimsPerShard ||
            (state.kind == Kind::Sort && state.sort_options.deref))
            whole_shard();
    });
}

// A fixed-key group can claim and do its local work on the first visit. A gather
// still joins before apply, and direct RENAME still waits for its source image.
// The claims are held until the decision, so there is an instant at which
// all that was read holds at once, and the order in which they were placed does not matter: a unit that an
// older one needs gives way (txn_wound). Only a blind group knows no order. If it has yet to install at an
// owner where these claims stand, the two would wait for each other. Then the unit gives up and comes back
// as an attempt that waits, before its first claim, until it has arrived everywhere (docs/design/multi-key-commands.md, 3a).
// A pop claims all its keys only in its second attempt (txn_pop.inc), which is its first one of this kind.
bool txn_first_visit(const ScatterState& state) {
    const uint32_t attempt = state.group_attempt()->attempt;
    if (state.atomic_pop) return attempt <= 1;
    if (attempt) return false;
    if (state.atomic_write) return state.kind != Kind::Mset;
    return state.atomic_apply && state.kind != Kind::Flush &&
           !(state.kind == Kind::Sort && state.sort_options.deref);
}

// Build any remaining physical claims on their owner. Retries retain the arrival barrier.
// Dynamic SORT requests are covered by whole-shard read holds from phase one.
// Only MSET can install over an undecided blind group. Even when it takes
// claims beside a refused unit it reads no predecessor. A delete must pass both scans.
bool txn_claimed_write(const ScatterState& state) {
    return state.atomic_write && state.kind == Kind::Mset;
}
TxnBlind txn_group_blind(ScatterState& state, Shard& shard, std::span<const TxnClaim> claims) {
    if (txn_claimed_write(state)) return TxnBlind::Clear;
    const auto blind = txn_blind_scan(shard, claims, &state);
    if (blind != TxnBlind::Clear) txn_group_refused(state);
    return blind;
}

bool txn_group_arrive(ScatterState& state, Shard& shard, Op& op) {
    auto* attempt = state.group_attempt();
    if (!attempt || state.aborted.load(std::memory_order_acquire)) return true;
    auto& noted = attempt->arrived[shard.id()];
    auto& claims = attempt->claims[shard.id()];
    if (!(noted & 8u)) {
        try {
            if (state.atomic_write && (state.kind == Kind::Del || state.kind == Kind::Unlink)) {
                // Preparation kept one position per physical key. Avoid a second,
                // quadratic uniqueness check when constructing the owner claims.
                const auto& group = *group_for(state, shard.id());
                claims.reserve(group.count);
                for (uint32_t i = 0; i < group.count; ++i) {
                    const auto& key = state.keys[state.key_order[group.begin + i]];
                    claims.push_back({TxnKeyName(database_owned_key(op.arg(key.arg))),
                                      key.hash,
                                      TxnClaimMode::Write,
                                      {}});
                }
            } else {
                const bool store = txn_store_destination(state);
                auto collect = [&](MultiClaimIndex* index) {
                    for (uint32_t i = 0; i < state.key_count; ++i) {
                        const auto& key = state.keys[i];
                        if (key.shard != shard.id()) continue;
                        const auto mode = txn_group_mode(state.kind, store, i);
                        const bool arena = state.kind == Kind::Script;
                        const Slice bytes = arena ? attempt->claim_keys[i] : op.arg(key.arg);
                        if (index)
                            index->add(claims, 0, TxnKeyName::borrowed(bytes, key.hash), mode,
                                       arena);
                        else
                            txn_add_claim(claims, bytes, mode, false, arena);
                    }
                };
                if (state.key_count <= MultiClaimIndex::kInline)
                    collect(nullptr);
                else {
                    MultiClaimIndex index;
                    collect(&index);
                }
            }
            if (state.kind == Kind::Flush) txn_add_claim(claims, {}, TxnClaimMode::Write, true);
            if (state.kind == Kind::Sort && state.sort_options.deref)
                txn_add_claim(claims, {}, TxnClaimMode::Read, true);
            if (claims.size() > kTxnClaimsPerShard)
                txn_cap_claims(claims, &attempt->retire_claims[shard.id()]);
            noted |= 8u;
        } catch (const std::bad_alloc&) {
            group_for(state, shard.id())->error = WorkError::Oom;
            state.aborted.store(true, std::memory_order_release);
            step_taken(state, state.server->worker_of_shard(shard.id()));
            return true;
        }
    }
#ifndef TOMO_ONEWAVE_RESTORE_BARRIER
    if (state.kind == Kind::Script || txn_first_visit(state)) return true;
#endif
    if (!(noted & 1u)) {
        if (txn_group_blind(state, shard, attempt->slots.at(shard.id()).local()) != TxnBlind::Clear) {
            step_wait_known = true;  // the undecided group's decision
            return false;
        }
        noted |= 1u;
        if (attempt->arrivals.fetch_add(1, std::memory_order_acq_rel) + 1 == attempt->participants)
            step_taken(state, state.server->worker_of_shard(shard.id()));
    }
    const bool ready = attempt->arrivals.load(std::memory_order_acquire) == attempt->participants;
    if (!ready) step_wait_known = true;  // the last arrival
#ifdef TOMO_ONEWAVE_RESTORE_BARRIER
    if (!ready && state.kind == Kind::Script)
        state.server->note_script_onewave(state.server->worker_of_shard(shard.id()),
                                          Server::ScriptOnewaveCounter::ArrivalParks);
#endif
    return ready;
}

// Puts the unit into the lines of these claims, all at once. False: it has to wait there, or it is over.
bool txn_group_place(ScatterState& state, Shard& shard, std::span<TxnClaim> claims) {
    // One lazy owner anchor keeps the sidecar and claim lists alive even on a
    // source-only shard or a failed NX. The ownership high bit is unchanged.
    UnitRef ref{&state.epoch, &state.aborted, &state, UnitRef::Kind::Group};
    auto& slot = state.group_attempt()->slots.at(shard.id());
    const int added = shard.store().atomic_unit_pin(ref, shard.id(), {}, true, &slot.anchor);
    if (added < 0) {
        group_for(state, shard.id())->error = WorkError::Oom;
        state.aborted.store(true, std::memory_order_release);
        return false;
    }
    if (added) {
        state.watch_refs.fetch_add(1, std::memory_order_release);
        const auto owner = state.server->worker_of_shard(shard.id());
        state.server->note_txn(owner, TxnCounter::Intents);
        state.server->note_txn(owner, TxnCounter::IntentsLive);
        // A fresh, entirely absent part has only a read dependency. Hold
        // that absence until decision just like a read-only STORE source.
        // Never change the mode of an already linked waiter.
        if (state.atomic_write && (state.kind == Kind::Del || state.kind == Kind::Unlink) &&
            shard.watch_absent_now(claims)) {
            slot.absent = true;
            for (auto& key : claims) key.mode = TxnClaimMode::Read;
        }
    }
    Shard::WatchReservation claim{
        &state, &state.epoch, &state.aborted, &state.watch_refs, state.commit_client, 0,
        false,  true};
    claim.unit_kind = 2;
    if (!shard.watch_place_unit(claims, claim, nullptr, !slot.packed.empty())) {
        TOMO_ASSERT(!slot.absent);
        step_wait_known = true;  // the decision of the unit that holds the key
        return false;
    }
    return !state.aborted.load(std::memory_order_acquire);
}

bool /* TOMO_TOOL_BIND txn_group_ready */ txn_group_ready(ScatterState& state, Shard& shard,
                                                          Op& op) {
    auto* attempt = state.group_attempt();
    if (!attempt) return true;  // forced EXEC child is covered by its parent's claims
    if (state.aborted.load(std::memory_order_acquire)) return false;
    auto& noted = attempt->arrived[shard.id()];
    if (noted & 2u) return true;
    if (!txn_group_arrive(state, shard, op)) return false;
    if (state.aborted.load(std::memory_order_acquire)) return false;
    auto claims = attempt->slots.at(shard.id()).local();
    auto blind = txn_group_blind(state, shard, claims);
#ifdef TOMO_ONEWAVE_TEST
    if (TOMO_ONEWAVE_TEST(3) && blind == TxnBlind::Completing) blind = TxnBlind::Clear;
#endif
    if (blind == TxnBlind::Completing) {
        step_wait_known = true;  // the undecided group's decision
        return false;
    }
    if (blind == TxnBlind::Crossing) {
#ifdef TOMO_ONEWAVE_TEST
        if (TOMO_ONEWAVE_TEST(2)) return false;
#endif
        TxnPhase placing = TxnPhase::Placing;
        if (attempt->phase.compare_exchange_strong(placing, TxnPhase::Wounded,
                                                   std::memory_order_acq_rel)) {
            if (state.kind == Kind::Script)
                state.server->note_script_onewave(state.server->worker_of_shard(shard.id()),
                                                  Server::ScriptOnewaveCounter::BlindRestarts);
            uint64_t zero = 0;
            state.epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch,
                                                std::memory_order_acq_rel);
            // The phase CAS owns this restart even if the last placer helped
            // cancel the epoch while this owner was descheduled.
            state.server->note_txn(state.server->worker_of_shard(shard.id()),
                                   TxnCounter::BlindRestarts);
            /* TOMO_TOOL_ANCHOR woundfix-group-blind-abort */
            state.aborted.store(true, std::memory_order_release);
            step_taken(state, state.server->worker_of_shard(shard.id()));
        }
        return false;
    }
    if (!txn_group_place(state, shard, claims)) return false;
    noted |= 2u;
    if (attempt->placements.fetch_add(1, std::memory_order_acq_rel) + 1 == attempt->participants) {
        TxnPhase placing = TxnPhase::Placing;
        if (!attempt->phase.compare_exchange_strong(placing, TxnPhase::Executing,
                                                    std::memory_order_acq_rel)) {
            // A wound publishes phase before epoch. Complete its cancellation
            // before any completion/commit consumer can see a terminal abort.
            uint64_t zero = 0;
            state.epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch,
                                                std::memory_order_acq_rel);
            state.aborted.store(true, std::memory_order_release);
            return false;
        }
        attempt->refusal.drop();  // held claims now keep blind groups out
        if (txn_claimed_write(state))
            state.server->note_txn(state.server->worker_of_shard(shard.id()),
                                   TxnCounter::GroupClaimedWrites);
    }
    noted |= 4u;  // plain writers cannot pass a shard that has started its read phase
#ifdef TOMO_ONEWAVE_TEST
    if (TOMO_ONEWAVE_TEST(6)) noted &= ~4u;
#endif
    return true;
}
void txn_group_cancel(ScatterState& state, uint32_t shard) {
    if (!state.group_attempt() || state.aborted.load(std::memory_order_acquire) ||
        state.epoch.load(std::memory_order_acquire))
        return;
    state.server->note_txn(state.server->worker_of_shard(shard), TxnCounter::OrderViolations);
}

bool txn_group_touch(ScatterState& state, Shard& shard, uint64_t hash, Slice key, bool) {
    if (!state.group_attempt()) return true;
    if (state.epoch.load(std::memory_order_acquire) == kAtomicCancelledEpoch ||
        state.aborted.load(std::memory_order_acquire))
        return false;
    bool ready = true;
    shard.store().atomic_visit_unit_records(
        hash, key, false,
        [&](AtomicEntry& entry) {
            if (entry.group == &state) return;
            auto epoch = entry.group_epoch ? entry.group_epoch->load(std::memory_order_acquire)
                                           : entry.epoch;
            if (auto* parent = multi_record_decision(entry))
                if (parent->aborted.load(std::memory_order_acquire)) return;
            if (epoch == kAtomicCancelledEpoch ||
                (entry.group_aborted && entry.group_aborted->load(std::memory_order_acquire)))
                return;
            if (!epoch && entry.group && entry.group->kind == Kind::Script) {
                multi_cancel_record(entry);
                epoch = entry.group_epoch->load(std::memory_order_acquire);
                if (epoch == kAtomicCancelledEpoch) return;
            }
            if (!epoch) {
                state.server->note_txn(state.server->worker_of_shard(shard.id()),
                                       TxnCounter::OrderViolations);
                ready = false;
            } else if (
#if TOMO_STRICT_BUILD
                // In strict mode write-capable scripts are claim-first.
                // script_has_writes is only known after RUN, so cannot
                // classify a read-only fallback during placement.
                !(state.strict_script_reads && !state.script_claim_first) &&
#endif
                entry.origin_conn_id != state.origin_conn_id &&
                !txn_ticket_decided(*state.server, state.group_attempt()->arrived[shard.id()],
                                    epoch)) {
                state.server->note_txn(state.server->worker_of_shard(shard.id()),
                                       TxnCounter::Waits);
                ready = false;
            }
        },
        state.server->atomic_snapshot());
    return ready;
}

TxnGroupRead txn_group_read_prepare(ScatterState& state, Shard& shard, Op& op) {
    if (!state.group_attempt()) return TxnGroupRead::Ready;
    if (!txn_group_ready(state, shard, op))
        return state.aborted.load(std::memory_order_acquire) ? TxnGroupRead::Done
                                                             : TxnGroupRead::Wait;
    const auto& group = *group_for(state, shard.id());
    for (uint32_t i = 0; i < group.count; ++i) {
        if (sort_deref_gathering(state)) {
            const auto& request =
                state.sort_deref->requests[state.sort_deref->key_order[group.begin + i]];
            if (!txn_group_touch(state, shard, request.hash, sort_deref_key(request)))
                return state.aborted.load(std::memory_order_acquire) ? TxnGroupRead::Done
                                                                     : TxnGroupRead::Wait;
        } else {
            const auto& key = state.keys[state.key_order[group.begin + i]];
            if (!txn_group_touch(state, shard, key.hash, op.arg(key.arg)))
                return state.aborted.load(std::memory_order_acquire) ? TxnGroupRead::Done
                                                                     : TxnGroupRead::Wait;
        }
    }
    return TxnGroupRead::Ready;
}
bool txn_group_decide(ScatterState& state, uint64_t ticket) {
    if (state.aborted.load(std::memory_order_acquire)) {
        // OOM or an NX veto can skip the last-placement CAS. Close placement
        // before deciding this terminal abort, so a delayed wound cannot turn
        // it into a cancelled unit after it has already answered. If the wound
        // won, finish its cancellation instead. Ordinary errors keep tickets.
        TxnPhase placing = TxnPhase::Placing;
        if (!state.group_attempt()->phase.compare_exchange_strong(placing, TxnPhase::Executing,
                                                                  std::memory_order_acq_rel) &&
            placing == TxnPhase::Wounded) {
            uint64_t zero = 0;
            state.epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch,
                                                std::memory_order_acq_rel);
        }
    }
    uint64_t undecided = 0;
    if (state.epoch.compare_exchange_strong(undecided, ticket, std::memory_order_acq_rel)) {
        return true;
    }
    if (undecided != kAtomicCancelledEpoch) std::abort();
    // The doomer may be suspended after its CAS but before the flag store.
    // Publish the abort before the batch's existing abort/completion branch.
    state.aborted.store(true, std::memory_order_release);
    return false;
}

// Does each part of this unit judge lifetimes by the clock of its step (LiveUntil)? Else all go by one instant.
bool txn_group_judges_by_step(const ScatterState& state) {
    return state.kind != Kind::Flush && !(state.kind == Kind::Sort && state.sort_options.deref) &&
           state.key_count <= kTxnClaimsPerShard &&
           state.group_attempt()->lapses < state.key_count;
}
// Does the unit stand on what this part finds alive now? A second wave installs what the first has decided, and a
// script computes on copies of its keys.
bool txn_group_judges(const ScatterState& state) {
    return state.kind == Kind::Script ? state.script_phase == ScriptPhase::Place
                                      : state.phase == 1 || state.atomic_direct;
}
// Right before the decision: a key that this unit found alive has ended meanwhile. It starts over. Scripts ask in
// script_group_final.
void txn_group_check_lifetimes(ScatterState& state, CommandClock::Deciding& deciding, uint32_t worker) {
    auto& attempt = *state.group_attempt();
    if (LiveUntil::still(attempt.live_until, deciding, worker)) return;
    ++attempt.lapses;
    uint64_t undecided = 0;
    if (state.epoch.compare_exchange_strong(undecided, kAtomicCancelledEpoch,
                                            std::memory_order_acq_rel))
        state.aborted.store(true, std::memory_order_release);
}

ScatterFinish txn_group_retry(Server& server, ThreadCtx& self, Ring& ring, const Task& task) {
    auto& state = *task.scatter;
    if (!state.group_attempt() || state.multi_child ||
        state.epoch.load(std::memory_order_acquire) != kAtomicCancelledEpoch)
        std::abort();
    aof_abort_scatter_group(state);
    notify_discard_speculative(state.notify, state.origin_conn_id);
    step_taken(state, self.id());
    server.atomic_apply_close(self.id(), state.apply_open);
    read_cut_done(server, state, state.owner_io);  // the next attempt has its own
    state.commit_next = nullptr;
    state.commit_client = task.client;
    state.commit_op_id = task.op_id;
    state.commit_shard = task.shard;
    // The retry consumer may retire the state as soon as it is published.
    multi_post_node(server, self, &ring, state.owner_io, state.group_attempt()->retry);
    return ScatterFinish::Waiting;
}

// Called only from the existing atomic completion arm. Ordinary scatters
// retain the original completion interpreter and test sequence.
template <bool IofusedPrivateQueue>
ScatterFinish txn_group_complete(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                                 Op& op) {
    ScatterState& state = *task.scatter;
    if (state.kind == Kind::Flush) return flush_complete(server, self, ring, task, op);
    if (state.kind == Kind::Script) {
        if (state.script_phase == ScriptPhase::Apply && !state.script_resume_post &&
            !complete_owner_record_wave(state, self.id()))
            return ScatterFinish::Waiting;
        return xshard_complete_script<IofusedPrivateQueue>(server, self, ring, task, op, state);
    }
    auto final = [&]() {
        if (op.spec->flags & CmdFlags::NotifySelected)
            notify_xshard_finished(server.shard(task.shard), op, state);
        // Every participating owner has installed its share of this group -- this is the last
        // owner, running on an EX thread. That is the instant the group stops being able to
        // straddle a snapshot cut, and it is much earlier than reply retirement, which happens on
        // the admitting IO thread (the very thread a blocking SAVE occupies).
        server.atomic_apply_close(self.id(), state.apply_open);
        return ScatterFinish::Final;
    };
    if (state.atomic_write || (state.atomic_apply && state.phase == 2)) {
        if (!complete_owner_record_wave(state, self.id())) return ScatterFinish::Waiting;
    }
    if (state.pending.fetch_sub(1, std::memory_order_acq_rel) != 1) return ScatterFinish::Waiting;
    if (state.kind == Kind::Sort && state.sort_options.deref && state.phase == 1) {
        const auto error = advance_sort_deref(state, op);
        if (error != WorkError::None) {
            state.final_reply = FinalReply::Work;
            state.final_error = error;
            return state.group_attempt() ? ScatterFinish::CommitQueued : final();
        }
        if (sort_deref_gathering(state)) {
            if (publish_sort_deref<IofusedPrivateQueue>(server, self, ring, task, state))
                return ScatterFinish::Waiting;
            return state.group_attempt() ? ScatterFinish::CommitQueued : final();
        }
    }
    if (state.atomic_write) {
        WorkError error;
        if (first_error(state, error)) {
            state.aborted.store(true, std::memory_order_release);
            aof_abort_scatter_group(state);
            state.final_reply = FinalReply::Work;
            state.final_error = error;
            if (state.group_attempt()) return ScatterFinish::CommitQueued;
            return final();
        }
        if (state.aborted.load(std::memory_order_acquire)) {
            aof_abort_scatter_group(state);
            // MSETNX existence is a normal failed condition, not a work error. Its installed
            // candidates (if another owner got that far) remain forever invisible at epoch zero.
            if (state.kind == Kind::Msetnx) {
                state.final_reply = FinalReply::Integer;
                state.final_integer = 0;
            } else {
                state.final_reply = FinalReply::Internal;
            }
            // The commit batch retries a wounded attempt and decides any other abort.
            if (state.group_attempt()) return ScatterFinish::CommitQueued;
            return final();
        }
        if (state.kind == Kind::Msetnx) {
            state.final_reply = FinalReply::Integer;
            state.final_integer = 1;
        }
        if (state.group_attempt() &&
            state.epoch.load(std::memory_order_acquire) == kAtomicCancelledEpoch)
            return txn_group_retry(server, self, ring, task);
        if (!state.multi_child) return ScatterFinish::CommitQueued;
        return final();
    }
    if (state.phase == 2) {
        if (state.atomic_apply && state.group_attempt() &&
            state.epoch.load(std::memory_order_acquire) == kAtomicCancelledEpoch)
            return txn_group_retry(server, self, ring, task);
        const bool commit_ready = finish_phase2(state);
        if (commit_ready || state.group_attempt()) return ScatterFinish::CommitQueued;
        if (state.aof_group) {
            const uint64_t ticket = state.epoch.load(std::memory_order_acquire);
            if (ticket && !state.aborted.load(std::memory_order_acquire))
                aof_commit_scatter_group(state, self, ring, ticket);
            else
                aof_abort_scatter_group(state);
        }
        blocking_wake_published(server, self, ring, state);
        return final();
    }
    if (state.kind == Kind::Pfcount) {
        finish_pfcount(state);
        return final();
    }
    if (state.kind == Kind::Lcs) {
        finish_lcs(state);
        return final();
    }
    if (!state.two_hop) return final();
    const bool phase1_final = finish_phase1(state, op);
    if (state.atomic_apply && state.group_attempt()) {
        if (state.epoch.load(std::memory_order_acquire) == kAtomicCancelledEpoch)
            return txn_group_retry(server, self, ring, task);
        // Even an empty/error result must decide its read dependencies before
        // replying. No phase-two record exists to cover these read-only keys.
        if (phase1_final) return ScatterFinish::CommitQueued;
    }
    if (phase1_final) {
        return final();
    }
    if (publish_phase2<IofusedPrivateQueue>(server, self, ring, task, op, state))
        return ScatterFinish::Waiting;
    return state.group_attempt() ? ScatterFinish::CommitQueued : final();
}

template <bool IofusedPrivateQueue>
void txn_group_redispatch(Server& server, ThreadCtx& self, Ring& ring, ScatterArenaPool& pool,
                          ScatterState& previous) {
    auto& attempt = *previous.group_attempt();
    Client& client = *previous.commit_client;
    Op& op = client.rob().at(previous.commit_op_id);
    // A save has raised its barrier: the next pass enters this worker among those that its end rings.
    auto again = [&] { multi_enqueue_node(server, self.id(), attempt.retry); };
    // Nobody announces memory. Nothing of the command has been applied, so it answers as a first
    // attempt does that finds none.
    auto no_memory = [&] {
        op.clear_reply();
        previous.final_reply = FinalReply::Work;
        previous.final_error = WorkError::Oom;
        op.state.store(OpState::Done, std::memory_order_release);
    };
    if (previous.kind == Kind::Flush && previous.phase == 2) {
        (void)flush_redispatch<IofusedPrivateQueue>(server, self, ring, previous);
        return;
    }
    // The connection may have closed since. An orderly close (QUIT, a protocol error) still owes
    // the reply, so the command retries. A lost transport abandons it: the wounded attempt wrote
    // nothing, and nobody is left to be told about a later one.
    if (client.transport_lost() || client.dead()) {
        previous.final_reply = FinalReply::Internal;
        op.state.store(OpState::Done, std::memory_order_release);
        return;
    }
    if (server.txn_retry_held(&attempt.retry)) {
        again();
        return;
    }
    op.clear_reply();
    ScatterDispatch dispatch;
    // Transfer the still-live admission lease, as EXEC retries do. force_atomic
    // it does not turn this bare command into an EXEC child.
    const auto prepared =
        xshard_prepare(server, op, pool, self.id(), client.id(), dispatch, true, &client);
    if (prepared == ScatterPrepare::Backpressure) {
        op.clear_reply();
        self.task_line().retry_blocked = true;  // no read cut is free: see multi_dispatch_attempt
        return;
    }
    if (prepared != ScatterPrepare::Ready) return no_memory();
    ScatterState* next = dispatch.state;
    if (next->group_attempt() || next->snapshot_registered || !next->atomic_group) std::abort();
    if (!txn_group_prepare(*next, server, self.id(), nullptr, &op) ||
        ((next->atomic_write || next->atomic_direct || next->kind == Kind::Flush) &&
         !aof_prepare_scatter_group(*next))) {
        xshard_abandon_unpublished(next, pool, self.id());
        return no_memory();
    }
    uint32_t needed[kMaxThreads] = {};
    for (uint32_t i = 0; i < next->nsub; ++i)
        ++needed[server.worker_of_shard(next->groups[i].shard)];
    for (uint32_t tid = 0; tid < server.nthreads(); ++tid) {
        if (needed[tid] && !self.retry_task_room(server.thread(tid), needed)) {
            xshard_abandon_unpublished(next, pool, self.id());
            return;
        }
    }
    if (!try_apply_open(server, self.id(), next->apply_open)) {
        xshard_abandon_unpublished(next, pool, self.id());
        again();
        return;
    }
    next->group_attempt()->attempt = attempt.attempt + 1;
    next->group_attempt()->lapses = attempt.lapses;
    next->group_attempt()->age_ns = attempt.age_ns;
    next->group_attempt()->age_io = attempt.age_io;
    next->group_attempt()->age_seq = attempt.age_seq;
    next->group_attempt()->refusal.take(attempt.refusal);
    // BUGS15: a held FLUSH admission-barrier count moves to the next attempt of the same FLUSH
    // (the wounded attempt is destroyed below without dropping it).
    if (__builtin_expect(attempt.flush_barrier.load(std::memory_order_relaxed), false))
        next->group_attempt()->flush_barrier.store(
            attempt.flush_barrier.exchange(false, std::memory_order_acq_rel),
            std::memory_order_release);
    next->admitted = previous.admitted;
    next->admission_generation = previous.admission_generation;
    previous.admitted = false;
    next->blocking_origin = previous.blocking_origin;
    previous.blocking_origin = nullptr;
    const uint64_t op_id = previous.commit_op_id;
    op.attach_scatter_state(next);
    if (server.wb_group_thread(self.id())) {
        op.wb_owners_lo = op.wb_owners_hi = 0;
        for (uint32_t i = 0; i < next->nsub; ++i)
            wblat::route(client, op, op_id, server.worker_of_shard(next->groups[i].shard), true);
    }
    // The one outstanding client group/ROB claim spans both attempts. Do not
    // retire the resumed blocking command or expose a quiescent gap here.
    xshard_destroy(&previous, pool, self.id());
    server.note_txn(self.id(), TxnCounter::GroupRetries);
    // The last post lets the wave complete and its completer rebuild the groups.
    const uint32_t nsub = next->nsub;
    for (uint32_t i = 0; i < nsub; ++i) {
        const int32_t sid = next->groups[i].shard;
        auto& owner = server.thread(server.worker_of_shard(sid));
        if (!scatter_post_task_quiet<IofusedPrivateQueue>(
                owner, self.id(), Task{&client, op_id, sid, next}, self.sig()))
            std::abort();
    }
    for (uint32_t tid = 0; tid < server.nthreads(); ++tid)
        if (needed[tid]) server.thread(tid).flush_task_notify(self.id(), ring, self.sig());
}

void txn_group_shutdown(ScatterState& state, ScatterArenaPool& pool) {
    auto& server = *state.server;
    state.epoch.store(kAtomicCancelledEpoch, std::memory_order_relaxed);
    state.aborted.store(true, std::memory_order_relaxed);
    aof_abort_scatter_group(state);
    for (uint32_t sid = 0; sid < server.nshards(); ++sid)
        if (state.group_attempt()->slots.index[sid] != UINT16_MAX)
            server.shard(sid).watch_finish_unit(state.group_attempt()->slots.at(sid).local(), &state);
    Client& client = *state.commit_client;
    Op& op = client.rob().at(state.commit_op_id);
    if (state.blocking_origin) blocking_scatter_retire(server, client, state);
    client.atomic_group_finished();
    op.detach_scatter_state();
    op.state.store(OpState::Done, std::memory_order_relaxed);
    xshard_destroy(&state, pool, state.owner_io);
}
}  // namespace

void txn_barrier_witness(bool armed) {
    txn_barrier_witness_armed.store(armed, std::memory_order_relaxed);
}

void atomic_free_unit_intent(UnitRef* allocation) {
    const UnitRef& unit = *allocation;
    if (unit.unit_kind == UnitRef::Kind::Group) {
        auto& state = *static_cast<ScatterState*>(const_cast<void*>(unit.unit));
        auto& intent = *reinterpret_cast<AtomicScriptIntent*>(allocation + 1);
        const uint32_t shard =
            intent.kind == 2 ? intent.hash : state.server->router().shard_of(intent.hash);
#if TOMO_STRICT_BUILD
        if (state.strict_script_reads && state.strict_script_reads[shard].expiry_hold) {
            state.strict_script_reads[shard].expiry_hold = false;
            state.server->shard(shard).store().strict_expiry_unpin();
        }
#endif
        state.server->shard(shard).watch_finish_unit(state.group_attempt()->slots.at(shard).local(),
                                                     &state);
        state.server->shard(shard).watch_finish_unit(state.group_attempt()->retire_claims[shard],
                                                     &state);
        const bool embedded = !intent.refs;
        if (embedded) intent.kind = 0;  // unlinked, before IO may destroy the slot
        if (state.watch_refs.fetch_sub(1, std::memory_order_release) == 0) std::abort();
        if (embedded) return;
    }
    std::free(allocation);
}

}  // namespace tomo
