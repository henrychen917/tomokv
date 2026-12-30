#!/usr/bin/env python3
"""Every order of steps of the log's reply rule and of its waiting line, for small sizes.

  python3 -B tests/persist13_model.py            all models, and each rule taken out in turn
  python3 -B tests/persist13_model.py --show     also one shortest failing run for each rule taken out
  python3 -B tests/persist13_model.py --all      also the larger cases

The rules and why they hold: docs/design/persistence.md. The models explore every reachable state. A model that
met its state limit prints INCOMPLETE and fails: that would be no proof. Each removal must break its
model, otherwise the rule is not needed (or the model does not see it, which is as bad). The source
lines a model rests on are read from the sources at the end, so that both cannot drift apart
unnoticed.

REWRITE. A filing and its writer. Cancellation can race any step of exclusive creation,
writing the header, syncing it and handing it over. Only the owner of the new file can remove it.

REPLY RULE. Two owners, one writer, two connections. Shard 0 is written by one connection, read by the
other, and moves from owner 0 to owner 1 at any moment. A group writes both shards. The file fails at
any step. When a reply leaves, everything it shows is in the file as far as the policy promises.
And every reply leaves.

THE SWITCH. Who turns the log on or off holds back new groups as a save does, and waits for the open ones: a FLUSH, which
waits for older reads. Two workers with a read each. A read that was refused is tried again after the barrier, and one that has
run can stand behind a reply that waits for its end. A worker that sleeps has no other reason to wake. A group can also never end.

WAITING LINE. Two owners, one writer. Frames are refused when the channel's credit is used up, owners
sleep and are woken, the budget holds them, the file fails, a replacement throws the frames away.
Memory charged is the memory of the live frames after every step, and nobody sleeps for ever.

THE STAGING WINDOW. One shard, up to two writes and three groups that are made, staged, get their ticket and are
decided or aborted at any moment. The records of the shard go to the log in commit order, and none waits for a
group that was made after it had committed.

WHAT STANDS ON A GROUP. Three shards, single writes and groups that write, read or leave alone any of them, and abort at
any moment. A crash can come after every frame that has its place in the file. What counts there then stands on nothing
that does not count. And everything gets its place: no two groups wait for each other.

THE BOUND IN TIME. Two owners, one writer, single writes and groups over both owners that arrive in any
order. A record can become late at any moment. Then its owner takes no new command until the log has it, and
sleeps without a word in its channel. No group begins meanwhile, and for those that have begun it goes on.
Nobody sleeps for ever, and nobody sleeps on a part of a group.
"""
import argparse
from collections import deque
from pathlib import Path
import re
import sys

LIMIT = 6_000_000  # --all: more
ROOT = Path(__file__).resolve().parents[1]


def explore(initial, steps, wrong, final):
    """(states, None) or (states, (why, trace)). `steps` yields (name, next state)."""
    seen = {initial: None}
    queue = deque([initial])

    def trace(state):
        names = []
        while seen[state] is not None:
            state, name = seen[state]
            names.append(name)
        return names[::-1]

    while queue:
        state = queue.popleft()
        reason = wrong(state)
        if reason:
            return len(seen), (reason, trace(state))
        moved = False
        for name, after in steps(state):
            if after == state:
                continue
            moved = True
            if after not in seen:
                if len(seen) >= LIMIT:
                    return len(seen), ('INCOMPLETE: state limit', [])
                seen[after] = (state, name)
                queue.append(after)
        if not moved and not final(state):
            return len(seen), ('nobody can move, and somebody still waits', trace(state))
    return len(seen), None


# ------------------------------------------------------------------------------------------------
# The reply rule
# ------------------------------------------------------------------------------------------------
# W0 writes shard 0. W1 is a group that writes both shards: a fragment for each, and a marker. The
# writes belong to one connection, the reads (R2 of shard 0, R3 of shard 1) to the other, and all are in
# flight at once, so nothing orders them but the server.
#
# Default engine: a frame takes its place in the posted order when it is posted. Strict engine: a record
# takes its place (its slot) when it is staged, the marker before the decision can be seen, and a
# fragment has none, the marker's stands for it. In both, the frontier is the gap-free run of places
# that are written, and the writer writes a marker after the fragments of its group.

OPS = ('W0', 'W1', 'R2', 'R3')
SHARDS = {'W0': (0,), 'W1': (0, 1), 'R2': (0,), 'R3': (1,)}


def reply_model(policy, strict, without=()):
    """A reply only reads what the server does. It changes nothing that another reply could see. So each
    of the four is explored by itself, against every order of the server's steps."""
    states = 0
    for watched in range(len(OPS)):
        found = one_reply(policy, strict, watched, without)
        states += found[0]
        if found[1]:
            return states, found[1]
    return states, None


def one_reply(policy, strict, watched, without):
    need_durable = policy == 'always'
    # state: owner0, values, owners' (opened, published, cover, staged), places drawn, the place of the
    # marker, decided (1: candidates visible, 2: the decision can be seen), posted frames not written yet
    # (a queue per owner and one for the marker), written (place, record) pairs, durable, failed, shared
    # position, moved, ops
    initial = (0, ((), ()), ((0, 0, 0, ()), (0, 0, 0, ())), 0, 0, 0, ((), (), ()), frozenset(),
               frozenset(), False, 0, False, tuple(('new', (), (), 0) for _ in OPS))

    def frontier(written):
        places = {place for place, _ in written}
        at = 0
        while at + 1 in places:
            at += 1
        return at

    def replaced(row, index, value):
        return row[:index] + (value,) + row[index + 1:]

    def steps(state):
        (owner0, values, own, places, marker, decided, queues, written, durable, failed, shared, moved,
         ops) = state
        owner_of = (owner0, 1)

        def after(**change):
            names = ('owner0', 'values', 'own', 'places', 'marker', 'decided', 'queues', 'written',
                     'durable', 'failed', 'shared', 'moved', 'ops')
            return tuple(change.get(name, value) for name, value in zip(names, state))

        # A command runs on its owners. A write opens their receipts before its effect and stages records.
        for index, name in enumerate(OPS):
            if ops[index][0] != 'new' or (name[0] == 'R' and index != watched):
                continue
            done = lambda *phase: replaced(ops, index, phase if index == watched else ('left', (), (), 0))
            if name[0] == 'R':
                # Whose data it is, is asked when the reply is looked at, not when the read ran.
                yield name + ' reads', after(
                    ops=replaced(ops, index, ('ran', (), values[SHARDS[name][0]], 0)))
                continue
            rows, seen, drawn = own, values, places
            for shard in SHARDS[name]:
                tid = owner_of[shard]
                opened, published, cover, staged = rows[tid]
                if 'receipt first' not in without:
                    opened = max(opened, published + 1)
                place = 0
                if strict and name == 'W0':
                    drawn += 1
                    place = drawn
                rows = replaced(rows, tid, (opened, published, cover, staged + ((name, shard, place),)))
                seen = replaced(seen, shard, seen[shard] + (name,))
            yield name + ' runs', after(
                own=rows, values=seen, places=drawn, decided=1 if name == 'W1' else decided,
                ops=done('ran', tuple(sorted({owner_of[s] for s in SHARDS[name]})), (name,), 0))
        # The marker of the group has its place, and only then its decision can be seen.
        if decided == 1:
            early = 'marker first' not in without
            yield 'decided', after(decided=2, places=places + early, marker=places + 1 if early else 0,
                                   queues=replaced(queues, 2, ('m',)) if early else queues)
        elif decided == 2 and not marker:
            yield 'the marker comes late', after(places=places + 1, marker=places + 1,
                                                 queues=replaced(queues, 2, ('m',)))
        for tid in (0, 1):
            opened, published, cover, staged = own[tid]
            # Post. A fragment waits for its decision, and what is staged behind it waits too.
            if staged and not failed and (staged[0][0] != 'W1' or decided == 2):
                write, shard, place = staged[0]
                drawn = places
                if not strict:
                    drawn += 1
                    place = drawn
                position = marker if strict and write == 'W1' else place
                yield 'owner %d posts %s' % (tid, write), after(
                    places=drawn, own=replaced(own, tid, (opened, published, max(cover, position), staged[1:])),
                    queues=replaced(queues, tid, queues[tid] + ((write, shard, place),)))
            # The end of a pass: published when nothing is left.
            if opened != published and (not staged or 'publish when posted' in without):
                yield 'owner %d publishes' % tid, after(
                    own=replaced(own, tid, (opened, opened, cover, staged)))
        # Shard 0 moves once, with nothing staged for it.
        if not moved and not any(shard == 0 for _, shard, _ in own[0][3]):
            yield 'shard 0 moves', after(
                owner0=1, moved=True, shared=shared if 'position moves along' in without else places)
        if not failed:
            # The writer takes the channels in any order, each from its front.
            for tid in (0, 1):
                if queues[tid]:
                    write, shard, place = queues[tid][0]
                    yield 'writes %s of shard %d' % (write, shard), after(
                        queues=replaced(queues, tid, queues[tid][1:]),
                        written=written | {(place, (write, shard))})
            fragments = sum(1 for _, record in written if record[0] == 'W1')
            if queues[2] and (fragments == 2 or 'marker last' in without):
                yield 'writes the marker', after(queues=replaced(queues, 2, ()),
                                                 written=written | {(marker, ('W1', 'marker'))})
            if durable != written:
                yield 'syncs', after(durable=written)
            yield 'the file fails', after(failed=True)
        # Replies. A write waits for the owners that took part, a read for its shard's owner of now.
        for index, name in enumerate(OPS):
            phase, owners, shown, target = ops[index]
            if phase == 'ran':
                if name[0] == 'R':
                    owners = (owner_of[SHARDS[name][0]],)
                yield name + ' looks at its owners', after(
                    ops=replaced(ops, index, ('open', tuple((tid, own[tid][0]) for tid in owners), shown, 0)))
            elif phase == 'open':
                waiting = [] if 'wait for posting' in without else \
                    [(tid, opened) for tid, opened in owners if own[tid][1] < opened]
                if len(waiting) < len(owners):
                    for tid, opened in owners:
                        if (tid, opened) not in waiting:
                            target = max(target, own[tid][2])
                    yield name + ': owners have posted', after(ops=replaced(
                        ops, index, ('open', tuple(waiting), shown, target) if waiting else
                        ('log', (), shown, max(target, shared))))
                elif failed:
                    yield name + ' uncertain', after(ops=replaced(ops, index, ('uncertain', (), (), 0)))
            elif phase == 'log':
                file = durable if need_durable and 'sync under always' not in without else written
                if frontier(file) >= target:
                    yield name + ' leaves', after(ops=replaced(ops, index, ('left', (), shown, 0)))
                elif failed:  # a write says UNCERTAIN, a read promised nothing
                    yield name + ' uncertain', after(ops=replaced(ops, index, ('uncertain', (), (), 0)))

    def wrong(state):
        written, durable, ops = state[7], state[8], state[12]
        kept = {record for _, record in (durable if need_durable else written)}
        for index, name in enumerate(OPS):
            if ops[index][0] != 'left':
                continue
            for write in ops[index][2]:
                parts = [(write, shard) for shard in SHARDS[write]] + [('W1', 'marker')] * (write == 'W1')
                missing = [part[1] for part in parts if part not in kept]
                if missing:
                    return '%s left and shows %s, but the file lacks its part %s' % (name, write, missing)
        return None

    def final(state):
        return all(op[0] in ('left', 'uncertain') for name, op in zip(OPS, state[12])
                   if name[0] == 'W' or name == OPS[watched])

    return explore(initial, steps, wrong, final)


