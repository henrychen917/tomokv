#!/usr/bin/env python3
"""Why a client that caches a reply hears of the next change: every order of steps, small sizes.

PROOF.  A read leaves a claim at its dispatch and settles it when its reply is final.  Its stamp is a
LOWER BOUND of the clock at the read: the owner takes 0 while a sealed write may still be invisible.
A write takes its stamp before or after its value is visible.  Its event leaves after both (rule SHOWN)
and reaches the client's IO at any time.  A frame goes behind the replies of all commands dispatched
before it, except the one in which the client is blocked (XREAD BLOCK, `B`): it goes out in front of that reply.
Always true, for every reply in flight or cached: it is current as far as the events that arrived, or a
frame was sent after its dispatch, or its claim is open, or the key is enrolled for it.  Every reply, not
the last one of the key: a client can hold GET k beside MGET k j, or under two names of its own.
1. A change with a newer stamp arrives while the claim is open: the claim keeps it, and at settlement
   the client is told unless a frame went out after the dispatch.  A frame from before the dispatch says
   nothing about this reply (rule FRAMES).  The claim can be older than the dispatch: a command that has to
   wait for older ones is registered when it is parsed and tried again later, and what is sent meanwhile
   goes out before its reply (rule WAITS: the frames are counted at the last try).  A FLUSH takes all claims
   back, for its one frame goes behind the replies of all commands dispatched before.  Not behind that of a
   command that still waits, so that one claims its keys again when it is tried again (rule AGAIN).
   A frame that is sent while the client is blocked in a read says nothing about that read either, whether it takes
   an entry, all claims or, under BCAST, announces the key by its prefix (rule BLOCKED: it does not count, and a
   change that the reply may lack is said again behind it).  Such a read is run again when it is woken, so its entry
   can have a newer stamp than its first look.
2. The change arrives later: the entry has an older stamp, so the client is told.
3. The client's own write under NOLOOP tells nobody, so it may take an entry away only if the read is
   surely older.  The read's own stamp cannot say so, it is a lower bound.  But the writes ahead of the
   read have stamps up to the clock at its dispatch (rule DISPATCH), or, if one of them was in flight
   then, up to the clock at its settlement, since commands retire in order (rule AHEAD).  An own write
   up to that clock leaves the entry standing, whether its event comes before the settlement or after.
4. A later read of the same key does not make the entry newer (rule OLDEST): a change between the two reads
   can arrive after both have settled, and the earlier reply needs it.  For own writes the newer read counts.
5. A change is shown before anybody is told of it (rule SHOWN).  Told earlier, a client would drop its copy
   and read the old value again, and its new claim would wait for an event that has come already.  In the
   default order a write is acknowledged before the watermark has passed its ticket, so the writer's IO
   waits for the watermark first.
6. A read is on record before its cut is drawn (rule CUT).  Its parse pass has drawn one at the start, and a
   change that was announced since then is above that one and has not found the read.
Every claim settles, since commands retire in order and none waits for a frame.  The price of a lower
bound is an invalidation too many, never one too few.
Assumption: the order of frames and replies on the wire (tests/trackorder.py).  The conditions are compared with the source below.  Not proved: that the code
does these steps; tests/v13_d_w1_exec.py runs it."""
from concurrent.futures import ProcessPoolExecutor
from itertools import product
import os
from pathlib import Path
import sys

RULES = {'FRAMES', 'WAITS', 'AGAIN', 'BLOCKED', 'AHEAD', 'DISPATCH', 'OLDEST', 'SHOWN', 'CUT'}


