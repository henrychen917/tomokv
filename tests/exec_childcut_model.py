#!/usr/bin/env python3
"""Why a child of EXEC has no read cut of its own: every order of steps, for small sizes.

PROOF.  State: for each EXEC its stage (prepared, claimed, committed, cleaned, destroyed), the cuts
that are registered, the number of commits.  Steps and who takes them:
  prepare   the IO worker; the EXEC may register a cut for one of its children (rule OWN broken)
  claim     the owners; two EXECs hold no key together, so at most one is between claim and commit
  read      the owners; the child reads by its own cut if it has one, else the newest committed state
  commit    the owners; the EXEC's versions get the next ticket.  An EXEC's own cut is over here
  clean     the owner; versions of ticket t go when every registered cut is above t (the floor)
  destroy   the IO worker; only an EXEC whose versions are clean; gives a child's cut back
1. Nothing wrong: between claim and commit no other EXEC commits, so "newest committed" is one state
   for all children of the EXEC.  A cut from `prepare` is older than the claims, and a commit between
   the two is seen by the children beside it and not by it.
2. Something right: with the rule nothing registered outlives `commit`.  So an EXEC that has committed
   has a step without waiting for anybody (clean, then destroy), and each step lowers the number of
   steps that are left.  Without the rule its own cut c <= t bars `clean`, and only `destroy`, which
   follows `clean`, gives the cut back: a circle of one EXEC with itself.
Assumptions: claims exclude each other (watch_reserve_*, execute_watch_phase); the EXEC's cut ends at
the last join, not at its end (snapshot_complete in multi_execute.inc).  The source is checked below:
no kind of command registers a cut under force_atomic, except a script, which is no child of EXEC.
Not proved: speed, and that the code does these steps; tests/exec_children.py runs the real server."""
from pathlib import Path
import re
import sys

FRESH, PREPARED, CLAIMED, COMMITTED, CLEAN, GONE = range(6)


def explore(units, own_cut):
    """All reachable states. Returns (states, child read an old state, somebody waits for ever)."""
    start = (0, tuple((FRESH, None, 0) for _ in range(units)))  # commits; (stage, child's cut, ticket)
    seen, todo, torn, stuck = {start}, [start], False, False
    while todo:
        commits, execs = todo.pop()
        after = []

        def step(i, unit, total=commits): after.append((total, execs[:i] + (unit,) + execs[i + 1:]))
        floor = min([cut for stage, cut, _ in execs if cut is not None], default=units + 1)
        claimed = any(stage == CLAIMED for stage, _, _ in execs)
        for i, (stage, cut, ticket) in enumerate(execs):
            if stage == FRESH: step(i, (PREPARED, commits if own_cut else None, 0))
            elif stage == PREPARED and not claimed: step(i, (CLAIMED, cut, 0))
            elif stage == CLAIMED:
                torn |= (commits if cut is None else cut) != commits  # its neighbours read `commits`
                step(i, (COMMITTED, cut, commits + 1), commits + 1)
            elif stage == COMMITTED and ticket <= floor: step(i, (CLEAN, cut, ticket))
            elif stage == CLEAN: step(i, (GONE, None, ticket))
        stuck |= not after and any(stage != GONE for stage, _, _ in execs)
        for state in after:
            if state not in seen: seen.add(state); todo.append(state)
    return len(seen), torn, stuck


def source_rule():
    """The kinds that would register a cut as a child: the condition of the source, evaluated."""
    text = (Path(__file__).resolve().parent.parent / 'src/cmd/scatter_engine.inc').read_text()

    def translate(rule):
        rule = re.sub(r'//.*|#.*', '', rule).replace('&&', ' and ').replace('||', ' or ')
        rule = re.sub(r'!(?!=)', ' not ', rule)
        return ' '.join(re.sub(r'Kind::(\w+)', r"'\1'", rule).split())

    def expression(name):
        return translate(re.search(r'const bool %s =(.*?);' % name, text, re.S).group(1))

    # A multi-key pop claims its keys instead of taking a fan-out snapshot, even outside EXEC.
    pop = translate(re.search(r'bool is_atomic_pop_kind\(Kind kind\)\s*\{\s*return (.*?);', text, re.S).group(1))
    assert expression('atomic_pop') == 'is_atomic_pop_kind(kind)'
    class SortOptions: deref = True
    names = dict(claim_first=False, strict_lean=False, tracking=True, read_fanout=True, key_count=1,
                 atomic_write=False, latest_msetnx=False, sort_options=SortOptions)

    def kinds(force_atomic):
        found = set()
        for kind in sorted(set(re.findall(r'Kind::(\w+)', text))):
            here = dict(names, kind=kind, force_atomic=force_atomic)
            here['atomic_pop'] = eval(pop, here)
            here['sort_deref_snapshot'] = eval(expression('sort_deref_snapshot'), here)
            if eval(expression('needs_snapshot'), here): found.add(kind)
        return found
    child, alone = kinds(True), kinds(False)
    return (child == {'Script'} and {'Pfcount', 'RandomKey', 'Mget', 'Sort'} <= alone
            and not alone.intersection({'Lmpop', 'Zmpop'})), sorted(child)


def main():
    bad = 0

    def check(label, good, detail):
        nonlocal bad
        bad += not good
        print('%s %s %s' % ('ok  ' if good else 'FAIL', label, detail))
    for units in (1, 2, 3, 4):
        count, torn, stuck = explore(units, False)
        check('%d EXECs, the rule kept: one state, everybody ends' % units, not torn and not stuck, '(%d states)' % count)
        count, torn, stuck = explore(units, True)
        check('%d EXECs, the rule broken: waits for ever%s' % (units, ' and reads an old state' if units > 1 else ''),
              stuck and torn == (units > 1), '(%d states)' % count)
    good, names = source_rule()
    check('the source registers no cut for a child', good, names)
    return bool(bad)


if __name__ == '__main__':
    sys.exit(main())