# ------------------------------------------------------------------------------------------------
# The waiting line
# ------------------------------------------------------------------------------------------------

def room_model(without=(), commands=3, credit=1, budget=2, rises=False):
    """Two owners with `commands` commands each, every one of which stages a frame of size 1. The channel
    takes `credit` frames of an owner. (`rises`: and at some time the writer raises that by one.) The writer
    takes, writes and frees. The device may fail once: the log closes, everybody throws its frames away, and
    the stream begins anew."""
    # owner: commands left, line, channel, word (it waits), asleep, held, phase
    # stream: frames in the writer's hand, charged, device: 'works' | 'closed' | 'again'; `raised`: None before
    # the credit rises, then the owners that have not been told
    owner = (commands, 0, 0, False, False, False, 'idle')
    initial = ((owner, owner), 0, 0, 'works', None if rises else ())

    def steps(state):
        owners, hand, used, device, raised = state
        now = credit + (rises and raised is not None)

        def emit(tid, row, hand=hand, used=used, device=device, raised=raised):
            return (tuple(row if t == tid else owners[t] for t in (0, 1)), hand, used, device, raised)

        for tid in (0, 1):
            left, line, channel, word, asleep, held, phase = owners[tid]
            me = 'owner %d ' % tid
            if asleep:
                continue
            if device == 'closed':
                # Nothing is taken any more. The owner's part of the replacement cut: throw away.
                if line or held or phase != 'idle':
                    freed = 0 if 'free what is thrown away' in without else line
                    yield me + 'throws its line away', emit(
                        tid, (left, 0, channel, word, False, False, 'idle'), used=used - freed)
                continue
            if phase == 'idle':
                if left and not held:
                    yield me + 'runs a command', emit(
                        tid, (left - 1, line + 1, channel, word, False, held, 'offer'), used=used + 1)
                elif line:
                    yield me + 'comes back', emit(tid, (left, line, channel, word, False, held, 'offer'))
                elif held:
                    yield me + 'goes on', emit(tid, (left, 0, channel, word, False, False, 'idle'))
            elif phase == 'offer' or phase[0] == 'again':
                again = phase != 'offer'
                seen = phase[1] if again and 'credit at the second look' in without else now
                if not line:
                    yield me + 'has posted all', emit(tid, (left, 0, channel, word, False, False, 'idle'))
                elif channel < seen:
                    yield me + 'posts', emit(tid, (left, line - 1, channel + 1, word and not again, False,
                                                   held, 'offer'))
                elif again:
                    yield me + 'is refused again', emit(tid, (left, line, channel, word, False, held, 'refused'))
                else:  # and then it looks for its word: two steps. One that stands is owed its wake already
                    yield me + 'is refused', emit(tid, (left, line, channel, word, False, held, ('word', seen)))
            elif phase[0] == 'word':
                yield me + 'looks for its word', emit(
                    tid, (left, line, channel, word, False, held, 'refused' if word else ('say', phase[1])))
            elif phase[0] == 'say':
                yield me + 'says it waits', emit(
                    tid, (left, line, channel, True, False, held, 'refused' if 'second look' in without
                          else ('again', phase[1])))
            elif phase == 'refused':
                # Room::hold: while the word stands and the budget is used up. The owner sleeps while the
                # word stands and it has nothing else to do.
                hold = word and used >= budget and 'hold' not in without
                sleep = word and (hold or not left)
                yield me + ('sleeps' if sleep else 'goes on'), emit(
                    tid, (left, line, channel, word, sleep, hold, 'idle'))
        for tid in (0, 1):
            left, line, channel, word, asleep, held, phase = owners[tid]
            if device == 'closed':
                if word or asleep:  # claim_waiter for everybody: no room will come
                    yield 'the closed log wakes %d' % tid, emit(
                        tid, (left, line, channel, False, False, held, phase))
                if channel:
                    yield 'the channel of %d is emptied' % tid, emit(
                        tid, (left, line, 0, word, asleep, held, phase), used=used - channel)
            elif channel and not hand:
                # Take, and then look for the word: two steps.
                yield 'the writer takes from %d' % tid, emit(
                    tid, (left, line, 0, word, asleep, held, phase), hand=(channel, tid))
            elif hand and hand[1] == tid:
                woken = word and 'wake' not in without
                yield 'the writer looks for the word of %d' % tid, emit(
                    tid, (left, line, channel, word and not woken, asleep and not woken, held, phase),
                    hand=(hand[0], None))
            if raised and tid in raised:  # tell_credit
                yield 'the writer tells %d of the credit' % tid, emit(
                    tid, (left, line, channel, False, asleep and not word, held, phase),
                    raised=tuple(t for t in raised if t != tid))
        if hand and device == 'closed':
            yield 'what the writer holds is dropped', (owners, 0, used - hand[0], device, raised)
        elif hand and hand[1] is None:
            yield 'written and freed', (owners, 0, used - hand[0], device, raised)
        if device != 'closed' and raised is None:
            yield 'the credit rises', (owners, hand, used, device, () if 'tell' in without else (0, 1))
        if device == 'works':
            yield 'the device fails', (owners, hand, used, 'closed', raised)
        if device == 'closed' and not hand and all(
                not (row[1] or row[2] or row[3] or row[4] or row[5]) and row[6] == 'idle' for row in owners):
            yield 'the stream begins anew', (owners, 0, used, 'again', raised)

    def wrong(state):
        owners, hand, used, device, raised = state
        now = credit + (rises and raised is not None)
        live = (hand[0] if hand else 0) + sum(row[1] + row[2] for row in owners)
        if used != live:
            return 'charged %d, alive %d' % (used, live)
        # Over the budget by no more than what every owner had under way when it met its limit: one
        # command, and what its channel takes.
        # (Nothing in memory is never too much, so a budget of zero is one of one frame.)
        if live > max(budget, 1) + 2 * (1 + now):
            return 'more memory than the budget and what was under way: %d' % live
        for tid in (0, 1):
            _, line, channel, _, asleep, _, _ = owners[tid]
            if asleep and line and channel < now and device != 'closed' and not (hand and hand[1] == tid) and not (
                    raised and tid in raised):
                return 'owner %d sleeps beside room, and nobody is about to wake it' % tid
        return None

    def final(state):
        owners, hand, _, device, _ = state
        return not hand and device != 'closed' and all(not (row[0] or row[1] or row[2]) for row in owners)

    return explore(initial, steps, wrong, final)


