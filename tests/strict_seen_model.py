#!/usr/bin/env python3
"""Every order of steps of tickets, claims and the prefix M in strict order, for a few commands on two keys.

  python3 -B tests/strict_seen_model.py            all cases, and each rule taken out in turn
  python3 -B tests/strict_seen_model.py --show     also one shortest failing run for each rule taken out
  python3 -B tests/strict_seen_model.py --all      also the largest case, another minute

The question is that of the histories (docs/CORRECTNESS.md): is there an order of the commands, true to who was answered
before whom was sent, in which every reply is right? It is asked for every run that the steps allow, so nothing is said
beforehand about what can go wrong. The rules and the proof: docs/design/versions.md, "Behind a command that nobody
sees yet".

Units claim their keys in one order here. Who gives way if they do not is the subject of claimlive_claims.py.

THE STEPS. A key has a value in the table and may have versions, each with a ticket. M is the last ticket up to which all are
published. A reader takes the newest version up to M, else what lies under the versions, else the table. A unit claims its
keys one by one, reads, installs what it writes undecided, draws a ticket and is decided, and publishes the ticket a step later.
Its claims end with the decision, and leave the line of the key when somebody on the owner looks at it next. A unit within
one shard does all that in one step, without claims. A plain write waits for the claims on its key. It takes the decided ones
out of the line, and goes on when a second look finds the line empty. Then it makes a version, if the key has one or stands on the list of the unseen, or it changes the
table, or the newest plain version where it lies. Versions that M has passed go into the table at any moment.
The memory limit takes a key out of the table that has no versions, no claim and no note.
A slow commit draws a ticket and publishes it at any later moment. While it is open, M stands below it.
A connection may send a read right behind a unit within one shard, before that is answered. The unit has read the newest state,
which M need not cover. So the read looks at the unit's ticket at least, and is answered when M is there."""
import argparse
import itertools
from pathlib import Path
import re
import sys

from persist13_model import explore

ROOT = Path(__file__).resolve().parents[1]
A, B = 0, 1
# What a command does, in one place for the server and for the order that has to explain it: from the values of A and B to
# its reply and the values that it leaves.
EFFECT = {
    'unit': lambda i, v: (v[A], (v[A], (i, v[A]))),        # COPY, a script, EXEC, a STORE form: reads A, writes B
    'back': lambda i, v: (v[B], ((i, v[B]), v[B])),        # the same the other way round
    'local': lambda i, v: (v[A], (v[A], (i, v[A]))),       # as `unit`, and both keys are in one shard
    'set': lambda i, v: ('OK', (i, v[B])),                 # writes A
    'add': lambda i, v: (v[A], ((i, v[A]), v[B])),         # reads and writes A
    'set B': lambda i, v: ('OK', (v[A], i)),
    'evict': lambda i, v: ('OK', (None, v[B])),            # the memory limit takes A
    'both': lambda i, v: (v, v),                           # reads both at one moment
    'get A': lambda i, v: (v[A], v), 'get B': lambda i, v: (v[B], v),
    'slow': lambda i, v: ('OK', v),                        # a commit on other keys
}
READS = {'unit': A, 'back': B, 'local': A}


def serial(kinds, before, replies, start):
    """Is there an order? before[i]: the commands that were answered when i was sent."""
    for order in itertools.permutations(range(len(kinds))):
        if any(order.index(j) > order.index(i) for i in order for j in before[i]):
            continue
        values = start
        for i in order:
            reply, values = EFFECT[kinds[i]](i, values)
            if reply != replies[i]:
                break
        else:
            return True
    return False


