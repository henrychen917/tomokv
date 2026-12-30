// A pop from the first of several keys that has an element (LMPOP, ZMPOP, and BLPOP and its family when their
// keys live on several shards). Included after txn_group.inc in the scatter translation unit.
//
// The command goes through its keys in order and takes from the first one that is there. That has to be true at
// one instant, and the keys belong to several owners. THE RULE: a key that this unit has found empty stays empty
// until it has popped, because the unit claims it. The claim is for reading: any number of consumers can find the
// same key empty at once, and only a writer waits. A key that is there needs no claim, because the pop looks at
// it again in the step in which it takes. So the consumers of one queue do not wait for each other.
//
//   1. The owner of the first key looks alone. If the key is there it pops, and nobody else is asked.
//   2. Otherwise it claims the key, and all the other owners look at once. An owner whose key is there, and that
//      knows that everything before it is empty and claimed, pops in this visit.
//   3. The last of them decides: the first key that was there is popped by its owner, or nothing was there.
//
// An owner that finds in step 3 that the element has gone, or that somebody else holds the key, may not wait: the
// unit holds claims, and that other one cannot know what it waits for. It gives up, and the next attempt claims
// all its keys for writing before it looks, as MSETNX does. It keeps its age, so it gets them. Under those claims
// a key can go only because its lifetime ends, and nobody can make a new one. Then the next key that is there is popped.
//
// A unit that has popped is never sent back: it leaves the phase Placing before it takes. docs/design/blocking-commands.md
// has the proof, tests/claimlive_claims.py the model.
namespace tomo {
namespace {

// The claims of this attempt go back, and the IO starts the next one. False: another owner has popped already, or
// somebody else has sent the unit back.
bool pop_give_up(ScatterState& state, uint32_t worker, TxnPhase from) {
    if (!state.group_attempt()->phase.compare_exchange_strong(from, TxnPhase::Wounded, std::memory_order_acq_rel))
        return false;
    uint64_t undecided = 0;
    state.epoch.compare_exchange_strong(undecided, kAtomicCancelledEpoch, std::memory_order_acq_rel);
    state.aborted.store(true, std::memory_order_release);
    step_taken(state, worker);
    return true;
}

// One owner's visit.
struct PopVisit {
    ScatterState& state;
    Shard& shard;
    Op& op;
    ShardGroup& group;
    TxnGroupAttempt& attempt;
    std::vector<TxnClaim>& claims;
    const uint32_t worker;

    PopVisit(ScatterState& unit, Shard& home, Op& command)
        : state(unit), shard(home), op(command), group(*group_for(unit, home.id())),
          attempt(*unit.group_attempt()), claims(attempt.claims[home.id()]),
          worker(unit.server->worker_of_shard(home.id())) {}

    uint32_t position(uint32_t i) const { return state.key_order[group.begin + i]; }
    Slice name(uint32_t pos) const { return op.arg(state.keys[pos].arg); }
    KvObj* find(uint32_t pos) const {
        const uint64_t hash = state.keys[pos].hash;
        KvObj* const found = shard.notify_carrier() ? shard.store_find<true>(hash, name(pos))
                                                    : shard.store().find(hash, name(pos));
        if (!found || !blocking_last_look(state.blocking_origin)) return found;
        // At the end of a client's time a key of another type is nothing to it. Nor does it take what is for somebody
        // in front of it: then the key is neither empty nor there, and the unit pops nothing at all.
        if (static_cast<Type>(found->type) != (state.kind == Kind::Lmpop ? Type::List : Type::Zset)) return nullptr;
        return blocking_for_another(state.blocking_origin, pos) ? nullptr : found;
    }
    bool claimed(uint32_t pos) const {
        for (const TxnClaim& claim : claims)
            if (claim.hash == state.keys[pos].hash && txn_claim_slice(claim) == name(pos)) return true;
        return false;
    }
    // The first key here that is there. Everything before it at this owner is empty then.
    bool nothing_before(uint32_t pos) const {
        const uint64_t empty = attempt.pop_empty.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < pos; ++i)
            if (state.keys[i].shard != uint32_t(shard.id()) && !(empty >> i & 1)) return false;
        return true;
    }

    // Takes from this key, now. False: come back, a save has to take its picture of the key first.
    bool pop(uint32_t pos) {
        if (blocking_not_its_turn(state.blocking_origin)) return true;
        const uint64_t hash = state.keys[pos].hash;
        if (shard.store().snapshot_active() &&
            shard.store().snapshot_prepare_write(hash, name(pos)) == FlatStore::SnapshotWriteResult::Pending)
            return false;
        // From here on nobody can send this unit back.
        TxnPhase placing = TxnPhase::Placing;
        if (state.phase == 1 && attempt.pop_light &&
            !attempt.phase.compare_exchange_strong(placing, TxnPhase::Executing, std::memory_order_acq_rel))
            return true;
        const XshardPopResult popped = live_pop(state, shard, op, pos);
        if (popped == XshardPopResult::Missing ||
            (popped == XshardPopResult::WrongType && blocking_last_look(state.blocking_origin))) {
            if (attempt.pop_light)  // others have emptied it since this unit looked, or made something else of it
                (void)pop_give_up(state, worker, TxnPhase::Executing);
            else
                on_from(pos);
            return true;
        }
        state.selected = pos;
        attempt.pop_changed = popped == XshardPopResult::Popped;
        attempt.pop_done.store(true, std::memory_order_release);
        step_taken(state, worker);  // the other owners need not look any more
        return true;
    }

