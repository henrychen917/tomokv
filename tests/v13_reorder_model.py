#!/usr/bin/env python3
"""Who has to wait for a read that its owner holds back (--reorder 1): every order of steps, small sizes.

docs/design/long-reads.md. One connection sends up to three commands on two keys. Its worker parses
them in order and posts each to the owners of its keys, over one queue per owner. An owner takes the head
of its queue. It may hold a long read back, and serves what it holds at any later time, oldest first. A
follower that names the key of a held read runs behind it, or, if it is a long read too, is held behind it.
Meanwhile another connection commits MSETs over
both keys, and old versions are cleaned up, key by key, as far as the registered readers allow.

Kept, at every step of every order:
  same key      two commands of the connection on one key take effect in the order sent: a later read is
                never older than an earlier one, a read sees the connection's own earlier writes of that
                key and none of its later ones
  no way back   if one read has seen an MSET, no later read of the connection misses it (its cuts are taken
                in program order)
  one instant   an MGET never sees half of an MSET
  progress      no state without a next step before every command is answered

With --atomic 0 there are no cuts: a read sees what is there when it runs, and only "same key" is promised.

Not needed, and shown so by leaving it out: a wait in the parser, a registration for a read that finds
nothing in flight before it, and, with cuts, the order in which held reads begin. Taking out a rule that is
needed must break one of the four (CONTROLS).
The conditions are compared with the sources first, so that model and code cannot drift apart.

usage: v13_reorder_model.py [--full]     (--full: programs of three commands with every placement)
"""
import itertools
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
A, B = 0, 1

# --- commands of the connection -----------------------------------------------------------------------------
LONG, GET, SET, MGET, MSET = 'LPOS', 'GET', 'SET', 'MGET', 'MSET'


def keys(op):
    return (A, B) if op[0] in (MGET, MSET) else (op[1],)


def writes(op):
    return op[0] in (SET, MSET)


class Rules:
    """What the engine does. Every field is one rule that a control can take out."""
    force = True        # a follower that names the key of a held read runs behind it
    queue = True        # but a long read is held behind it, and nothing has to begin for it
    fifo = True         # held reads begin in the order they came
    atomic = True       # --atomic 1, the default
    register = True     # a read that finds something in flight registers its cut
    keep_cut = True     # a held read keeps the cut that it got from the parser
    first = False       # the first read registers too (what --reorder 1 did)
    parser_wait = False  # a command over several keys waits in the parser for unfinished reads (what it did)
    parts_alone = True  # a part of a command over several owners names its own keys only


# --- one state ----------------------------------------------------------------------------------------------
# program counter, commit number, versions per key, per-op records, queues, holds, retired, cleanup is a step.
# versions[k]: tuple of (commit, writer): commit 0 = the value before everything; writer 'c<i>' = own op i.
# An own write is visible to its connection at any cut, as in the engine (the origin of a version).
def explore(program, place, commits, rules, limit=400000):
    n = len(program)
    start = (0, 0, (((0, 'old'),), ((0, 'old'),)), (None,) * n, (None,) * n, ((), ()), ((), ()), 0, (False,) * n)
    seen, stack = {start}, [start]
    while stack:
        state = stack.pop()
        moves = steps(state, program, place, commits, rules)
        if not moves and state[7] < n:
            return f'stuck: {state}', len(seen)
        for new in moves:
            wrong = check(new, program, rules.atomic)
            if wrong:
                return wrong, len(seen)
            if new not in seen:
                if len(seen) >= limit:
                    return 'INCOMPLETE', len(seen)
                seen.add(new)
                stack.append(new)
    return None, len(seen)


def visible(versions, cut, own):
    """The newest version within the cut, or of an own write. If the cut is older than everything that is
    left, the oldest that is left: cleanup keeps what the oldest registered reader needs."""
    best = None
    for i, (commit, writer) in enumerate(versions):
        if commit <= cut or writer[0] == 'c':
            best = i
    return versions[0 if best is None else best]