# ------------------------------------------------------------------------------------------------
# The bound in time
# ------------------------------------------------------------------------------------------------

def late_model(writes, groups, synced, without=()):
    """`writes`: how many single writes each owner gets, `groups`: how many groups with a part on both. They
    arrive in any order. `synced`: a record is owed its sync, otherwise its write. Every frame finds room here:
    refusals are the model above. A place counts an owner's own frames, the position counts all posted
    frames and markers without a gap. With groups, the writer's step and its look at the gate are one: what
    can come between the two is tried without them."""
    every = range(1, groups + 1)
    # owner: single writes to come, inbox, staged behind an undecided group, frames posted, of them late, word at
    #        the gate, held (then: the groups that were admitted before), state. States: 'run'; 'check' whether it
    #        is late; 'say' so at the gate; 'look' again, 'rung' (the bell came between the two: it stays in the
    #        ring); 'held'; 'asleep'
    # group: 0 to come, 'w' waits for what the log had to do before it, 'g' that is done, 1 admitted, 2 open (its
    #        parts are in the inboxes); and the owners whose part has run
    free = (0, (), (), 0, 0, False, None, 'run')
    initial = (tuple((n,) + free[1:] for n in writes), ((0, ()),) * groups, (), (), frozenset(), ((0, 0), 0), ((0, 0), 0),
               False, True)

    def undecided(status):
        return {g for g in every if status[g - 1][0] in (1, 2) and len(status[g - 1][1]) < 2}

    def steps(state):
        owners, status, posted, fragments, markers, written, device, tell, open_ = state
        places, _ = written
        where = dict(fragments)
        flying = {g for g in undecided(status) if status[g - 1][0] == 2}

        def position(places=places, markers=markers):
            seen, n = [0, 0], 0
            for item in posted:
                if isinstance(item, tuple):
                    if item not in markers:
                        break
                else:
                    seen[item] += 1
                    if seen[item] > places[item]:
                        break
                n += 1
            return n

        def to(tid=None, row=None, **changes):
            now = dict(owners=owners, status=status, posted=posted, fragments=fragments, markers=markers, written=written,
                       device=device, tell=tell, open_=open_)
            now.update(changes)
            if tid is not None:
                now['owners'] = tuple(row if t == tid else owners[t] for t in (0, 1))
            return tuple(now.values())

        def late(tid):
            if not open_:
                return False
            done = device if synced else written
            if 'places' not in without:
                return done[0][tid] < owners[tid][4]
            seen = 0  # the position of its last late frame
            for at, item in enumerate(posted, 1):
                if item == tid:
                    seen += 1
                    if seen == owners[tid][4]:
                        return done[1] < at
            return False

        def ring(row):
            return row[:7] + ({'asleep': 'check', 'held': 'check', 'look': 'rung'}.get(row[7], row[7]),)

        for tid in (0, 1):
            coming, inbox, staged, frames, old, gate, held, now = owners[tid]
            me = 'owner %d ' % tid
            row = lambda **c: tuple(dict(dict(coming=coming, inbox=inbox, staged=staged, frames=frames, old=old, gate=gate,
                                              held=held, now=now), **c).values())
            if coming:
                yield 'a client writes to %d' % tid, to(tid, row(coming=coming - 1, inbox=inbox + ('w',)))
            # A window goes to the writer when all its groups are decided, held or not.
            if staged and all(item == 'w' or len(status[item - 1][1]) == 2 for item in staged):
                found = dict(where)
                found.update({(item, tid): frames + i for i, item in enumerate(staged) if item != 'w'})
                yield me + 'posts what stood behind a decision', to(
                    tid, row(staged=(), frames=frames + len(staged), now='check' if now == 'run' else now),
                    posted=posted + (tid,) * len(staged), fragments=tuple(sorted(found.items())))
            # Free, or held and with a part of a group in its inbox: it takes the next command.
            going = held is not None and now == 'held' and 'go on' not in without and any(item in flying for item in inbox)
            if inbox and (now == 'run' or going):
                if inbox[0] == 'w':
                    if going and not held & undecided(status):
                        yield me + 'HELD, AND TAKES A NEW COMMAND', to(tid, row(now='wrong'))
                    elif staged:
                        yield me + 'writes behind an undecided group', to(
                            tid, row(inbox=inbox[1:], staged=staged + ('w',), now='check'))
                    else:
                        yield me + 'writes and posts', to(tid, row(inbox=inbox[1:], frames=frames + 1, now='check'),
                                                          posted=posted + (tid,))
                else:
                    group, ran = inbox[0], status[inbox[0] - 1][1] + (tid,)
                    yield me + 'runs its part of group %d%s' % (group, ', which decides it' if len(ran) == 2 else ''), to(
                        tid, row(inbox=inbox[1:], staged=staged + (group,), now='check'),
                        status=status[:group - 1] + ((2, tuple(sorted(ran))),) + status[group:],
                        posted=posted + (((group, 'marker'),) if len(ran) == 2 else ()))
            if now == 'held' and not (going and inbox):
                yield me + 'sleeps', to(tid, row(now='asleep'))
            if now == 'check':
                if late(tid):
                    yield me + 'is late', to(tid, row(now='say'))
                else:
                    yield me + 'goes on', to(tid, row(held=None, now='run'))
            elif now == 'say':
                yield me + 'says so at the gate', to(tid, row(
                    gate=True, held=held if held is not None else frozenset(undecided(status)),
                    now='held' if 'second look' in without else 'look'))
            elif now in ('look', 'rung'):
                yield me + ('stays late' if late(tid) else 'sees that the log has it'), to(
                    tid, row(now='check' if not late(tid) or now == 'rung' else 'held'))
            if open_ and old < frames:
                yield 'time passes: the records of %d are late' % tid, to(tid, row(old=frames))
        barred = any(row[6] is not None for row in owners)
        for g in every:
            if status[g - 1][0] in (0, 'w', 'g'):
                # Nobody is held; or what the log had to do before it is done, or fits into its time again. That can be at
                # any moment here, also while an owner has not looked yet.
                granted = lambda r: r[:6] + (r[6] | {g},) + r[7:] if r[6] is not None and 'barrier' not in without else r
                yield 'group %d is admitted' % g, to(status=status[:g - 1] + ((1, ()),) + status[g:], owners=tuple(map(granted, owners)))
            if status[g - 1][0] == 0 and barred:
                yield 'group %d meets a held owner' % g, to(status=status[:g - 1] + (('w', ()),) + status[g:])
            if status[g - 1][0] == 1:  # its parts go out, and ring who sleeps
                yield 'group %d opens' % g, to(status=status[:g - 1] + ((2, ()),) + status[g:], owners=tuple(
                    ring(r[:1] + (r[1] + (g,),) + r[2:]) for r in owners))
        def step(now=True, **changes):
            # The step of the log, and then the look at the gate: whom it wakes, and which groups it lets in. (Here
            # they wait until all is done that is posted. The code asks for what was staged when they came.)
            if not now:
                return to(tell=tell, **changes)
            if not groups and not tell:
                return to(tell=True, **changes)
            done = changes.get('device' if synced else 'written', device if synced else written)
            done = not open_ or all(done[0][t] == owners[t][3] for t in (0, 1))
            return to(tell=False, **changes, status=tuple(('g', ()) if r[0] == 'w' and done else r for r in status),
                      owners=owners if 'gate' in without else tuple(ring(r[:5] + (False,) + r[6:]) if r[5] else r for r in owners))
        if not open_:
            if tell:
                yield 'the closed log wakes who waits at the gate', step()
            return
        for tid in (0, 1):
            if places[tid] < owners[tid][3]:
                after = tuple(n + (t == tid) for t, n in enumerate(places))
                yield 'a frame of %d is in the file' % tid, step(not synced, written=(after, position(places=after)))
        for g in every:
            if (g, 'marker') in posted and (g, 'marker') not in markers and all(
                    where.get((g, t), 9) < places[t] for t in (0, 1)):
                after = markers | {(g, 'marker')}
                yield 'the marker of group %d is in the file' % g, step(
                    not synced, markers=after, written=(places, position(markers=after)))
        # (How a sync takes only what was there when it began: prove_sync and its unit.)
        if synced and (written[1] > device[1] or written[0] != device[0] and 'sync behind a gap' not in without):
            yield 'a sync has ended', step(device=written)
        if tell:
            yield 'the writer looks who waits at the gate', step()
        if 'closing' in without:
            yield 'the log closes', to(open_=False, tell=True)

    def wrong(state):
        for tid, row in enumerate(state[0]):
            if row[7] == 'wrong':
                return 'a held owner takes a command for which no group waits'
            if row[7] == 'asleep' and not {'places', 'sync behind a gap'} & set(without) and any(g in undecided(state[1]) for g in row[1]):
                return 'an owner sleeps on its part of a group, and all that others write behind it piles up'
        return None

    def final(state):
        owners, status, _, _, _, written, device, _, open_ = state
        return all(not r[0] and not r[1] and (not open_ or not r[2] and (device if synced else written)[0][t] == r[3])
                   for t, r in enumerate(owners)) and all(len(ran) == 2 for _, ran in status)

    return explore(initial, steps, wrong, final)


