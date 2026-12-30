#!/usr/bin/env python3
"""Why a child of EXEC runs in the role its claims were taken for: every order of steps, small sizes.

PROOF.  An EXEC claims its keys on all shards at once (READ claims share a key, a WRITE claim shares
it with nobody).  Then each shard runs its part of the child, and the last part gives the claims back.
A part run as a reader waits while another EXEC holds a WRITE claim on the key, a part run as a writer
while another EXEC holds any claim on it.
1. Role = claim: the claims that a part would wait for are those that its own claim excludes.  While
   an EXEC holds its claims there are none, so none of its parts waits, and it ends and gives back.
   An EXEC without claims waits only for such EXECs.  So somebody always has a step.
2. Claim READ, role writer: two EXECs hold READ claims on the same key, each has a part that waits for
   the claim of the other, and claims are given back only at the end.  Neither ever goes on.
Claim WRITE, role reader loses nothing but parallel work.  So a role may be weaker than its claim and
never stronger.  The default engine claims WRITE for PFCOUNT, the strict one READ.
Assumption: claims are placed all or none (the engine wounds and repeats a placement that is not).
With one shard a single task claims and runs, so two EXECs never hold claims there side by side.
The source is checked below: what strict_command_writes takes out of the writers is no writer when it
runs.  Not proved: that the code does these steps; tests/exec_children.py --case together runs it."""
from pathlib import Path
import re
import sys

READ, WRITE = 'READ', 'WRITE'


def explore(units, shards, claim, role):
    """All reachable states of EXECs with one child over the same keys. (states, somebody waits for ever)"""
    everything = (1 << shards) - 1
    start = (None,) * units  # None: no claims yet; a number: the parts that ran; 'end'
    seen, todo, stuck = {start}, [start], False
    while todo:
        now = todo.pop()
        after = []
        for i, parts in enumerate(now):
            others = any(isinstance(p, int) for j, p in enumerate(now) if j != i)
            step = lambda value: after.append(now[:i] + (value,) + now[i + 1:])
            if parts is None and not (others and claim == WRITE): step(0)
            elif isinstance(parts, int) and not (others and WRITE in (claim, role)):
                for shard in range(shards):
                    ran = parts | 1 << shard
                    if ran != parts: step('end' if ran == everything else ran)
        stuck |= not after and any(p != 'end' for p in now)
        for state in after:
            if state not in seen: seen.add(state); todo.append(state)
    return len(seen), stuck


def source_rule():
    root = Path(__file__).resolve().parent.parent / 'src/cmd'
    claims = re.search(r'\nbool strict_command_writes\(.*?\n}', (root / 'multi.inc').read_text(), re.S).group(0)
    readers = re.findall(r'MultiVerb::V_(\w+)[^;]*return false;', claims)
    body = re.search(r'\nbool xshard_owner_mutation_phase\([^;{]*{(.*?)\n}', (root / 'scatter_engine.inc').read_text(), re.S).group(1)
    body = re.sub(r'//.*|#.*', '', body).replace('&&', ' and ').replace('||', ' or ')
    body = ' '.join(re.sub(r'!(?!=)', ' not ', re.sub(r'Kind::(\w+)', r"'\1'", body)).split())

    def writes(kind, two_hop, child=True):
        class state: atomic_write = atomic_apply = atomic_pop = script_resume_post = False; phase = 1
        state.kind, state.two_hop, state.multi_child = kind, two_hop, child
        class spec: flags = 1
        class op: pass
        op.spec = spec
        class CmdFlags: Write = SnapshotWrite = 1
        text = body.replace('op.spec->flags', 'spec.flags').replace('CmdFlags::', 'CmdFlags.')
        names = dict(state=state, spec=spec, CmdFlags=CmdFlags, true=True, false=False)
        for statement in filter(None, map(str.strip, text.split(';'))):
            rule = re.fullmatch(r'if \((.*)\) return (.*)|return (.*)', statement)
            if rule.group(3): return bool(eval(rule.group(3), names))
            if eval(rule.group(1), names): return bool(eval(rule.group(2), names))
    # PFCOUNT, and a SORT without STORE, which has several stages.
    roles = dict(pfcount=writes('Pfcount', False), sort=writes('Sort', True), mset=writes('Mset', False))
    return sorted(readers) == ['pfcount', 'sort'] and roles == dict(pfcount=False, sort=False, mset=True), readers, roles


def main():
    bad = 0

    def check(label, good, *detail):
        nonlocal bad
        bad += not good
        print('ok  ' if good else 'FAIL', label, *detail)
    for units in (1, 2, 3, 4):
        for shards in (1, 2, 3):
            for claim, role in ((READ, READ), (WRITE, WRITE), (WRITE, READ), (READ, WRITE)):
                count, stuck = explore(units, shards, claim, role)
                wrong = claim == READ and role == WRITE and units > 1
                check('%d EXECs, %d shards, claim %s, runs as %s: %s' % (units, shards, claim, role, 'waits for ever' if wrong else 'everybody ends'),
                      stuck == wrong, '(%d states)' % count)
    check('the source runs no reader as a writer', *source_rule())
    return bool(bad)


if __name__ == '__main__':
    sys.exit(main())