def steps(state, program, place, commits, rules):
    pc, commit, store, cuts, answers, queues, holds, retired, registered = state
    n, out = len(program), []
    done = lambda i: answers[i] is not None and len(answers[i]) == len(keys(program[i]))

    # 1. the parser takes the next command, in order
    if pc < n:
        op = program[pc]
        in_flight = pc > retired
        wait = rules.parser_wait and len(keys(op)) > 1 and any(
            program[i][0] in (LONG, GET) and not done(i) for i in range(retired, pc))
        if not wait:
            reader = not writes(op)
            reg = list(registered)
            # An MGET always registers the cut of its snapshot. A single read registers behind something.
            reg[pc] = reader and (op[0] == MGET or (rules.register and in_flight) or rules.first)
            q = [list(queues[0]), list(queues[1])]
            for owner in sorted({place[k] for k in keys(op)}):
                q[owner].append(pc)
            c = list(cuts)
            c[pc] = commit if reader else None
            out.append((pc + 1, commit, store, tuple(c), answers, (tuple(q[0]), tuple(q[1])), holds, retired, tuple(reg)))

    def run(i, owner, q, h):
        """Command i (its part here) takes effect at this owner."""
        op, s, ans = program[i], [list(store[0]), list(store[1])], dict(answers[i] or ())
        for k in keys(op):
            if place[k] != owner:
                continue
            if writes(op):
                s[k].append((commit, f'c{i}'))
                ans[k] = 'done'
            else:
                cut = cuts[i] if rules.atomic and (rules.keep_cut or op[0] != LONG) else commit
                ans[k] = visible(s[k], cut, i)
        a = list(answers)
        a[i] = tuple(sorted(ans.items()))
        return (pc, commit, (tuple(s[0]), tuple(s[1])), cuts, tuple(a), q, h, retired, registered)

    for owner in (0, 1):
        # 2. an owner takes the head of its queue
        if queues[owner]:
            i = queues[owner][0]
            op = program[i]
            named = [k for k in keys(op) if place[k] == owner] if rules.parts_alone else keys(op)
            behind = [j for j in holds[owner] if j < i and program[j][1] in named]
            rest = tuple(queues[o] if o != owner else queues[o][1:] for o in (0, 1))
            if behind and rules.force:
                h = tuple(holds[o] if o != owner else tuple(x for x in holds[o] if x != behind[0]) for o in (0, 1))
                out.append(run(behind[0], owner, queues, h))  # the head stays where it is
                if op[0] == LONG and rules.queue:
                    h = tuple(holds[o] if o != owner else holds[o] + (i,) for o in (0, 1))
                    out.append((pc, commit, store, cuts, answers, rest, h, retired, registered))
            else:
                out.append(run(i, owner, rest, holds))
                if op[0] == LONG:  # or it is held back
                    h = tuple(holds[o] if o != owner else holds[o] + (i,) for o in (0, 1))
                    out.append((pc, commit, store, cuts, answers, rest, h, retired, registered))
        # 3. an owner serves what it holds
        for at in range(len(holds[owner]) if not rules.fifo else min(1, len(holds[owner]))):
            h = tuple(holds[o] if o != owner else holds[o][:at] + holds[o][at + 1:] for o in (0, 1))
            out.append(run(holds[owner][at], owner, queues, h))

    # 4. another connection commits an MSET over both keys
    if commit < commits:
        s = tuple(tuple(v) + ((commit + 1, f'g{commit + 1}'),) for v in store)
        out.append((pc, commit + 1, s, cuts, answers, queues, holds, retired, registered))

    # 5. cleanup of one key: what no registered reader needs goes, whoever else is still under way
    floor = min([cuts[i] for i in range(retired, pc) if registered[i]] + [commit])
    for k in (A, B):
        v = store[k]
        last = max([i for i, (c, _) in enumerate(v) if c <= floor], default=0)
        if last:
            s = tuple(v[last:] if x == k else store[x] for x in (0, 1))
            out.append((pc, commit, s, cuts, answers, queues, holds, retired, registered))

    # 6. answers leave in the order of the commands. A registration ends with the answer of its command.
    if retired < pc and done(retired):
        out.append((pc, commit, store, cuts, answers, queues, holds, retired + 1, registered))
    return out


def order(version):
    """Place of a version in the history of its key as far as the other connection wrote it."""
    commit, writer = version
    return commit


def check(state, program, atomic=True):
    answers = state[4]
    reads = {}
    for i, op in enumerate(program):
        if answers[i] is None or writes(op):
            continue
        got = dict(answers[i])
        reads[i] = got
        if atomic and op[0] == MGET and len(got) == 2:
            own = {j for j in range(i) if writes(program[j])}
            if not own and order(got[A]) != order(got[B]):
                return f'half of an MSET: {program} {answers}'
    for i, first in reads.items():
        for k, version in first.items():
            # own writes of this key
            for j, op in enumerate(program):
                if writes(op) and k in keys(op):
                    if j > i and version[1] == f'c{j}':
                        return f'a read saw a later command of its own connection: {program} {answers}'
                    if j < i and answers[j] is not None and dict(answers[j]).get(k) and version[1] != f'c{j}' and \
                            not any(version[1] == f'c{m}' for m in range(j, i)) and order(version) == 0:
                        return f'a read missed its own earlier write: {program} {answers}'
        for j, second in reads.items():
            if j <= i:
                continue
            for k, version in first.items():
                for m, later in second.items():
                    if m == k and order(later) < order(version):
                        return f'the same key went back: {program} {answers}'
                    if atomic and m != k and order(later) < order(version) and later[1][0] != 'c' and version[1][0] == 'g':
                        return f'an MSET was seen and then missed: {program} {answers}'
    return None