# ------------------------------------------------------------------------------------------------
# What leaves the staging window, and when
# ------------------------------------------------------------------------------------------------
# One shard. Its records go to the writer in commit order: by ticket, and what has the same one as it was staged. A
# group is made, staged here, draws its ticket, and is decided when that can be seen. What is logged meanwhile stands
# in the window behind it. Writes: 'v' draws a ticket of its own, 'u' takes the newest one that was drawn. Groups: 'm'
# has the rank of its ticket, 'b' brackets a plain mutation and has the rank of that. A release takes whatever comes
# before all that is undecided, and no record may be left that waits only for groups made after it had committed.

def window_model(writes, groups, without=()):
    NEW, MADE, STAGED, DRAWN, DECIDED, ABORTED = range(6)
    initial = (0, 0, (None,) * len(writes), ((NEW, 0, 0, 0, 0),) * len(groups), (), (), False)

    def release(state):
        newest, count, plain, group, window, out, bad = state
        undecided = lambda g: group[g][0] in (STAGED, DRAWN)
        window = tuple(x for x in window if x[0] == 'w' or group[x[1]][0] != ABORTED)

        def place(x):
            if x[0] == 'w':
                return plain[x[1]][0], 0
            status, floor, ticket, own, _ = group[x[1]]
            if own and 'rank of the mutation' not in without:
                return own, 0
            if not undecided(x[1]):
                return ticket, 0
            return (newest if 'floor' in without else floor), 1

        order = sorted(window, key=place)  # stable
        ready = []
        for x in order:
            if x[0] == 'g' and undecided(x[1]):
                break
            ready.append(x)
        if 'only what came before' in without and any(x[0] == 'g' and undecided(x[1]) for x in window):
            ready = []
        rest = tuple(x for x in window if x not in ready)
        for x in rest:
            if x[0] == 'g' and undecided(x[1]):
                continue
            rank = place(x)[0]
            bad |= not any(y[0] == 'g' and undecided(y[1]) and group[y[1]][1] <= rank - (group[y[1]][3] == 0) for y in rest)
        return newest, count, plain, group, rest, out + tuple(ready), bad

    def steps(state):
        newest, count, plain, group, window, out, bad = state
        for i, kind in enumerate(writes):
            if plain[i] is None:
                rank = newest + (kind == 'v')
                after = plain[:i] + ((rank, count),) + plain[i + 1:]
                item = (('w', i),)
                yield 'write %d commits at %d' % (i, rank), (
                    rank, count + 1, after, group, window + item if window else window, out if window else out + item, bad)
        for g, kind in enumerate(groups):
            status, floor, ticket, own, seq = group[g]
            put = lambda *new: group[:g] + (new,) + group[g + 1:]
            if status == NEW:
                yield 'group %d is made at %d' % (g, newest), (newest, count, plain, put(MADE, newest, 0, 0, 0), window, out, bad)
            elif status == MADE:
                rank = newest + 1 if kind == 'b' else 0
                yield 'group %d is staged' % g, (max(newest, rank), count + 1, plain, put(STAGED, floor, 0, rank, count),
                                                 window + (('g', g),), out, bad)
                yield 'group %d aborts elsewhere' % g, (newest, count, plain, put(ABORTED, floor, 0, 0, 0), window, out, bad)
            elif status == STAGED:
                yield 'group %d draws %d' % (g, newest + 1), (newest + 1, count, plain, put(DRAWN, floor, newest + 1, own, seq), window, out, bad)
                yield 'group %d aborts' % g, (newest, count, plain, put(ABORTED, floor, 0, own, seq), window, out, bad)
            elif status == DRAWN:
                yield 'group %d is decided' % g, (newest, count, plain, put(DECIDED, floor, ticket, own, seq), window, out, bad)
        if window:
            yield 'the owner releases', release(state)

    def wrong(state):
        newest, count, plain, group, window, out, bad = state
        if bad:
            return 'a record waits for a group that was made after it had committed'
        keys = [plain[x[1]] if x[0] == 'w' else (group[x[1]][3] or group[x[1]][2], group[x[1]][4]) for x in out]
        if keys != sorted(keys):
            return 'the log has the records of a shard out of their commit order'
        return None

    def final(state):
        return not state[4] and None not in state[2]

    return explore(initial, steps, wrong, final)


# ------------------------------------------------------------------------------------------------
# What stands on a group is not in the file without it
# ------------------------------------------------------------------------------------------------
# Three shards with an owner each, one writer. A single write ('w', shard) is a picture of its key, so it stands on all
# that was visible there. A group is (shards it writes, shards it only reads, shards where it changes nothing). Its
# parts run in any order; it is near its decision, it is decided (ticket and visibility are one step for others), the
# log hears of it. Or it aborts, before or after it was near. Owners release what the staging window lets go. The
# writer gives places in the file: the next frame of a shard, or a marker that it has looked at. A crash can come after
# every one: what counts in the file then stands on nothing that does not.
#
# A marker that cannot go is looked at again only when somebody says so: its last fragment, the marker of the group it
# waits for, or who aborts that one after a look at `awaited`.