def explore(program, foreign, flush, bcast, rules):
    """All orders of a pipeline of reads R and own silent writes O beside foreign writes; the last one can be a FLUSH.
    The last command can be a read B in which the client is blocked. bcast: it hears of every change by a prefix."""
    n = len(program)
    # clock, value, writes, client commands, retired, claim, entry, inbox, frames, values made, cut of the pass
    # a write: (value, stamp) with 0 for not yet; a read: (frames it counts, (ahead, clock), value, stamp,
    # frames at its dispatch, claims taken back, the value at a cut from before its claim). Of a read B the stamp is a pair:
    # the first look and the run that made the reply. Frames at its dispatch: those that went out in front of its reply
    start = (1, 0, ((0, 0, False),) * foreign, (), 0, (0, 0, 0), None, (), 0, 0, None)
    seen, todo, lost = {start}, [start], False
    while todo and not (lost and rules != RULES):  # a control ends with the first loss
        now = todo.pop()
        clock, value, others, ops, retired, claim, entry, inbox, frames, made, early = now
        after = []

        def step(**change):
            names = ('clock', 'value', 'others', 'ops', 'retired', 'claim', 'entry', 'inbox', 'frames', 'made', 'early')
            after.append(tuple(change.get(name, old) for name, old in zip(names, now)))

        def put(at, op, **change): step(ops=ops[:at] + (op,) + ops[at + 1:], **change)

        def write(state, own, commit):
            shown, stamp, posted = state
            if not shown: commit((made + 1, stamp, posted), value=made + 1, made=made + 1)
            if not stamp: commit((shown, clock + 1, posted), clock=clock + 1)
            if stamp and not posted and (shown or 'SHOWN' not in rules):
                commit((shown, stamp, True), inbox=inbox + ((stamp, own),))

        for i, state in enumerate(others):
            write(state, 2 if flush and i == foreign - 1 else False,
                  lambda new, i=i, **change: step(others=others[:i] + (new,) + others[i + 1:], **change))
        waits = ops and program[len(ops) - 1] in 'RB' and ops[-1][4] is None
        if waits:
            count, seen_then, _, _, _, gone, cut = ops[-1]
            if gone and 'AGAIN' in rules: gone, seen_then = False, (seen_then[0], clock)
            put(len(ops) - 1, (frames if 'WAITS' in rules else count, seen_then, None, 0, frames, gone, cut))
        elif len(ops) < n and (program[len(ops)] != 'B' or retired == len(ops)):  # B waits until all older ones have retired
            if program[len(ops)] == 'O': step(ops=ops + ((0, 0, False),))
            else:
                if 'CUT' not in rules and early is None: step(early=value)
                if 'R' not in program[retired:len(ops)]: base = (0, 0, 0)  # a new claim
                else: base = claim
                step(ops=ops + ((frames, ('O' in program[retired:len(ops)], clock), None, 0, None, False, early),),
                     claim=base, early=None)
        for i, op in enumerate(ops):
            # Commands on one key run in order: the next one may run once the value is visible.
            if i and not (ops[i - 1][0] if program[i - 1] == 'O' else ops[i - 1][2] is not None): break
            if program[i] == 'O': write(op, True, lambda new, i=i, **change: put(i, new, **change))
            elif op[2] is None and op[4] is not None:
                hidden = any(stamp and not shown for shown, stamp, _ in others)
                if op[6] is not None: put(i, op[:2] + (op[6], (0, 0) if program[i] == 'B' else 0) + op[4:])
                elif program[i] == 'B':
                    bounds = sorted({0} if hidden else {0, op[1][1], clock})
                    for look, run in product(bounds, repeat=2):
                        if look <= run: put(i, op[:2] + (value, (look, run)) + op[4:])
                else:
                    for stamp in {0} if hidden else {0, clock}: put(i, op[:2] + (value, stamp) + op[4:])
        # The client is blocked in its last command: what is sent now goes out in front of that reply.
        blocked = len(ops) > retired and program[len(ops) - 1] == 'B' and ops[-1][4] is not None

        def ahead(ops, sent):
            if not blocked or sent == frames: return ops
            count, *middle, _, gone, cut = ops[-1]
            return ops[:-1] + ((sent if 'BLOCKED' in rules else count, *middle, sent, gone, cut),)
        for i, (stamp, own) in enumerate(inbox):
            rest = inbox[:i] + inbox[i + 1:]
            if own == 2:
                taken = tuple(op[:5] + (True, op[6]) if program[j] in 'RB' and j >= retired else op
                              for j, op in enumerate(ops))
                step(inbox=rest, claim=(0, 0, 0), entry=None, frames=frames + 1, ops=ahead(taken, frames + 1))
                continue
            newest, told, mine = claim
            if own: mine = max(mine, stamp)
            else: newest = max(newest, stamp)
            left, sent = entry, frames + (bcast and not own)
            if entry and max(entry[0], entry[1] if own else 0) < stamp:
                left = None
                if not own: told, sent = max(told, stamp), frames + 1
            step(inbox=rest, claim=(newest, told, mine), entry=left, frames=sent, ops=ahead(ops, sent))
        if retired < len(ops):
            op = ops[retired]
            if program[retired] == 'O':
                if op[0] and op[1]: step(retired=retired + 1)
            elif op[2] is not None and op[5]: step(retired=retired + 1, frames=frames + (program[retired] == 'B' and 'BLOCKED' in rules))
            elif op[2] is not None and bcast:
                again = program[retired] == 'B' and 'BLOCKED' in rules and op[3][1] < claim[0]
                step(retired=retired + 1, frames=frames + again)
            elif op[2] is not None:
                at, (older, dispatched), _, stamp, _, _, _ = op
                look, stamp = stamp if program[retired] == 'B' else (stamp, stamp)
                own = clock if older and 'AHEAD' in rules else dispatched if 'DISPATCH' in rules else 0
                newest, told, mine = claim
                sent, enrol = frames, stamp >= newest
                if look < newest and (told < newest or (not enrol and 'FRAMES' in rules and sent == at)):
                    told, sent = newest, sent + 1
                enrol &= max(stamp, own) >= mine
                fresh = (stamp, own)
                if entry and 'OLDEST' in rules: fresh = (min(entry[0], stamp), max(*entry, stamp, own))
                step(retired=retired + 1, claim=(newest, told, mine), frames=sent, entry=fresh if enrol else entry)
        if not after:
            # An own write that comes later than a reply is no news to the client: NOLOOP.
            for i, op in enumerate(ops):
                if program[i] in 'RB' and 'O' not in program[i:]: lost |= op[2] != value and frames == op[4]
        for state in after:
            if state not in seen: seen.add(state); todo.append(state)
    return len(seen), lost