# --- the sources --------------------------------------------------------------------------------------------
def sources():
    io = (ROOT / 'src/core/io_loop.h').read_text()
    held = (ROOT / 'src/core/reorder.cc').read_text()
    glue = (ROOT / 'src/cmd/atomics_glue.inc').read_text()
    parser = io[io.index('DispatchResult /* TOMO_TOOL_BIND parse_and_dispatch */'):io.index('Phase 8: notify each touched owner once')]
    dep = held[held.index('unsigned ExLoop::held_dependency('):held.index('bool ExLoop::force_held_head(')]
    ties = {
        'the parser asks nothing about reordering': 'cfg().reorder' not in parser,
        'a read behind something in flight registers, the first one does not':
            re.search(r'false\)\s*&&\s*\(rob\.in_flight\(\) != 0 \|\|\s*\(spec->flags & CmdFlags::YieldEligible\)\)\)', parser)
            and 'if (!pass_hold && id != flush) begin_hold(id);' in parser,
        'the cut is taken in the parser': 'op->set_read_cut(pass_read_cut);' in parser,
        'the owner takes the oldest held read with the same key first':
            'for (unsigned at = first; at != r7::kHeldNil; at = held.queue[at].client_next)' in dep
            and 'if (older.op_id >= task.op_id) continue;' in dep and 'key_eq(named)' in dep and 'xshard_tasks_share_key' in dep,
        'a read that is set aside as well waits in the same queue, and runs behind them if there is no room':
            'if (queue && !task.scatter && held_aside(op)) return r7::kHeldNil;' in dep
            and 'if (held_aside(op) && held.make_room())' in held and re.search(r'held_dependency\(task,\s*reason,\s*false\)', held),
        'who may touch any key runs behind all': 'if (!part && !keys.key_count) return first;' in dep,
        'a registration ends when its commands are answered': 'const auto done = [&](uint16_t end)' in glue,
    }
    for what, ok in ties.items():
        print(('ok   ' if ok else 'FAIL ') + 'source: ' + what)
    return all(ties.values())


def programs(size):
    ops = [(LONG, A), (LONG, B), (GET, A), (GET, B), (SET, A), (SET, B), (MGET,), (MSET,)]
    for p in itertools.product(ops, repeat=size):
        if any(op[0] == LONG for op in p):
            yield p


def run_all(rules, sizes, commits=2, stop=True):
    states = count = 0
    for size in sizes:
        for program in programs(size):
            for place in ((0, 0), (0, 1)):
                wrong, seen = explore(program, place, commits, rules)
                states += seen
                count += 1
                if wrong and stop:
                    return wrong, count, states
    return None, count, states


def variant(**changes):
    rules = Rules()
    for name, value in changes.items():
        assert hasattr(rules, name)
        setattr(rules, name, value)
    return rules


CONTROLS = {
    'a follower passes the held read of its key': dict(force=False),
    'reads behind something in flight do not register': dict(register=False),
    'a held read takes a new cut when it runs': dict(keep_cut=False),
    '--atomic 0 and held reads begin in any order': dict(atomic=False, fifo=False),
}
OLD_RULES = {
    'with the wait in the parser': dict(parser_wait=True),
    'with a registration for the first read': dict(first=True),
    'a part compares the keys of all parts': dict(parts_alone=False),
    'a long read makes the held read of its key begin': dict(queue=False),
    'held reads begin in any order': dict(fifo=False),
}


def main():
    full = '--full' in sys.argv
    good = sources()
    sizes = (1, 2, 3)
    if not full:
        # every program of two commands, and those of three that begin with the long read
        global programs
        every = programs
        programs = lambda size: (p for p in every(size) if size < 3 or p[0] == (LONG, A))
    wrong, count, states = run_all(Rules(), sizes)
    print(('FAIL ' if wrong else 'ok   ') + f'the engine: {count} programs and placements, {states} states' + (f': {wrong}' if wrong else ''))
    good &= not wrong
    wrong, count, states = run_all(variant(atomic=False), (1, 2, 3))
    print(('FAIL ' if wrong else 'ok   ') + f'the engine with --atomic 0: {count} programs and placements, {states} states' + (f': {wrong}' if wrong else ''))
    good &= not wrong
    for name, change in OLD_RULES.items():
        wrong, count, states = run_all(variant(**change), (1, 2))
        print(('FAIL ' if wrong else 'ok   ') + f'no difference: {name} ({count} programs, {states} states)' + (f': {wrong}' if wrong else ''))
        good &= not wrong
    for name, change in CONTROLS.items():
        wrong, count, states = run_all(variant(**change), (2, 3) if full else (2, 3))
        bad = wrong and wrong != 'INCOMPLETE'
        print(('ok   ' if bad else 'FAIL ') + f'control: {name}: ' + (wrong or 'nothing broke'))
        good &= bool(bad)
    return 0 if good else 1


if __name__ == '__main__':
    sys.exit(main())