def ground_model(writes, groups, without=()):
    NEW, NEAR, DECIDED, LOGGED, ABORTED = range(5)
    on = lambda rule: rule not in without
    S = range(3)
    # group: (status, ticket, parts done, floor, own ranks by shard, what it has seen, what it notes)
    initial = (0, (None,) * len(writes), ((NEW, 0, frozenset(), 0, (0, 0, 0), frozenset(), frozenset()),) * len(groups),
               ((),) * 3, ((),) * 3, (0, 0, 0), frozenset(), frozenset(),
               # markers to look at, waiting ones with whom they wait for, awaited, who aborted and has not looked yet
               frozenset(), (None,) * len(groups), frozenset(), frozenset(), False)

    def steps(state):
        newest, single, group, window, stream, placed, frags, counts, look, waits, awaited, telling, bad = state
        writes_on = lambda s: {('w', i) for i, x in enumerate(single) if x is not None and writes[i] == s} | \
                              {('g', g) for g, x in enumerate(group) if x[0] in (DECIDED, LOGGED) and s in groups[g][0]}

        def make(**new):
            now = dict(newest=newest, single=single, group=group, window=window, stream=stream, placed=placed, frags=frags,
                       counts=counts, look=look, waits=waits, awaited=awaited, telling=telling, bad=bad)
            now.update(new)
            return tuple(now[k] for k in ('newest', 'single', 'group', 'window', 'stream', 'placed', 'frags', 'counts', 'look',
                                          'waits', 'awaited', 'telling', 'bad'))
        put = lambda seq, i, x: seq[:i] + (x,) + seq[i + 1:]
        settled = lambda g: ('g', g) in counts

        def noted_here(s):
            """AofProducer::groups_here: the last one that has left the window, and those in it that can be visible."""
            left = [x[1] for x in stream[s] if x[0] == 'g']
            found = {left[-1]} if left and not settled(left[-1]) and on('newest') else set()
            return found | {x[1] for x in window[s] if x[0] == 'g' and group[x[1]][0] in (NEAR, DECIDED, LOGGED)}

        for i, s in enumerate(writes):
            if single[i] is None:
                seen = frozenset(writes_on(s))
                item = (('w', i),)
                direct = not window[s]
                yield 'write %d on shard %d' % (i, s), make(newest=newest + 1, single=put(single, i, (newest + 1, seen)),
                    window=window if direct else put(window, s, window[s] + item),
                    stream=put(stream, s, stream[s] + item) if direct else stream)
        for g, (write, read, idle) in enumerate(groups):
            status, ticket, done, floor, own, seen, notes = group[g]
            to = lambda **new: put(group, g, tuple({**dict(zip(('status', 'ticket', 'done', 'floor', 'own', 'seen', 'notes'),
                                                           group[g])), **new}.values()))
            if status == NEW:
                first = floor if done else newest
                for s in write + idle + read:
                    if s in done:
                        continue
                    if s in read:
                        yield 'group %d reads shard %d' % (g, s), make(group=to(
                            done=done | {s}, floor=first, seen=seen | writes_on(s), notes=notes | noted_here(s)))
                    else:
                        yield 'group %d has its part on shard %d' % (g, s), make(
                            group=to(done=done | {s}, floor=first, own=put(own, s, newest if s in idle else 0)),
                            window=put(window, s, window[s] + (('g', g),)))
                if len(done) == len(write + read + idle):
                    yield 'group %d is near its decision' % g, make(group=to(status=NEAR))
                yield 'group %d aborts' % g, make(group=to(status=ABORTED))
            elif status == NEAR:
                # It stands on whatever has a smaller ticket in the shards that it writes.
                below = set().union(*(writes_on(s) for s in write)) if write else set()
                yield 'group %d is decided at %d' % (g, newest + 1), make(newest=newest + 1, group=to(
                    status=DECIDED, ticket=newest + 1, seen=seen | below))
                yield 'group %d has lost its decision' % g, make(group=to(status=ABORTED), telling=telling | {g})
            elif status == DECIDED:
                yield 'the log hears of group %d' % g, make(group=to(status=LOGGED), look=look | {g})
        for g in telling:
            nudge = g in awaited and on('nudge')
            yield 'who aborted group %d looks whether somebody waits' % g, make(
                telling=telling - {g}, look=look | {x for x, w in enumerate(waits) if w is not None} if nudge else look,
                waits=(None,) * len(groups) if nudge else waits)
        for s in S:
            if not window[s]:
                continue
            live = [x for x in window[s] if x[0] == 'w' or group[x[1]][0] != ABORTED]
            undecided = lambda x: x[0] == 'g' and group[x[1]][0] != LOGGED

            def rank(x):
                if x[0] == 'w':
                    return single[x[1]][0], 0
                own = group[x[1]][4][s]
                return (own, 0) if s in groups[x[1]][2] else (group[x[1]][3], 1) if undecided(x) else (group[x[1]][1], 0)
            order, ready = sorted(live, key=rank), []
            for x in order:
                if undecided(x):
                    break
                ready.append(x)
            yield 'the owner of shard %d releases' % s, make(stream=put(stream, s, stream[s] + tuple(ready)),
                                                            window=put(window, s, tuple(x for x in live if x not in ready)))

        def bring_back(look, waits, which):
            return look | {g for g in which if waits[g] is not None}, tuple(None if g in which else w for g, w in enumerate(waits))

        def counts_now(x, counts):
            """x counts in the file from here on. What it stands on has to."""
            seen = single[x[1]][1] if x[0] == 'w' else group[x[1]][5]
            return counts | {x}, bad or not all(y in counts for y in seen)

        for s in S:
            if placed[s] == len(stream[s]):
                continue
            x = stream[s][placed[s]]
            before = [y[1] for y in stream[s][:placed[s]] if y[0] == 'g' and (s not in groups[y[1]][2] or not on('changes nothing'))]
            if on('lane') and before and not settled(before[-1]):
                continue
            now = dict(placed=put(placed, s, placed[s] + 1))
            if x[0] == 'w':
                now['counts'], now['bad'] = counts_now(x, counts)
            else:
                now['frags'] = frags | {(x[1], s)}
                now['look'], now['waits'] = bring_back(look, waits, {x[1]})
            yield 'the next frame of shard %d (%s %d) has its place' % ((s,) + x), make(**now)

        def first(other, g):
            """AofManager::comes_first"""
            status, ticket = group[other][:2]
            if settled(other) or status == ABORTED:
                return True
            if status == LOGGED:
                return ticket > group[g][1] and on('ticket order')
            return not on('ticket order') and status == NEW or status == NEW or not on('deciding')

        for g in look:
            write, read, idle = groups[g]
            missing = any((g, s) not in frags for s in write + idle)
            blocking = sorted(a for a in group[g][6] if not first(a, g)) if on('after') else []
            mine = {x for x, w in enumerate(waits) if w == ('group', g)}
            if not missing and not blocking:
                now = dict(look=look - {g})
                now['counts'], now['bad'] = counts_now(('g', g), counts)
                now['look'], now['waits'] = bring_back(now['look'], waits, mine)
                yield 'the marker of group %d has its place' % g, make(**now)
                continue
            asked = {x for x in mine if on('ask')}
            back, still = bring_back(look - {g}, waits, asked)
            wait = ('group', blocking[0]) if blocking else ('fragment', g)
            yield 'the marker of group %d waits' % g, make(
                look=back, waits=put(still, g, wait), awaited=awaited | {blocking[0]} if blocking else awaited)
        # The second look, after `awaited` was said: it can have aborted before that.
        for g, w in enumerate(waits):
            if w is not None and w[0] == 'group' and group[w[1]][0] == ABORTED and w[1] in telling:
                back, still = bring_back(look, waits, {g})
                yield 'the marker of group %d looks again' % g, make(look=back, waits=still)

    def wrong(state):
        return 'something in the file stands on a group that does not count there' if state[-1] else None

    def final(state):
        single, group, window, counts = state[1], state[2], state[3], state[7]
        return None not in single and not any(window) and len([x for x in counts if x[0] == 'w']) == len(writes) and \
            all(x[0] == ABORTED or ('g', g) in counts for g, x in enumerate(group))

    return explore(initial, steps, wrong, final)


# ------------------------------------------------------------------------------------------------
# The memory orders under both handshakes, in the C++ and the x86 model
# ------------------------------------------------------------------------------------------------

def litmus():
    """(name, the bad outcome with the orders of the code, and without them), each in both models."""
    sys.path.insert(0, str(ROOT / 'tests'))
    from v13_litmus import ACQ, REL, RLX, fence, load, reachable, store

    def handshake(fenced):
        def owner():      # Channel::offer: refused, says it waits, full fence, looks again
            yield store('word', 1, RLX)
            if fenced:
                yield fence()
            return (yield load('returned', ACQ))

        def writer():     # Channel::recv returns the credit; claim_waiter: full fence, finds the word
            yield store('returned', 1, REL)
            if fenced:
                yield fence()
            return (yield load('word', RLX))
        return {'owner': owner, 'writer': writer}

    def position(order):
        def poster():     # post_chunk stores the position, the end of the pass publishes
            yield store('cover', 1, RLX)
            yield store('published', 1, order)

        def reader():     # settle: published first, then the position
            published = yield load('published', ACQ)
            return published, (yield load('cover', RLX))
        return {'poster': poster, 'reader': reader}

    def saw(observations, name):
        return dict(observations).get(name)

    def gate(fenced):
        def owner():      # room_wait: says it waits at the gate, full fence, looks at the place again
            yield store('gate', 1, RLX)
            if fenced:
                yield fence()
            return (yield load('place', ACQ))

        def writer():     # prove_sync or the credit of a write; wake_gate_waiters: full fence, takes the words
            yield store('place', 1, REL)
            if fenced:
                yield fence()
            return (yield load('gate', RLX))
        return {'owner': owner, 'writer': writer}

    lost = lambda seen, memory: saw(seen, 'owner') == 0 and saw(seen, 'writer') == 0
    stale = lambda seen, memory: saw(seen, 'reader') == (1, 0)
    room, order, late = {'word': 0, 'returned': 0}, {'cover': 0, 'published': 0}, {'gate': 0, 'place': 0}
    return [('late, and nobody is woken', reachable(gate(True), late, lost), reachable(gate(False), late, lost)),
            ('refused, and nobody is woken', reachable(handshake(True), room, lost),
             reachable(handshake(False), room, lost)),
            ('published is seen, the position is not', reachable(position(REL), order, stale),
             reachable(position(RLX), order, stale))]