def seen_model(kinds, without=(), versions=(False, False), after=(), behind=()):
    """`versions`: which keys have a plain version at the start. `after`: (i, j), i is sent when j is answered.
    `behind`: (i, j), i comes on the connection of j, right behind it, and runs when j has run."""
    n, start = len(kinds), ('a', 'b')
    put = lambda seq, i, x: seq[:i] + (x,) + seq[i + 1:]
    # A key: the value in the table (or under the versions), its versions (ticket, value, plain), the unit that claims it.
    # Tickets: how many are drawn, which are published. Commands: phase, ticket, reply, who was answered before.
    # Notes: per key the ticket of an unseen unit that has read it, 0 if none.
    initial = (tuple((start[k], ((0, start[k], True),) if versions[k] else (), None) for k in (A, B)), 0, frozenset(), (0, 0),
               tuple(('new', 0, None, ()) for _ in kinds))

    def prefix(drawn, published):
        return next((t - 1 for t in range(1, drawn + 1) if t not in published), drawn)

    def visible(key, m):
        table, chain, _ = key
        return next((value for ticket, value, _ in reversed(chain) if ticket and ticket <= m or not ticket), table)

    def steps(state):
        keys, drawn, published, notes, commands = state
        m = prefix(drawn, published)

        def live(key):  # the claim of a unit that is not decided yet
            holder = keys[key][2]
            return holder is not None and commands[holder][1] == 0

        def ended(key, notes=notes):  # a decided claim leaves the line: whoever comes first takes it out
            holder = keys[key][2]
            if holder is None or commands[holder][1] == 0: return keys[key], notes
            ticket = commands[holder][1]
            if ticket > m and 'claims' not in without: notes = put(notes, key, max(notes[key], ticket))
            return keys[key][:2] + (None,), notes

        def install(key, value, ticket, plain):  # in the order of the tickets
            chain = tuple(sorted(key[1] + ((ticket, value, plain),), key=lambda x: x[0]))
            return key[:1] + (chain,) + key[2:]

        for i, kind in enumerate(kinds):
            phase, ticket, reply, before = commands[i]
            if phase == 'answered': continue
            def go(phase, ticket=ticket, reply=reply, before=before, keys=keys, drawn=drawn, published=published, notes=notes):
                return keys, drawn, published, notes, put(commands, i, (phase, ticket, reply, before))
            name = '%s %d' % (kind, i)
            if phase == 'new':
                if all(commands[j][0] == 'answered' for x, j in after if x == i) and \
                        all(commands[j][0] in ('published', 'answered') for x, j in behind if x == i):
                    yield name + ' is sent', go('sent', before=tuple(j for j in range(n) if commands[j][0] == 'answered' or (i, j) in behind))
            elif phase == 'published':
                if m >= ticket: yield name + ' is answered', go('answered')
            elif kind in ('both', 'get A', 'get B'):
                cut = max([m] + [commands[j][1] for x, j in behind if x == i and 'look' not in without])
                got, _ = EFFECT[kind](i, tuple(visible(key, cut) for key in keys))
                yield name + ' reads %s' % (got,), go('answered' if cut == m else 'published', cut, got)
            elif kind == 'slow':
                if phase == 'sent': yield name + ' draws %d' % (drawn + 1), go('decided', drawn + 1, 'OK', drawn=drawn + 1)
                else: yield name + ' publishes %d' % ticket, go('published', published=published | {ticket})
            elif kind == 'local':
                if phase == 'sent':
                    if live(A) or live(B): continue
                    (one, notes_), other = ended(A), None
                    other, notes_ = ended(B, notes_)
                    # It is one step of the owner: nothing that M has not come to may be missed, so it reads the newest.
                    value = one[1][-1][1] if one[1] else one[0]
                    if not (one[1] or other[1] or notes_[A] or notes_[B]):  # no versions: all goes into the table at once
                        yield name + ' changes the table', go('answered', reply=value, keys=(one, ((i, value),) + other[1:]), notes=notes_)
                        continue
                    t = drawn + 1
                    if t > prefix(t, published | {t}) and 'local' not in without: notes_ = put(notes_, A, max(notes_[A], t))
                    yield name + ' draws and publishes %d' % t, go('published', t, value, keys=(one, install(other, (i, value), t, True)),
                                                                   drawn=t, published=published | {t}, notes=notes_)
            elif kind == 'evict':
                mine, notes_ = ended(A)
                if not live(A) and not mine[1] and (not notes_[A] or 'evict' in without):
                    yield name + ' takes A', go('answered', reply='OK', keys=put(keys, A, (None,) + mine[1:]), notes=notes_)
            elif kind in READS:
                source, target = READS[kind], 1 - READS[kind]
                if phase == 'sent':
                    for key in (A, B):
                        if keys[key][2] == i or live(key) or key == B and keys[A][2] != i: continue
                        mine, notes_ = ended(key)
                        yield name + ' claims %s' % 'AB'[key], go('sent', keys=put(keys, key, mine[:2] + (i,)), notes=notes_)
                    if all(key[2] == i for key in keys):
                        newest = keys[source][1][-1] if keys[source][1] else (0, keys[source][0])
                        if newest[0] <= m or 'cover' in without:
                            value = visible(keys[source], m)
                            yield name + ' reads %s' % (value,), go('ready', reply=value)
                elif phase == 'ready':
                    t = drawn + 1
                    yield name + ' is decided at %d' % t, go('decided', t, keys=put(keys, target, install(keys[target], (i, reply), t, False)), drawn=t)
                elif phase == 'decided':
                    yield name + ' publishes %d' % ticket, go('published', published=published | {ticket})
            else:  # a plain write
                key = B if kind == 'set B' else A
                if phase == 'sent' and 'draw late' in without and not ticket:  # it has a ticket before it waits
                    yield name + ' draws %d' % (drawn + 1), go('sent', drawn + 1, drawn=drawn + 1)
                    continue
                # It looks at the line twice: who is decided leaves it, and then, is anybody left whom it has to wait for?
                if phase == 'sent':
                    mine, notes_ = ended(key)
                    yield name + ' looks', go('looked', keys=put(keys, key, mine), notes=notes_)
                    continue
                if keys[key][2] is not None and (live(key) or 'again' not in without):
                    yield name + ' has to look again', go('sent')
                    continue
                mine, notes_ = keys[key], notes
                noted = notes_[key] if 'forget' not in without or notes_[key] <= m else 0
                newest = mine[1][-1] if mine[1] else None
                old = newest[1] if newest else mine[0]
                values = tuple(old if k == key else None for k in (A, B))
                got, left = EFFECT[kind](i, values)
                if not newest and not noted and not ticket:
                    yield name + ' changes the table', go('answered', reply=got, keys=put(keys, key, (left[key],) + mine[1:]), notes=notes_)
                elif newest and newest[2] and not ticket and (not noted or 'in place' in without):
                    changed = mine[:1] + (mine[1][:-1] + ((newest[0], left[key], True),),) + mine[2:]
                    yield name + ' changes version %d' % newest[0], go('published', newest[0], got, keys=put(keys, key, changed), notes=notes_)
                else:
                    t = ticket or drawn + 1
                    yield name + ' makes version %d' % t, go('published', t, got, keys=put(keys, key, install(mine, left[key], t, True)),
                                                             drawn=max(drawn, t), published=published | {t}, notes=notes_)
        for key in (A, B):
            table, chain, holder = keys[key]
            if chain and chain[0][0] <= m:
                yield 'version %d of %s goes into the table' % (chain[0][0], 'AB'[key]), \
                    (put(keys, key, (chain[0][1], chain[1:], holder)), drawn, published, notes, commands)
            if notes[key] and (notes[key] <= m):
                yield 'the note on %s goes' % 'AB'[key], (keys, drawn, published, put(notes, key, 0), commands)

    def final(state):
        return all(command[0] == 'answered' for command in state[4])

    def wrong(state):
        if not final(state): return ''
        commands = state[4]
        replies, before = [c[2] for c in commands], [c[3] for c in commands]
        return '' if serial(kinds, before, replies, start) else 'no order explains the replies %s' % (replies,)
    return explore(initial, steps, wrong, final)


