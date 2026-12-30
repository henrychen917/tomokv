"""Two delete groups on two owners, one ordinary writer and a retained
tombstone. Exhaust owner visits, decisions, withdrawal, wounds and cleanup.
The general arrival and blind-group schedules are in claimlive_claims and
v13_refusal_model. This model checks the added local reduction and pins.
"""
from functools import lru_cache
from itertools import product
from pathlib import Path

from source_tokens import normalized


def bindings():
    def ordered(file, *parts):
        body = normalized((Path(__file__).resolve().parents[1] / 'src' / file).read_text())
        for part in parts:
            word = normalized(part)
            assert word in body, (file, part)
            body = body.split(word, 1)[1]

    ordered('cmd/txn_key_table.h',
            'operator[](const TxnKeyName& key) { return open(key, false); }',
            'if (it->first.borrows_name()) it->first = key', 'return it->second',
            'if (pinned && !key.empty())', 'TxnKeyName::borrowed(key.slice(), key.hash())',
            'else s.row.first = key', 'free_ = s.next')
    ordered('cmd/txn_key_queue.inc',
            'bool Shard::watch_absent_now', 'watch_reservations_.find(TxnKeyName{})',
            'key.key.empty() || key.waiter.queue', 'store_.atomic_has_record(key.hash, name)',
            'store_.find_resident(key.hash, name)', 'q.head || !q.marks.empty()',
            '!r.unit_kind || r.entry_kind != 1 || r.unit_mode != static_cast<uint8_t>(TxnClaimMode::Read)',
            'bool Shard::watch_place_unit', 'key.mode == TxnClaimMode::Read && holder.unit_mode',
            'watch_reservations_.open(key.key, ready && packed)', 'unit.blocking = ready',
            'q.held.emplace_back(unit, &node)', 'node.queue = &q')
    ordered('cmd/txn_group.inc',
            'state.watch_refs.load(std::memory_order_acquire) != ScatterState::kGroupAttemptRef',
            'bool txn_first_visit', 'if (attempt) return false', 'state.atomic_apply && state.kind != Kind::Flush',
            'if (added)', 'state.watch_refs.fetch_add(1, std::memory_order_release)',
            'state.kind == Kind::Del || state.kind == Kind::Unlink', 'shard.watch_absent_now(claims)',
            'slot.absent = true', 'key.mode = TxnClaimMode::Read', 'shard.watch_place_unit(claims, claim, nullptr, !slot.packed.empty())',
            'TOMO_ASSERT(!slot.absent)', 'auto blind = txn_group_blind(state, shard, claims)',
            'TxnBlind::Crossing', 'TxnPhase::Wounded', 'txn_group_place(state, shard, claims)',
            'noted |= 4u', 'void atomic_free_unit_intent', 'watch_finish_unit',
            'if (embedded) intent.kind = 0', 'state.watch_refs.fetch_sub(1, std::memory_order_release)',
            'if (embedded) return')
    ordered('cmd/multi.inc', 'bool Shard::watch_finalize_queue', 'read_until_seen(',
            'reservation.handle->queue = nullptr', 'reservation.refs->fetch_sub(1, std::memory_order_release)',
            'bool Shard::watch_key_ready_impl', 'holder.group_attempt()->arrived[id()] & 4u')
    ordered('cmd/scatter_engine.inc', 'std::memset(state.status, 0, state.key_count)',
            'if (!txn_group_ready(state, shard, op))', 'slots.at(shard.id()).absent',
            'if (notify)', 'shard.store_find<true>', 'return ScatterTaskResult::Complete',
            'atomic_prepare_group(')
    ordered('store/flatstore_atomic.inc', 'int atomic_unit_pin', 'if (slot->intent.kind) return 0',
            'intent->refs = 0', '*insertion = intent', '*link = intent->next', 'atomic_free_unit_intent(')