# The new increment before the cut. There are two references to the filing: the Create job
# and the writer. After publishing the answer the job can drop its reference before or after
# the writer does. A cancellation can come even before the job runs.
def increment_model(without=''):
    # Job step, writer step, name on disk, descriptor in the filing, error, existing file.
    initial = ('start', 'poll', '', False, False, False)

    def steps(state):
        job, writer, name, fd, failed, existed = state
        if job == 'start':
            yield 'name occupied', ('answer', writer, 'old', False, True, True)
            yield 'create', ('write', writer, 'empty', True, False, False)
        if job in ('write', 'sync'):
            yield job + ' fails', ('answer', writer, name, fd, True, existed)
            if job == 'write':
                yield 'write', ('sync', writer, name if without == 'header' else 'header', fd, False, existed)
            else:
                saved = 'synced' if name == 'header' and without != 'sync' else name
                yield 'sync', ('answer', writer, saved, fd, False, existed)
        if job == 'answer':
            yield 'publish', ('done', writer, name, fd, failed, existed)
        if job == 'done':
            yield 'job releases', ('gone', writer, name, fd, failed, existed)
        if writer == 'poll':
            yield 'cancel', (job, 'drop', name, fd, failed, existed)
            if job in ('done', 'gone') or without == 'wait':
                if failed and without != 'error':
                    yield 'refuse', (job, 'drop', name, fd, failed, existed)
                else:
                    yield 'take', (job, 'ready', name, fd and without == 'transfer', failed, existed)
        if writer == 'ready':
            yield 'cancel after handover', (job, 'drop', '', fd, failed, existed)
            yield 'cut', (job, 'cut', name, fd, failed, existed)
        if job == 'gone' and writer != 'poll':
            remove = (fd and without != 'cleanup') or without == 'exclusive'
            yield 'last reference', ('end', writer, '' if remove else name, False, failed, existed)

    def wrong(state):
        job, writer, name, fd, failed, existed = state
        if writer in ('ready', 'cut') and (name != 'synced' or failed or job not in ('done', 'gone', 'end')):
            return 'writer took an unfinished or missing increment'
        if existed and name != 'old':
            return 'unlinked a pre-existing file'
        if job == 'end' and writer == 'drop' and name and not existed:
            return 'unpublished file left behind'

    return explore(initial, steps, wrong, lambda s: s[0] == 'end' and s[1] in ('drop', 'cut'))


# The cancelled job can still be in open() when the next enable starts. The
# first candidate is their common name. The second is already taken.
def enable_model(without=''):
    initial = ('opening', 0, ('', 'existing', ''))
    def steps(state):
        job, attempt, names = state
        if job == 'opening':
            if names[0]:
                yield 'cancelled open loses', ('done', attempt, names)
            else:
                yield 'cancelled open wins', ('owns', attempt, ('cancelled',) + names[1:])
        if job == 'owns':
            yield 'job releases', ('done', attempt, ('',) + names[1:])
        if attempt >= 0:
            if names[attempt] and without != 'exclusive':
                if without == 'retry':
                    yield 'enable gives up', (job, -2, names)
                else:
                    yield 'enable tries next name', (job, attempt + 1, names)
            else:
                yield 'enable creates', (job, -1, names[:attempt] + ('live',) + names[attempt + 1:])
    def wrong(state):
        job, attempt, names = state
        if names[1] != 'existing' or (job == 'owns' and names[0] != 'cancelled'):
            return 'took an occupied name'
        if attempt == -2:
            return 'refused a live enable with a free name available'
        if attempt == -1 and 'live' not in names:
            return 'lost the live increment'
    return explore(initial, steps, wrong, lambda s: s[0] == 'done' and s[1] == -1)


# An owner with three shards. A pass can see any extension of each ready prefix,
# and room for one or two offers before the next refusal. The two groups can
# become ready on different passes. A plain frame (ticket 0) can be on either side.
def posting_model(without=''):
    items = ((1, 2, 0), (1, 2), (0, 1, 2))
    ids = range(len(items))
    empty = (0,) * len(items)
    initial = (empty, empty, ((),) * len(items), 0, '')
    def put(seq, i, x):
        return seq[:i] + (x,) + seq[i + 1:]
    def steps(state):
        arrived, posted, ages, credit, _ = state
        if not credit:
            for i in ids:
                if arrived[i] < len(items[i]):
                    yield 'arrive on %d' % i, (put(arrived, i, arrived[i] + 1), posted, ages, credit, '')
            if arrived == posted:
                return
            # Only the order of the ages matters. The new frames share the last one.
            old = sorted({a for line in ages for a in line})
            lines = tuple(tuple(old.index(a) for a in ages[i]) +
                          (len(old),) * (arrived[i] - posted[i] - len(ages[i])) for i in ids)
            for room in (1, 2):
                yield 'room for %d' % room, (arrived, posted, lines, room, '')
            return
        heads = [(ages[i][0], items[i][posted[i]]) for i in ids if ages[i]]
        eligible = [(i, j, age, items[i][posted[i] + j]) for i in ids for j, age in enumerate(ages[i])
                    if j == 0 or without == 'head']
        def priority(entry):
            return 0 if without == 'age' else entry[2], 0 if without == 'ticket' else entry[3]
        best = min(map(priority, eligible))
        for entry in eligible:
            if priority(entry) != best: continue
            i, j, age, ticket = entry
            after = put(posted, i, posted[i] + 1)
            rest = put(ages, i, ages[i][1:])
            bad = ''
            if j: bad = 'overtook its shard'
            elif any(a < age for a, _ in heads): bad = 'passed an older frame'
            elif any(a == age and 0 < t < ticket for a, t in heads): bad = 'passed a smaller ready ticket'
            yield 'offer %d from shard %d' % (ticket, i), (arrived, after, rest, credit - 1 if after != arrived else 0, bad)
    return explore(initial, steps, lambda s: s[-1], lambda s: s[1] == tuple(map(len, items)))


# Who raises the barrier waits for a FLUSH, the FLUSH for the cuts of older reads. `behind`: replies that wait for the end
# of the barrier (the first rewrite of the log). `hangs`: the open group never ends. A worker can also sleep over its read
# for something else, room in a lane or an older command. Nobody promises that this comes before the end of the barrier:
# it can stand behind a unit that is to be tried again.
def barrier_model(without=(), behind=False, hangs=False):
    old, new = 1, 2  # the cut of a read, against the ticket of the FLUSH
    put = lambda seq, i, x: seq[:i] + (x,) + seq[i + 1:]
    # The switch, the FLUSH, per worker its read, the cut that it holds, whether it has been refused before, whether it waits
    # for something else (0: not yet, 1: now, 2: that has come); who is awake.
    initial = ('before', 'before', ('none',) * 2, (0, 0), (False, False), (0, 0), (True, True))

    def steps(state):
        switch, flush, reads, cuts, again, other, awake = state
        up = switch == 'drains'
        for i in (0, 1):
            cut, waits = new if flush != 'before' else old, reads[i] in ('refused', 'executed')
            def after(read=reads[i], held=cuts[i], twice=again[i], else_=other[i], up_=awake[i]):
                return (switch, flush, put(reads, i, read), put(cuts, i, held), put(again, i, twice), put(other, i, else_), put(awake, i, up_))
            if reads[i] == 'none':
                yield 'worker %d starts its read' % i, after('runs', cut)
            if reads[i] == 'runs':
                yield 'the read of worker %d has run' % i, after('executed', up_=True)
                if not again[i]: yield 'the read of worker %d is refused' % i, after('refused', twice=True, up_=True)
            if waits and awake[i] and not up and not other[i]:
                yield 'worker %d sleeps over its read for something else' % i, after(else_=1, up_=False)
            if other[i] == 1 and not up:
                yield 'what worker %d waits for has come' % i, after(else_=2, up_=True)
            if waits and awake[i]:  # one pass, and to sleep
                if reads[i] == 'refused' and not up and other[i] != 1:
                    yield 'worker %d tries its read again' % i, after('runs', cut, up_=False)
                elif reads[i] == 'executed' and not (behind and up) and other[i] != 1:
                    yield 'the reply of worker %d leaves' % i, after('gone', 0, up_=False)
                else:
                    yield 'a pass of worker %d' % i, after(held=0 if up and 'give back' not in without else cuts[i], up_=False)
        if flush == 'before' and not up:
            yield 'the FLUSH is placed', (switch, 'open', reads, cuts, again, other, awake)
        if flush == 'open' and old not in cuts and not hangs:
            yield 'the FLUSH is done', (switch, 'done', reads, cuts, again, other, awake)
        if switch == 'before':
            yield 'the barrier goes up', ('drains', flush, reads, cuts, again, other, awake if 'tell all' in without else (True, True))
        ended = awake if 'ring at the end' in without else (True, True)
        if up and flush != 'open':
            yield 'the log is switched', ('done', flush, reads, cuts, again, other, ended)
        elif up and hangs and 'an end' not in without:
            yield 'no group has ended for long: refused', ('refused', flush, reads, cuts, again, other, ended)

    def final(state):
        # A FLUSH that hangs keeps nobody but itself.
        return state[0] in ('done', 'refused') and all(read == 'gone' for read in state[2]) and (state[1] != 'open' or hangs)
    return explore(initial, steps, lambda state: '', final)