    // This unit holds all keys for writing, so the lifetime of this one has ended. Then it is the turn of the next key
    // that is there. pop_complete chooses that among all owners.
    void on_from(uint32_t pos) {
        state.images[pos].present = false;
        for (uint32_t next = pos + 1; next < state.key_count; ++next)
            if (state.keys[next].shard == uint32_t(shard.id()) && find(next)) {
                state.images[next].present = true;
                return;
            }
    }

    // Before the first claim. Is the first key of all here, and there? Then it is popped without any claim.
    // Otherwise the claims are written down: what is empty for reading, and for writing what this visit would
    // have popped if nobody else held it. True: the visit is over, `again` says whether there is another one.
    bool before_claims(bool& again) {
        FlatStore& store = shard.store();
        uint32_t there = UINT32_MAX, before = 0;
        bool settled = true;
        for (; before < group.count; ++before) {
            const uint32_t pos = position(before);
            cancel_applied_scripts(store, state.keys[pos].hash, name(pos), &state);
            // Only a unit that holds the key for writing, or an undecided blind group, could change it while this
            // owner is here. That is asked first: what is decided in between is found then.
            const bool steady = !store.atomic_may_have_blind_records() &&
                                !shard.watch_foreign_writer(name(pos), &state);
            if (find(pos)) {
                there = pos;
                break;
            }
            settled &= steady;
        }
        bool held = false;
        if (there != UINT32_MAX && settled && nothing_before(there)) {
            held = !shard.watch_group_write_ready(name(there), &state);
            if (!held) {
                again = !pop(there);
                return true;
            }
        }
        for (uint32_t i = 0; i < before; ++i) txn_add_claim(claims, name(position(i)), TxnClaimMode::Read);
        if (held) txn_add_claim(claims, name(there), TxnClaimMode::Write);
        return false;
    }
};

ScatterTaskResult pop_look(const Task& task, Shard& shard, Op& op) {
    ScatterState& state = *task.scatter;
    PopVisit visit(state, shard, op);
    TxnGroupAttempt& attempt = visit.attempt;
    // Another owner has popped, or the unit is sent back: this visit has nothing to do.
    if (state.aborted.load(std::memory_order_acquire) || attempt.pop_done.load(std::memory_order_acquire))
        return ScatterTaskResult::Complete;
    const auto wait = [&] {
        return state.aborted.load(std::memory_order_acquire) ? ScatterTaskResult::Complete
                                                             : ScatterTaskResult::Defer;
    };
    MoverLiveRead live(shard.store(), state);
    uint8_t& noted = attempt.arrived[shard.id()];
    if (!attempt.pop_light) {
        const auto prepared = txn_group_read_prepare(state, shard, op);
        if (prepared != TxnGroupRead::Ready)
            return prepared == TxnGroupRead::Wait ? ScatterTaskResult::Defer : ScatterTaskResult::Complete;
    } else if (!(noted & 2u)) {
        if (!(noted & 8u)) {
            try {
                bool again = false;
                if (visit.before_claims(again)) return again ? wait() : ScatterTaskResult::Complete;
            } catch (const std::bad_alloc&) {
                visit.group.error = WorkError::Oom;
                state.aborted.store(true, std::memory_order_release);
                step_taken(state, visit.worker);
                return ScatterTaskResult::Complete;
            }
            noted |= 8u;
        }
        if (!visit.claims.empty()) {
            switch (txn_group_blind(state, shard, visit.claims)) {
                case TxnBlind::Clear: break;
                case TxnBlind::Completing:
                    step_wait_known = true;  // the undecided group's decision
                    return wait();
                case TxnBlind::Crossing:
                    (void)pop_give_up(state, visit.worker, TxnPhase::Placing);
                    return ScatterTaskResult::Complete;
            }
            if (!txn_group_place(state, shard, visit.claims)) return wait();
        }
        noted |= 2u | 4u;  // from here on writers respect the claims
    }
    // The look that counts: what is claimed stays as it is until the unit is over.
    uint64_t empty = 0;
    uint32_t there = UINT32_MAX;
    for (uint32_t i = 0; i < visit.group.count && there == UINT32_MAX; ++i) {
        const uint32_t pos = visit.position(i);
        const bool claimed = !attempt.pop_light || visit.claimed(pos);
        if (attempt.pop_light && claimed && !txn_group_touch(state, shard, state.keys[pos].hash, visit.name(pos), true))
            return wait();
        if (visit.find(pos)) {
            there = pos;
        } else if (!claimed) {
            // It was there when the claims were written down and has been emptied while this unit waited.
            (void)pop_give_up(state, visit.worker, TxnPhase::Placing);
            return ScatterTaskResult::Complete;
        } else if (pos < 64) {
            empty |= uint64_t{1} << pos;
        }
    }
    if (empty && !blocking_not_its_turn(state.blocking_origin))
        attempt.pop_empty.fetch_or(empty, std::memory_order_acq_rel);
    if (there == UINT32_MAX) return ScatterTaskResult::Complete;
    state.images[there].present = true;
    if (attempt.pop_light && visit.nothing_before(there) &&
        shard.watch_group_write_ready(visit.name(there), &state) && !visit.pop(there))
        return ScatterTaskResult::Defer;
    return ScatterTaskResult::Complete;
}

// The second visit: this owner has the first key that was there. All claims stand, and nobody can send the unit back
// any more.
ScatterTaskResult pop_act(const Task& task, Shard& shard, Op& op) {
    ScatterState& state = *task.scatter;
    PopVisit visit(state, shard, op);
    if (state.aborted.load(std::memory_order_acquire)) return ScatterTaskResult::Complete;
    const uint32_t pos = state.selected;
    MoverLiveRead live(shard.store(), state);
    cancel_applied_scripts(shard.store(), state.keys[pos].hash, visit.name(pos), &state);
    if (visit.attempt.pop_light && !shard.watch_group_write_ready(visit.name(pos), &state)) {
        (void)pop_give_up(state, visit.worker, TxnPhase::Executing);
        return ScatterTaskResult::Complete;
    }
    return visit.pop(pos) ? ScatterTaskResult::Complete : ScatterTaskResult::Defer;
}

ScatterTaskResult execute_pop(const Task& task, Shard& shard, Op& op) {
#if TOMO_STRICT_BUILD
    // It looks at a key in the step in which it takes, so it judges as whoever looked at that key before.
    PinnedNowMs now(shard, std::max(shard.now_ms(), shard.store().strict_expired_through()));
#endif
    return task.scatter->phase == 1 ? pop_look(task, shard, op) : pop_act(task, shard, op);
}

// The next wave visits the owners of the first `count` positions in hop2.
void pop_wave(Server& server, ThreadCtx& self, Ring& ring, const Task& task, uint32_t count, uint8_t phase) {
    ScatterState& state = *task.scatter;
    reset_groups(state);
    build_groups(state, state.hop2, count);
    state.phase = phase;
    state.pending.store(state.nsub, std::memory_order_release);
    publish_owner_wave(server, self, ring, task, state);
}

ScatterFinish pop_complete(Server& server, ThreadCtx& self, Ring& ring, const Task& task) {
    ScatterState& state = *task.scatter;
    if (state.pending.fetch_sub(1, std::memory_order_acq_rel) != 1) return ScatterFinish::Waiting;
    TxnGroupAttempt& attempt = *state.group_attempt();
    const auto refused = [&](WorkError error) {
        state.final_reply = FinalReply::Work;
        state.final_error = error;
        return ScatterFinish::CommitQueued;
    };
    const auto again = [&] {
        // A wound publishes the phase before the epoch. Finish its cancellation, if it is not done yet.
        uint64_t undecided = 0;
        state.epoch.compare_exchange_strong(undecided, kAtomicCancelledEpoch, std::memory_order_acq_rel);
        state.aborted.store(true, std::memory_order_release);
        return txn_group_retry(server, self, ring, task);
    };
    if (attempt.phase.load(std::memory_order_acquire) == TxnPhase::Wounded) return again();
    if (WorkError error; first_error(state, error)) return refused(error);
    if (attempt.pop_done.load(std::memory_order_acquire)) {
        if (!attempt.pop_changed) return refused(static_cast<WorkError>(state.status[state.selected]));
        state.final_reply = state.kind == Kind::Lmpop ? FinalReply::Lmpop : FinalReply::Zmpop;
        return ScatterFinish::CommitQueued;
    }
    if (state.phase == 1) {
        if (std::exchange(attempt.pop_alone, false)) {
            // Only the owner of the first key has looked so far.
            uint32_t rest = 0;
            for (uint32_t pos = 0; pos < state.key_count; ++pos)
                if (state.keys[pos].shard != state.keys[0].shard) state.hop2[rest++] = pos;
            if (rest) {
                pop_wave(server, self, ring, task, rest, 1);
                return ScatterFinish::Waiting;
            }
        }
        TxnPhase placing = TxnPhase::Placing;
        if (!attempt.phase.compare_exchange_strong(placing, TxnPhase::Executing, std::memory_order_acq_rel) &&
            placing == TxnPhase::Wounded)
            return again();
        attempt.refusal.drop();  // the claims keep blind groups out now
    }
    // The first key that was there. If it has ended since then, the next one.
    const uint32_t there = blocking_not_its_turn(state.blocking_origin) ? 0 : state.key_count;
    for (uint32_t pos = 0; pos < there; ++pos) {
        if (!state.images[pos].present) continue;
        state.selected = state.hop2[0] = pos;
        pop_wave(server, self, ring, task, 1, 2);
        return ScatterFinish::Waiting;
    }
    state.final_reply = FinalReply::NullArray;
    return ScatterFinish::CommitQueued;
}

}  // namespace
}  // namespace tomo
