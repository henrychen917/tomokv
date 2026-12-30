#!/usr/bin/env python3
"""The parked EXEC fragment, without a timer. See docs/design/multi-key-commands.md.

The SC door and step-sleeper edges themselves are checked by v13_wakerule_model.py.
Here the question is whether their news actually reaches the right task. Merge equal
prefixes and exhaust the finite state space, including late work in the idle sweep.
"""
from functools import cache
from itertools import product
from pathlib import Path


def require(ok, why):
    if not ok:
        raise AssertionError(why)


def bindings():
    root = Path(__file__).resolve().parents[1] / 'src'
    loop = (root / 'core/ex_loop.h').read_text()
    multi = (root / 'cmd/multi.inc').read_text()
    key = (root / 'cmd/txn_key_queue.inc').read_text()
    group = (root / 'cmd/txn_group.inc').read_text()
    queue = (root / 'cmd/txn_retry_queue.h').read_text()

    def ordered(text, *parts):
        for part in parts:
            before, sep, text = text.partition(part)
            require(sep, 'missing or reordered: ' + part)

    ordered(loop, 'bool stand_in_line(', 'ExecPollWait::OlderUnit', '!multi_line_wait(task)',
            'atomic_may_have_blind_records()', 'multi_retries_.stand(', 'tell_wait(task, true)')
    ordered(multi, 'bool multi_line_wait(', 'place_blockers[state.slot(task.shard)].live()',
            '!state.decision.aborted.load(std::memory_order_acquire)',
            '!state.decision.epoch.load(std::memory_order_acquire)')
    ordered(loop, 'void service_line_events()', 'cancellations.load(std::memory_order_acquire)',
            'exchange(events.seen, now) != now', 'IdleStats::Watch', 'worker_of_shard(line->shard) != owner',
            'atomic_may_have_blind_records()', 'poll_again(*line)', 'else if (check)',
            'multi_exec_wait_ready(node->task, owner)', 'multi_retries_.promote(*node)')
    ordered(loop, '/* TOMO_TOOL_BIND sweep */ sweep()', 'service_multi_retries<IofusedPrivateQueue>(true)',
            'service_atomic_deferred<IofusedPrivateQueue>(true)', 'worker_of_shard(line->shard)',
            'store().atomic_may_have_blind_records() || xshard_close_decided(shard)')
    ordered(multi, 'void multi_ring_participants(', 'event == MultiWaveBell::Cancel',
            'cancellations.fetch_add(1, std::memory_order_release)', 'raise<Door::Owner>')
    # Each live abort that can precede a sibling's last placement needs the
    # count. A bell in a different branch must not satisfy the binding.
    def cancellation(text, start, end, flag):
        _, found, after = text.partition(start)
        body, stop, _ = after.partition(end)
        require(found and stop, 'no cancellation site: ' + start)
        ordered(body, flag + 'store(true, std::memory_order_release)',
                'multi_ring_participants(', 'MultiWaveBell::Cancel')

    cancellation(multi, 'TOMO_TOOL_BIND txn_wound', 'return true;',
                 'holder.aborted->')
    cancellation(multi, 'TOMO_TOOL_BIND multi_cancel_decision', 'return kAtomicCancelledEpoch;',
                 'decision.aborted.')
    cancellation(multi, 'else if (placing == TxnPhase::Wounded', 'Shard::WatchReservation claim',
                 'state.decision.aborted.')
    cancellation(multi, 'state.watch_failed.store(true,', 'else if (state.kind !=',
                 'state.decision.aborted.')
    # A clean WATCH can still abort the unit before the last placement if
    # the owner cannot add its reservation. This bypasses watch_failed.
    ordered(multi, 'bool multi_check_watches(', 'shard.watch_validate_and_reserve(',
            '&state.decision.aborted', '&state, !state.read_only)')
    cancellation(multi, 'if (!watch_append_reservation(owned, claim))',
                 'bool Shard::watch_key_ready_impl(', 'aborted->')
    cancellation(key, 'WorkError::Oom', 'void Shard::watch_promote_unit_waiter(',
                 'unit.aborted->')
    ordered(key, 'if (ready) {', 'watch_promote_unit_waiter(key.key, promoter)',
            'void Shard::watch_promote_unit_waiter(', 'txn_live_head(q)', 'unit_kind != 1',
            'place_blockers[slot].live()', 'promoter->promote(', 'lane->make_runnable(node)',
            'void Shard::watch_finish_unit(', 'watch_promote_unit_waiter(key.key, promoter)')
    ordered(group, 'void atomic_free_unit_intent(', 'watch_finish_unit(', 'watch_finish_unit(')
    ordered(queue, 'void make_runnable(', 'promote(node)', 'node.runnable = true')
    ordered(multi, 'atomic_return_room(', 'TxnPhase::Executing', 'atomic_reclaim_room(')
    ordered(multi, 'next->room.take(previous->room)', 'previous->room.take(next->room)')
    ordered(multi, 'void release_admission(', 'atomic_reclaim_room(', 'atomic_retire_group(')