# What the models take for granted, read out of the sources.
SOURCES = [
    ('src/cmd/multi.inc', r'(?s)inline void multi_barrier_pass\(IoLoop& loop\) \{\s*if \(__builtin_expect\(loop\.srv_->txn_retry_held\(\), false\)\)'
                          r' multi_release_idle_reads\(loop\);.*?uint32_t multi_owner_pass_entry\(IoLoop& loop\) \{.*?multi_owner_pass_entry_impl<false>\(loop\);'
                          r'\s*multi_barrier_pass\(loop\);',
     'every pass under the barrier, whoever has raised it, gives back the cuts of reads that wait'),
    ('src/cmd/t_server.cc', r'(?s)set_snapshot_atomic_barrier\(true\);\s*g_server->wake_peers_from\(g_config_worker, true\);.*?'
                            r'parked = left && now - since < Server::kShutdownSaveWaitNs;.*?'
                            r'set_snapshot_atomic_barrier\(false\);\s*g_server->atomic_ring_credit_waiters\(g_config_worker\);',
     'CONFIG tells every worker of its barrier, waits no longer than a save, and rings at the end'),
    ('src/core/ex_loop.h', r'(?s)const uint64_t pass = now_ns\(\);.*?line_up\(pass\);.*?'
                           r'return since != other\.since \? since < other\.since : ticket < other\.ticket;.*?'
                           r'Head& head = \*std::min_element\(heads\.begin\(\), heads\.end\(\)\);\s*'
                           r'if \(!head\.log->post_front\(context\)\) break;.*?head\.since = head\.log->waiting_since\(\);'
                           r'\s*if \(head\.since\)\s+head\.ticket = head\.log->waiting_ticket\(\);',
     'the pass offers only a head, oldest then smallest ticket, and replaces it after success'),
    ('src/persist/aof.cc', r'(?s)bool AofProducer::resolve_groups\(uint64_t pass\).*?'
                           r'if \(!item\.plain->since\) item\.plain->since = pass;.*?'
                           r'group\.decision->ticket\.load\(std::memory_order_acquire\).*?chunk->since = pass;.*?'
                           r'void AofProducer::line_up\(uint64_t pass\).*?resolve_groups\(pass\);.*?'
                           r'if \(build_ && !build_->since\) build_->since = pass;',
     'the owner acquires the ticket and ages new frames together, including the open frame'),
    ('src/persist/aof.h', r'(?s)uint64_t waiting_ticket\(\) const \{\s*const AofChunk\* frame = next_frame\(\);'
                          r'\s*return frame && frame->group \? frame->group->ticket\.load\(std::memory_order_relaxed\) : 0;',
     'the cached ticket belongs to the head and is zero for a plain frame'),
    ('src/persist/aof.cc', r'(?s)while \(fd_ < 0\) \{\s*fd_ = ::open\(file_path_\.c_str\(\), O_CREAT \| O_EXCL \|'
                           r'.*?if \(fd_ >= 0 \|\| errno != EEXIST \|\| !runtime_enabling_\s+\|\|\s+active_incr_sequence_ ==\s+UINT64_MAX\)\s+break;'
                           r'\s*\+\+active_incr_sequence_;\s*increments_\.back\(\) = .*?file_path_ = directory_path_ \+ "/" \+ increments_\.back\(\)\.second;',
     'a live enable claims each candidate exclusively and advances only on a collision'),
    ('src/persist/aof.cc', r'(?s)struct Increment \{.*?fd = ::open\(path\.c_str\(\), O_CREAT \| O_EXCL \|.*?'
                           r'!write_counted\(fd, header\.data\(\), header\.size\(\), offset\).*?'
                           r'void prepare\(std::string& error\) \{\s*make\(error\);\s*if \(!error\.empty\(\)\) return;\s*'
                           r'if \(::fdatasync\(fd\) != 0\) \{\s*error =',
     'exclusive creation, the whole header and a checked sync'),
    ('src/persist/aof.cc', r'(?s)if \(job\.increment\)\s+job\.increment->prepare\(job\.error\);.*?'
                           r'job\.done\.store\(true, std::memory_order_release\)',
     'the create job publishes the result after preparation'),
    ('src/persist/aof.cc', r'(?s)bool ended\(\) const \{ return done\.load\(std::memory_order_acquire\);.*?'
                           r'if \(!filing\.ended\(\)\) return RewriteEnd::Waiting;\s*if \(!filing\.error\.empty\(\)\).*?'
                           r'return RewriteEnd::Failed;\s*\}\s*next_->fd = std::exchange\(filing\.increment->fd, -1\);',
     'only a successful answer transfers the descriptor'),
    ('src/persist/aof.cc', r'(?s)~Increment\(\) \{\s*if \(fd < 0\) return;[^}]*::unlink\(path\.c_str\(\)\);[^}]*::close\(fd\);'
                           r'.*?void AofManager::drop_next\(\) \{\s*if \(next_ && next_->fd >= 0\) \(void\)::unlink',
     'the job and the writer release only a file they own'),
    ('src/persist/aof.cc', r'aof_post_commit\(manager, group, context\);\s*\n\s*group->ticket\.store\(ticket, std::memory_order_release\)',
     'the marker has its place before the ticket can be seen'),
    ('src/persist/aof.cc', r'if \(!chunk\.group \|\| !group_dependencies_ready\(\*chunk\.group\)\) return false;',
     'the writer writes a marker after the fragments of its group'),
    ('src/persist/aof.cc', r'const uint64_t published = chunk_in_\[tid\]\.published\.load\(std::memory_order_acquire\);\s*\n\s*cover\[tid\] = chunk_in_\[tid\]\.cover\.load',
     'the position is read after `published`'),
    ('src/persist/aof.cc', r'if \(all_posted\)\s*\n\s*channel\.published\.store\(channel\.buffered\.load\(std::memory_order_relaxed\),\s*\n\s*std::memory_order_release\)',
     'published only when all is posted, with release'),
    ('src/core/ex_execute.inc', r'// Before any effect: another thread can see the value before its record is staged\.\s*\nif[^;]*\s*aof_manager_->open_receipts',
     'a write opens the receipt before its effect'),
    ('src/core/server.h', r'(?s)(aof_\.note_owner_change\(\);\s*\n\s*router_\.commit_transfer\(\);.*?){3}',
     'every shard transfer takes the position along, before the new owner can be seen'),
    ('src/persist/storage_io.h', r'waiting_\.store\(true, std::memory_order_relaxed\);\s*\n\s*std::atomic_thread_fence\(std::memory_order_seq_cst\);\s*\n\s*if \(!look\(\)',
     'the producer says it waits, a full fence, and looks again'),
    ('src/persist/storage_io.h', r'const auto look = \[&\] \{\s*\n\s*return try_offer\(c, signals, credit\.load\(std::memory_order_relaxed\), prepare\);',
     'each of the two looks reads the credit'),
    ('src/snapshot/snapshot.cc', r'storage::tell_credit\(window, writer_->channels, nthreads_',
     'the writer of a save tells those who wait that the credit has grown'),
    ('src/persist/aof.cc', r'storage::tell_credit\(window, chunk_in_, nthreads_',
     'the writer of the log tells them as well'),
    ('src/persist/storage_io.h', r'bool claim_waiter\(\) \{\s*\n\s*std::atomic_thread_fence\(std::memory_order_seq_cst\)',
     'the consumer has a full fence between its take and its look'),
    ('src/persist/aof.cc', r'gate_waiters_\.publish\(producer\);\s*\n\s*std::atomic_thread_fence\(std::memory_order_seq_cst\);\s*\n\s*room\.late = late\(\)',
     'a late owner says so at the gate, a full fence, and looks again'),
    ('src/persist/aof.cc', r'(?s)void AofManager::wake_gate_waiters.*?std::atomic_thread_fence\(std::memory_order_seq_cst\);\s*\n\s*for .*?gate_waiters_\.take\(word\)',
     'the writer has a full fence between its step and its look at the gate'),
    ('src/persist/aof.cc', r'if \(!recording\(\) \|\| state\.credits != credits\) wake_gate_waiters\(writer, ring\);',
     'every write that the file has whole is told at the gate, not only a step of the position'),
    ('src/persist/aof.cc', r'(?s)aof_create_group\(AofManager& manager,.*?group->floor = manager\.server_->atomic_commit_drawn\(\);.*?return group;',
     'a group notes the newest ticket when it is made'),
    ('src/persist/aof.cc', r'const uint64_t own = chunks\.empty\(\) \? 0 : chunks\.front\(\)->post_sequence;\s*\n\s*const uint64_t rank\s+=\s+own\s+\?\s+own - 1\s*\n\s*: open \? group\.floor\s+:\s+group\.ticket',
     'the rank of a group: of its mutation, else the least that its ticket can be, else its ticket'),
    ('src/persist/aof.cc', r'(?s)if \(next\.open\) \{\s*\n\s*first_open_ = item\.group\.decision\.get\(\);\s*\n\s*break;',
     'a release ends at the first undecided group'),
    ('src/persist/aof.cc', r'if \(target <= durable && !write && \(policy == AppendFsyncPolicy::Always \|\| !state\.unsynced\)\)\s+return\s+0;',
     'what is written behind a gap is synced too'),
    ('src/persist/aof.cc', r'aside = !lane\.empty\(\) \|\| \(lane\.open && chunk->group\.get\(\) != lane\.open\);\s*valid\s+=\s+aside\s+\?\s+set_aside\(',
     'what comes behind a group in its shard waits for the marker'),
    ('src/persist/aof.cc', r'if \(!changes_nothing\) chunk_in_\[writer_tid_\]\.lanes\[sid\]\.open = group;',
     'nothing waits behind a part that changes nothing'),
    ('src/persist/aof.cc', r'return ticket \? ticket > group\.ticket\.load\(std::memory_order_acquire\)\s*: !other\.deciding\.load',
     'a marker waits for groups with a smaller ticket, and for those near a decision'),
    ('src/persist/aof.cc', r'other->awaited\.store\(true, std::memory_order_seq_cst\);\s*//[^\n]*\n\s*if \(comes_first\(\*other, \*group\)\) bring_back\(\*group\);',
     'who waits says so and looks once more'),
    ('src/persist/aof.cc', r'aborted\.store\(true, std::memory_order_seq_cst\);\s*if \(!group->awaited\.load\(std::memory_order_seq_cst\)\) return;\s*manager\.\S+\.lost\.store\(true',
     'who aborts a group that was near its decision looks whether somebody waits'),
    ('src/cmd/scatter_engine.inc', r'aof_deciding\(state->aof_group\);(?:(?!atomic_commit_)[\s\S])*const uint64_t first = server\.atomic_commit_batch',
     'a group is near its decision before its ticket is drawn'),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument('--show', action='store_true')
    parser.add_argument('--all', action='store_true', help='also the larger cases, some minutes')
    args = parser.parse_args()
    global LIMIT
    LIMIT *= 4 if args.all else 1
    failures = 0

    def report(label, result, breaks):
        nonlocal failures
        states, found = result
        good = (found is not None and not found[0].startswith('INCOMPLETE')) if breaks else found is None
        failures += not good
        text = 'broken as it must be: ' + found[0] if breaks and good else \
            'holds' if good else 'WRONG: ' + (found[0] if found else 'the removal breaks nothing')
        print('%s %-66s %8d states, %s' % ('PASS' if good else 'FAIL', label, states, text), flush=True)
        if found and (args.show or not good):
            for step in found[1]:
                print('       ' + step)

    report('post one ready head per offer', posting_model(), False)
    for rule in ('head', 'age', 'ticket'):
        report('  without "%s"' % rule, posting_model(rule), True)
    report('rewrite: create and hand over the increment', increment_model(), False)
    for rule in ('header', 'sync', 'wait', 'error', 'transfer', 'cleanup', 'exclusive'):
        report('  without "%s"' % rule, increment_model(rule), True)
    for behind in (False, True):
        report('the switch waits for a FLUSH, and that for reads%s' % (', replies wait too' if behind else ''), barrier_model(behind=behind), False)
        for rule in ('give back', 'tell all', 'ring at the end'):
            report('  without "%s"' % rule, barrier_model((rule,), behind=behind), True)
    report('the switch beside a group that never ends', barrier_model(hangs=True), False)
    report('  without "an end"', barrier_model(('an end',), hangs=True), True)
    report('live enable beside a cancelled creation', enable_model(), False)
    for rule in ('exclusive', 'retry'):
        report('  without "%s"' % rule, enable_model(rule), True)
    for policy, strict, label in (('always', False, 'default engine, always'), ('always', True, 'strict engine, always'),
                                  ('everysec', True, 'strict engine, everysec and no')):
        report('reply rule: ' + label, reply_model(policy, strict), False)
    print('     reply rule: default engine, everysec and no: no reply waits, and none is promised')
    for strict in (False, True):
        for rule in ('receipt first', 'publish when posted', 'wait for posting', 'position moves along',
                     'marker first', 'marker last', 'sync under always'):
            report('  %s, without "%s"' % ('strict' if strict else 'default', rule),
                   reply_model('always', strict, (rule,)), True)
    for credit, budget in ((1, 0), (1, 1), (1, 2), (1, 4), (2, 2), (2, 3)):
        report('waiting line: credit %d, budget %d' % (credit, budget),
               room_model(credit=credit, budget=budget), False)
    for rule in ('wake', 'second look', 'hold', 'free what is thrown away'):
        report('  without "%s"' % rule, room_model((rule,), commands=6 if rule == 'hold' else 3), True)
    report('waiting line: the credit rises', room_model(rises=True), False)
    for rule in ('tell', 'credit at the second look'):
        report('  without "%s"' % rule, room_model((rule,), rises=True), True)
    cases = [(False, (1, 1), 1), (False, (2, 1), 0), (True, (1, 0), 1), (True, (2, 1), 0)]
    if args.all:
        cases += [(synced, writes, groups) for synced in (False, True) for writes, groups in (((1, 1), 1), ((2, 1), 1), ((0, 0), 2), ((1, 0), 2))]
    for synced, writes, groups in cases:
        for closing in ((), ('closing',)):
            report('bound in time: %s, %d+%d writes, %d group(s)%s' % (
                'synced' if synced else 'written', *writes, groups, ', the log may close' if closing else ''),
                late_model(writes, groups, synced, closing), False)
    for rule, case in (('gate', ((2, 0), 0)), ('second look', ((2, 0), 0)), ('barrier', ((2, 0), 1)), ('go on', ((1, 1), 1))):
        report('  without "%s"' % rule, late_model(*case, True, (rule,)), True)
    # Were groups not looked after, the place would still keep a held owner from waiting for one.
    report('  a held owner sleeps on parts of groups, age by position', late_model((1, 0), 2, True, ('go on', 'places')), True)
    report('  a held owner sleeps on parts of groups, no sync behind a gap', late_model((1, 0), 2, True, ('go on', 'sync behind a gap')), True)
    cases = [('v', 'mm'), ('vu', 'mb'), ('uu', 'mm')] + ([('vv', 'mmm'), ('vu', 'mmb'), ('uv', 'mbb')] if args.all else [])
    for writes, groups in cases:
        report('staging window: writes %s, groups %s' % (writes, groups), window_model(writes, groups), False)
    for rule, case in (('floor', ('v', 'm')), ('rank of the mutation', ('v', 'b')), ('only what came before', ('v', 'mm'))):
        report('  without "%s"' % rule, window_model(*case, (rule,)), True)
    # Groups: (shards they write, shards they read, shards where they change nothing).
    mset, copy, chain = ((0, 1), (), ()), ((2,), (0,), ()), ((2, 1), (), ())
    cases = {'a write and an MSET': ((0,), (mset,)), 'COPY beside an MSET': ((), (mset, copy)),
             'COPY to a shard of the MSET': ((), (((0, 2), (), ()), copy)), 'two MSETs that share a shard, and a write': ((1,), (mset, ((1, 2), (), ()))),
             'a DEL that finds nothing on one shard': ((), (mset, ((1,), (), (0,)))), 'COPY, and an MSET between': ((), (mset, copy, chain))}
    if args.all: cases['a write too'] = ((0,), (mset, copy, chain))
    for name, case in cases.items():
        report('on a group: %s' % name, ground_model(*case), False)
    for rule, name in (('lane', 'a write and an MSET'), ('after', 'COPY beside an MSET'), ('deciding', 'COPY beside an MSET'),
                       ('newest', 'COPY beside an MSET'), ('ticket order', 'COPY to a shard of the MSET'), ('ask', 'COPY, and an MSET between'),
                       ('nudge', 'COPY beside an MSET'), ('changes nothing', 'a DEL that finds nothing on one shard')):
        report('  without "%s"' % rule, ground_model(*cases[name], (rule,)), True)
    for name, kept, removed in litmus():
        good = not kept and bool(removed)
        failures += not good
        print('%s memory orders: %s: with those of the code %s, without %s' % (
            'PASS' if good else 'FAIL', name, 'possible in ' + ', '.join(kept) if kept else 'impossible',
            'possible in ' + ', '.join(removed) if removed else 'impossible'))
    for path, pattern, what in SOURCES:
        good = bool(re.search(pattern, (ROOT / path).read_text()))
        failures += not good
        print('%s source: %s (%s)' % ('PASS' if good else 'FAIL', what, path))
    print('persist13_model: %d failed checks' % failures)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