def main():
    bad = 0

    def check(label, good, *detail):
        nonlocal bad
        bad += not good
        print('ok  ' if good else 'FAIL', label, *detail)

    folder = Path(__file__).resolve().parent.parent / 'src/cmd'
    source = ' '.join(' '.join((folder / name).read_text() for name in
                               ('tracking.cc', 'climon.cc', 'climon.inc', 'notify.inc', '../core/io_loop.h')).split())
    for rule in ('if (stamp < obligation.invalidated) { const bool holds_it = enrol >= obligation.invalidated; '
                 'if (obligation.delivered < obligation.invalidated || (!holds_it && obligation.frames == receipt.keys[i].frames)) {',
                 'pending->second.told(stamp, !state.sends_ahead());', 'read.second->canceled_early = state.sends_ahead();',
                 '} else if (receipt.canceled_early && state->tracking_on) try {',
                 'if (state.bcast && !parsed.block) return;', 'if (enrol < obligation.invalidated && (state.prefixes.empty() ||',
                 'bool sends_ahead() const { return client && client->blocked(); }',
                 'const uint64_t own = receipt.after_write ? tracking_clock_observe() : receipt.dispatch_stamp; '
                 'if (std::max(enrol, own) < obligation.own) return;',
                 'if (std::max(enrolled->second.stamp, own ? enrolled->second.own : 0) >= stamp) continue;',
                 'held = {std::min(held.stamp, entry.stamp), std::max({held.stamp, held.own, entry.stamp, entry.own})};',
                 'if (state->gate_op_id == id) {', 'read->second->count_frames();',
                 'if (read->second->canceled && state->tracking_on) {',
                 'if (batch) notify_shown_first(server, client, op);',
                 'if (climon_local_trackers_ != 0) pass_read_cut = srv_->atomic_snapshot();',
                 'notify_shown_first(*srv_, client, op); tracking_broadcast_flush();'):
        check('source:', rule in source, rule[:60])
    loop = (folder.parent / 'core/io_loop.h').read_text()
    check('source: the callback of a retired command takes its events with notify_take_shown',
          'notify_take_batch(' not in loop and loop.count('notify_take_shown(') == 4)
    programs = [(''.join(p) + last, foreign, flush, bcast) for size in (0, 1, 2) for p in product('RO', repeat=size)
                for last in 'RB' for foreign in (1, 2) for flush in (0, 1) for bcast in (0, 1) if size + foreign < 4]
    programs += [('RRR', 2, 0, 0)]
    cases = [RULES] + [RULES - {rule} for rule in sorted(RULES)]
    with ProcessPoolExecutor(len(os.sched_getaffinity(0))) as pool:
        tried = [[(program, pool.submit(explore, *program, rules)) for program in programs] for rules in cases]
        found = [[(program, *one.result()) for program, one in row] for row in tried]
    for rules, row in zip(cases, found):
        states = sum(count for _, count, _ in row)
        losing = [f'{program}+{foreign}' + 'f' * flush + 'b' * bcast for (program, foreign, flush, bcast), _, lost in row if lost]
        name = 'all rules' if rules == RULES else f'without {(RULES - rules).pop()}'
        check(f'{name}: {states} states, lost', bool(losing) == (rules != RULES), losing)
    return int(bool(bad))


if __name__ == '__main__':
    sys.exit(main())