# The actor to the left of each arrow owns all the indicated steps, in order.
# A local event after arm comes in a new pass (already awake). Routes are read
# behind handoff, which drains residue before a new owner is allowed to run.
owner = ('join', 'subscribe', 'look', 'tail', 'arm', 'sleep')
remote = ('wound', 'count', 'ring')
events = ('promote', 'blind', 'move')
group = ('decide', 'bell')


def orders(miss):
    @cache
    def visit(i, j, k, local, hidden, door):
        # hidden: a linked task. An unlinked task after join is runnable, being
        # forwarded or already being polled, all of which meet this obligation.
        if i and not hidden:
            return 1
        if i == len(owner) and j in (0, len(remote)) and k in (0, len(group)):
            # An arbitrarily quiet future. A queued bell runs the same event pass.
            news = (j and miss != 'count') or (k and miss != 'anchor')
            if (local or j or k) and not (door and news):
                raise Lost
        ways = 0
        if i < len(owner):
            step = owner[i]
            kept = hidden
            if step == 'join':
                kept = not (local or j or k)
            elif step == 'look' and j >= 2 and miss != 'count':
                kept = False
            elif step == 'tail':
                if k and miss != 'anchor':
                    kept = False
                for name in ('blind', 'move'):
                    if name in local and miss not in (name, 'tail'):
                        kept = False
            elif step == 'arm' and door:
                # The SC door recheck forces another pass, even if the ring
                # preceded arm_blocked. That pass takes the count and anchors.
                kept = not ((j and miss != 'count') or (k and miss != 'anchor'))
            ways += visit(i + 1, j, k, local, kept, door)
        if i <= owner.index('tail'):
            for name in events:
                if name not in local:
                    kept = hidden and (name != 'promote' or miss == name)
                    ways += visit(i, j, k, local | {name}, kept, door)
        if j < len(remote):
            rung = remote[j] == 'ring' and miss != 'ring'
            ways += visit(i, j + 1, k, local, hidden, door or rung)
        if k < len(group):
            # StepSleep subscribes and fences before the last look. A missed
            # subscription implies that decision is visible at the last look.
            rung = group[k] == 'bell' and i > owner.index('subscribe') and miss != 'bell'
            ways += visit(i, j, k + 1, local, hidden, door or rung)
        return ways

    try:
        ways = visit(0, 0, 0, frozenset(), False, False)
        return ways, visit.cache_info().currsize
    except Lost:
        return None


class Lost(Exception):
    pass


# Three units, two keys on one shard. A unit may be in both lines and
# have only one pin. Unit numbers give age, arrival is arbitrary. A group
# is looked at by its own deferred queue. Model cancellation both before
# and after placement. A younger executing holder may finish before an
# older arrival, and a younger placer may instead be cancelled.
NEW, READY, HELD, DONE = -4, -3, -2, -1


def chains(miss):
    states = 0
    for keys in product((1, 2, 3), repeat=3):
        for g in (-1, 0, 1, 2):
            def change(q, u, after, promote):
                a = list(q)
                a[u] = after
                if promote:
                    for key in (1, 2):
                        if not keys[u] & key:
                            continue
                        head = next((v for v in range(3) if keys[v] & key and
                                     (a[v] == READY or a[v] >= 0)), None)
                        if head is not None and head != g and a[head] >= 0 and a[a[head]] == DONE:
                            a[head] = READY
                return tuple(a)

            @cache
            def visit(q):
                if q == (DONE,) * 3:
                    return
                successors = set()
                for u, phase in enumerate(q):
                    if phase == DONE:
                        continue
                    options = []
                    if phase == HELD:
                        options.append(DONE)
                    elif phase in (NEW, READY) or (u == g and phase >= 0 and q[phase] == DONE):
                        older = [v for key in (1, 2) if keys[u] & key for v in range(u)
                                 if keys[v] & key and q[v] not in (NEW, DONE)]
                        if older:
                            options.extend(older)  # includes either key and out-of-order arrivals
                        elif not any(x == HELD and keys[v] & keys[u] for v, x in enumerate(q)):
                            options.append(HELD)
                    for after in options:
                        promote = after in (DONE, HELD) and not (miss == 'group' and u == g)
                        successors.add(change(q, u, after, promote))
                # A wound is optional: it cannot be relied on for progress.
                if not successors:
                    raise Lost
                for u, phase in enumerate(q):
                    if phase >= 0:
                        successors.add(change(q, u, DONE, miss != 'cancelled head'))
                for s in successors:
                    visit(s)

            try:
                visit((NEW,) * 3)
            except Lost:
                return None
            states += visit.cache_info().currsize
    return states


if __name__ == '__main__':
    bindings()
    counts = orders(None)
    require(counts, 'fragment lost with all wake events present')
    print('EXEC line:', counts, 'prefix orders, distinct states')
    for rule in (*events, 'count', 'ring', 'anchor', 'bell', 'tail'):
        require(not orders(rule), 'no witness without ' + rule)
    count = chains(None)
    require(count, 'broken claim chain')
    for rule in ('group', 'cancelled head'):
        require(not chains(rule), 'no chain witness without ' + rule)
    print('EXEC line:', count, 'claim states, all ten omissions strand a waiter')