CASES = [
    ('a unit, a write to what it has read, a read of both', ('unit', 'set', 'both', 'slow'), {}),
    ('the same, looked at key by key', ('unit', 'set', 'get A', 'get B', 'slow'), {'after': ((3, 2),)}),
    ('a write that builds on the old value', ('unit', 'add', 'both', 'slow'), {}),
    ('the key that was read has a plain version', ('unit', 'set', 'both', 'slow'), {'versions': (True, False)}),
    ('two writes', ('unit', 'set', 'add', 'both', 'slow'), {}),
    ('a write to each key', ('unit', 'set', 'set B', 'both', 'slow'), {}),
    ('two units against each other', ('unit', 'back', 'both', 'slow'), {}),
    ('two units and a write', ('unit', 'back', 'set', 'both', 'slow'), {}),
    ('a unit within one shard', ('local', 'set', 'both', 'slow'), {'versions': (False, True)}),
    ('the same, both keys have versions', ('local', 'add', 'both', 'slow'), {'versions': (True, True)}),
    ('the memory limit takes the key that was read', ('unit', 'evict', 'both', 'slow'), {}),
    ('a unit within one shard behind one with claims', ('unit', 'local', 'set', 'both', 'slow'), {}),
    ('a read right behind a unit within one shard', ('back', 'local', 'get A', 'slow'), {'behind': ((2, 1),)}),
    ('a read of both right behind it, and one of somebody else', ('back', 'local', 'both', 'both', 'slow'), {'behind': ((2, 1),)}),
]
REMOVALS = [('claims', 0), ('claims', 3), ('again', 0), ('again', 3), ('local', 8), ('draw late', 0), ('forget', 0), ('in place', 3), ('cover', 6), ('evict', 10), ('look', 12), ('look', 13)]
SOURCES = [
    ('src/cmd/multi.inc', r'(?s)bool Shard::watch_finalize_queue.*?if \(!aborted && epoch == 0\) \{.*?continue;\s*\}.*?'
                          r'if \(!aborted && server_ && txn_unit_has_effect\(reservation\)\) read_until_seen\(key\.empty\(\), key\.hash\(\), epoch, 0\);',
     'every decided claim of a unit that writes leaves its key on the list'),
    ('src/cmd/multi.inc', r'look: watch_finalize_queue\(owned, queue\);.*?if \(r\.token == token \|\| !r\.blocking\) continue;.*?if \(!txn_reservation_live\(r\)\) goto look;',
     'and nobody passes one that is still in the line'),
    ('src/core/server.h', r'(?s)inline void Shard::read_until_seen\(.*?const uint64_t seen = server_->atomic_snapshot\(\);\s*if \(__builtin_expect\(ticket <= seen, true\)\) return;',
     'unless M is there already'),
    ('src/cmd/atomics_glue.inc', r'if \(!item\.written\) shard\.read_until_seen\(false, item\.hash, ticket, origin_conn_id\);', 'a unit within one shard notes what it has only read'),
    ('src/store/flatstore_atomic.inc', r'(?s)bool strict_note_unseen\(.*?if \(conn && !marks->looks\.note\(conn, hash, ticket, seen\)\) return false;', 'and for whom, or not at all'),
    ('src/store/flatstore_atomic.inc', r'(?s)#if TOMO_STRICT_BUILD.{0,120}?if \(const uint64_t look = atomic_look\(atomic_read_origin_conn_id_, hash\);\s*__builtin_expect\(look > snapshot, false\)\)\s*order::resolved_above = snapshot = look;',
     'the next read of the connection looks there at least'),
    ('src/cmd/atomics_glue.inc', r'(?s)uint32_t xshard_cleanup_shard_at\(.*?store\.strict_forget_seen\(cleanup_cutoff\);', 'the list forgets by M'),
    ('src/store/flatstore_atomic.inc', r'return atomic_key_reserved\(hash, key\) \|\| atomic_read_kept\(hash\);', 'a write to a key on the list makes a version'),
    ('src/store/flatstore_atomic.inc', r'(?s)const bool reserved = atomic_read_kept\(hash\) \|\| atomic_has_script_intent\(hash, key\);\s*#if TOMO_STRICT_BUILD\s*if \(reserved\) return false;',
     'and changes none in place'),
    ('src/store/flatstore_impl.h', r'if \(strict_expiry_pinned\(hash\) \|\| atomic_read_kept\(hash\)\) return false;', 'the memory limit leaves such a key alone'),
    ('src/cmd/txn_group.inc', r'!txn_ticket_decided\(\*state\.server, state\.group_attempt\(\)->arrived\[shard\.id\(\)\],\s*epoch\)', 'a unit reads when M covers the versions of its keys'),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--show', action='store_true')
    parser.add_argument('--all', action='store_true')
    args = parser.parse_args()
    failures = 0

    def report(label, result, breaks):
        nonlocal failures
        states, found = result
        good = (found is not None and not found[0].startswith('INCOMPLETE')) if breaks else found is None
        failures += not good
        text = 'broken as it must be: ' + found[0] if breaks and good else 'an order for every run' if good else \
            'WRONG: ' + (found[0] if found else 'the removal breaks nothing')
        print('%s %-62s %8d states, %s' % ('PASS' if good else 'FAIL', label, states, text), flush=True)
        if found and (args.show or not good):
            for step in found[1]: print('       ' + step)

    for label, kinds, more in CASES:
        if len(kinds) == 5 and 'back' in kinds and not args.all: continue
        report(label, seen_model(kinds, **more), False)
    for rule, case in REMOVALS:
        label, kinds, more = CASES[case]
        report('  without "%s": %s' % (rule, label), seen_model(kinds, (rule,), **more), True)
    for path, pattern, what in SOURCES:
        # Where a line breaks is the formatter's business.
        good = bool(re.search(re.sub(r'\\s[*+]| ', '', pattern), re.sub(r'\s+', '', (ROOT / path).read_text())))
        failures += not good
        print('%s source: %s (%s)' % ('PASS' if good else 'FAIL', what, path))
    print('strict_seen_model: %d failed checks' % failures)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