def eligibility(drop):
    # A mark or incompatible predecessor could force the reader to wait.
    # Once it yields, the next owner turn may install a key before wakeup.
    for flags in product((0, 1), repeat=5):
        blocked = dict(zip(('whole', 'linked', 'waiter', 'mark', 'holder'), flags))
        fast = not any(v for k, v in blocked.items() if k != drop)
        if fast and any(flags):
            return 'could yield between observation and protection'
    return None


def histories(drop):
    # Each pair is (read mask, write mask, counted mask). The earlier
    # delete can wound the later one until it has both owners. A wound
    # returns all holds and resets the attempt with the same rank.
    empty = (0, 0, 0)
    done = (-1, 0, 0)
    active = set()
    faults = set()
    shared = False

    @lru_cache(None)
    def walk(value, retained, writer, groups):
        nonlocal shared
        state = value, retained, writer, groups
        assert state not in active, 'cycle'
        active.add(state)
        waiting = True

        def step(*args):
            nonlocal waiting
            waiting = False
            walk(*args)

        for bit in (1, 2):
            # Resolving an earlier tombstone may restore its predecessor.
            if retained & bit:
                for old in (0, bit):
                    step(value | old, retained ^ bit, writer, groups)
            held = [r | w for r, w, _ in groups if r != -1]
            if not writer and not retained & bit and (drop == 'guard' or not any(m & bit for m in held)):
                step(value | bit, retained, True, groups)
        for i, g in enumerate(groups):
            if g == done:
                continue
            r, w, counted = g
            other = groups[1 - i]
            rr, ww, _ = other if other != done else empty
            if r & rr:
                shared = True
            if r | w == 3:
                after = (done, other) if i == 0 else (other, done)
                step(value, retained, writer, after)  # abort
                if counted != value or retained:
                    faults.add('decision has uncertain or incorrect count')
                step(value & ~w, retained, writer, after)
                continue
            for bit in (1, 2):
                if (r | w) & bit or (retained & bit and drop != 'version'):
                    continue
                miss = (drop == 'resident' or not value & bit) and drop != 'share'
                if (ww | (0 if miss else rr)) & bit:
                    if i or rr | ww == 3:
                        continue
                    other = empty
                here = (r | bit, w, counted) if miss else (r, w | bit, counted | (value & bit))
                step(value, retained, writer, (here, other) if i == 0 else (other, here))
        if waiting and (groups != (done, done) or not writer or retained):
            faults.add('deadlock')
        active.remove(state)

    for seed in range(4):
        for pending in (0, 1, 2):
            if not seed & pending:
                walk(seed, pending, False, (empty, empty))
    if not shared:
        faults.add('no parallel misses')
    return walk.cache_info().currsize, faults


def pins(drop):
    # Each owner links, repeats placement, unlinks, clears, releases.
    # IO may recycle after both task completions at stage 2 and no pins.
    faults = set()

    @lru_cache(None)
    def advance(stages, refs):
        if min(stages) >= 2 and not refs and min(stages) < 5:
            faults.add('recycle while referenced')
        if min(stages) == 5 and refs:
            faults.add('leak')
        for i, stage in enumerate(stages):
            if stage == 5:
                continue
            take = stage == 0 and drop != 'pin' or stage == 1 and drop == 'once'
            put = stage == (3 if drop == 'clear' else 4)
            advance(tuple(n + (j == i) for j, n in enumerate(stages)), refs + take - put)

    advance((0, 0), 0)
    return advance.cache_info().currsize, faults


if __name__ == '__main__':
    bindings()
    assert not eligibility(None)
    for name in ('whole', 'linked', 'waiter', 'mark', 'holder'):
        assert eligibility(name), name
    for check, controls in ((histories, ('guard', 'version', 'resident', 'share')),
                            (pins, ('pin', 'once', 'clear'))):
        for drop in (None, *controls):
            states, errors = check(drop)
            assert bool(errors) == bool(drop), (drop, errors)
            print('PASS', check.__name__, drop or 'intact', states, sorted(errors))
