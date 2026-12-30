#!/usr/bin/env python3
"""Every order of steps around an EXEC that edits its values in place (docs/design/versions.md).

One client writes z on shard B and then sends the unit U, which writes x and y on shard A. Beside
them run: a script S that reads x and y in one call on A; a reader R over both shards that arrives
at each owner, takes its cut once it has arrived at both, and reads later; a script V that pins x,
works elsewhere and applies x + 10 if x did not change; and a foreign reader L that reads x and
then y from another worker without asking the owner.

The rules under which U may skip its private versions are read out of multi_runs_in_place in
src/cmd/multi.inc: a rule whose text is gone is gone from the model too, and the search then finds
the order that breaks it. The controls take out one rule at a time; each must be found."""
from collections import deque
from pathlib import Path
import sys
from typing import NamedTuple

SOURCE = Path(__file__).resolve().parent.parent / 'src/cmd/multi.inc'
# rule -> (source texts that carry it, what it says)
RULES = {
    'one_call': ('command.finished.load', 'all of the unit runs in one call of one owner'),
    'one_shard': ('state.shards.size() != 1', 'the unit has one owner'),
    'no_refusal': ('state.aof_group', 'shard.watch_write_settled(', 'nothing can refuse the unit after its first write'),
    'kept_or_pinned': ('store.atomic_needs_version(hash, key)', 'nobody needs the old value'),
    'no_foreign_reader': ('store.read_local_enabled()', 'only the owner reads the values'),
}


class S(NamedTuple):
    u: int = 0            # 0 z not written, 1 z written, 2 x written, 3 y written, 4 decided
    mode: str = ''        # 'place' or 'version', chosen before the first write
    refused: bool = False
    clock: int = 1
    base: tuple = (0, 0, 0)    # x, y, z
    vers: tuple = ((), (), ())  # (epoch, value), oldest first
    priv: tuple = ()           # private values of U in version mode
    r: tuple = (0, 0, 0)       # arrived at A, arrived at B, cut
    rx: int = -1
    rz: int = -1
    s: tuple = ()
    v: tuple = ()              # (value pinned, epoch pinned)
    vdone: str = ''
    l: tuple = ()


def value(s, k, cut=None):
    out = s.base[k]
    for epoch, val in s.vers[k]:
        if cut is None or epoch <= cut: out = val
    return out


def put(t, k, val):
    return t[:k] + (val,) + t[k + 1:]


def write(s, k, val, versioned):
    if versioned or s.vers[k]:
        return s._replace(clock=s.clock + 1, vers=put(s.vers, k, s.vers[k] + ((s.clock + 1, val),)))
    return s._replace(base=put(s.base, k, val))


def steps(s, rules, refusable, local):
    inside = s.u in (2, 3)
    a_free = not inside or 'one_call' not in rules or 'one_shard' not in rules
    kept_b = s.r[1] and s.rz < 0
    if s.u == 0:
        yield 'client writes z', write(s, 2, 1, kept_b)._replace(u=1)
    elif s.u == 1:
        needs = (s.r[0] and s.rx < 0) or (s.v and not s.vdone) or s.vers[0] or s.vers[1]
        place = not ((needs and 'kept_or_pinned' in rules) or (refusable and 'no_refusal' in rules) or
                     (local and 'no_foreign_reader' in rules))
        if place:
            yield 'U writes x in place', s._replace(u=2, mode='place', base=put(s.base, 0, value(s, 0) + 1))
        else:
            yield 'U writes x privately', s._replace(u=2, mode='version', priv=(value(s, 0) + 1,))
    elif s.u == 2:
        if s.mode == 'place': yield 'U writes y in place', s._replace(u=3, base=put(s.base, 1, 1))
        else: yield 'U writes y privately', s._replace(u=3, priv=s.priv + (1,))
    elif s.u == 3:
        if refusable: yield 'U is refused', s._replace(u=4, refused=True, priv=())
        if s.mode == 'place': yield 'U commits', s._replace(u=4)
        else:
            e = s.clock + 1
            yield 'U commits', s._replace(u=4, clock=e, priv=(), vers=(
                s.vers[0] + ((e, s.priv[0]),), s.vers[1] + ((e, s.priv[1]),), s.vers[2]))
    if a_free and not s.s: yield 'S reads x and y', s._replace(s=(value(s, 0), value(s, 1)))
    if a_free and not s.r[0]: yield 'R arrives at A', s._replace(r=(1, s.r[1], 0))
    if not s.r[1]: yield 'R arrives at B', s._replace(r=(s.r[0], 1, 0))
    if s.r[0] and s.r[1] and not s.r[2]: yield 'R takes its cut', s._replace(r=(1, 1, s.clock))
    if s.r[2] and s.rx < 0 and a_free: yield 'R reads x', s._replace(rx=value(s, 0, s.r[2]))
    if s.r[2] and s.rz < 0: yield 'R reads z', s._replace(rz=value(s, 2, s.r[2]))
    # V holds its pin until it is done, so U sees it and leaves a version behind.
    if a_free and not s.v:
        yield 'V pins x', s._replace(v=(value(s, 0), s.vers[0][-1][0] if s.vers[0] else 0))
    if a_free and s.v and not s.vdone:
        if (s.vers[0][-1][0] if s.vers[0] else 0) != s.v[1]: yield 'V gives up', s._replace(vdone='no')
        else: yield 'V applies x', write(s, 0, s.v[0] + 10, True)._replace(vdone='yes')
    if local and len(s.l) < 2: yield 'L reads ' + 'xy'[len(s.l)], s._replace(l=s.l + (value(s, len(s.l)),))


def wrong(s):
    if s.s and s.s[0] % 10 != s.s[1]: return 'a script saw half of the unit'
    if s.rx >= 0 and s.rz == 0 and s.rx % 10: return 'a reader over two shards saw the unit, not the write before it'
    if len(s.l) == 2 and s.l[0] % 10 and not s.l[1]: return 'a foreign reader saw half of the unit'
    if s.u == 4 and s.refused and (value(s, 0) % 10 or value(s, 1)): return 'a refused unit left a write behind'
    if s.u == 4 and not s.refused:
        if value(s, 0) != 1 + 10 * (s.vdone == 'yes') or value(s, 1) != 1: return 'a write was lost'
    return None


def search(rules, refusable, local):
    start = S()
    seen, queue = {start: None}, deque([start])
    while queue:
        s = queue.popleft()
        bad = wrong(s)
        if bad:
            path = []
            while seen[s]: name, s = seen[s]; path.append(name)
            return bad, path[::-1], len(seen)
        for name, t in steps(s, rules, refusable, local):
            if t not in seen:
                seen[t] = (name, s)
                queue.append(t)
    return None, [], len(seen)


def explore(rules):
    states = 0
    for refusable in (False, True):
        for local in (False, True):
            bad, path, n = search(rules, refusable, local)
            states += n
            if bad: return bad, path, states
    return None, [], states


def main():
    text = SOURCE.read_text()
    begin = text.index('bool multi_runs_in_place(')
    body = text[begin:text.index('\n}\n', begin)]
    code = '\n'.join(line.split('//')[0] for line in body.splitlines())
    rules = {name for name, (*tokens, _) in RULES.items() if all(token in code for token in tokens)}
    for name in sorted(set(RULES) - rules): print('not in the source:', name)
    bad, path, states = explore(rules)
    print(f'as in the source: {states} states,', bad or 'nothing wrong', '; '.join(path))
    failed = bool(bad) or rules != set(RULES)
    for name, (*_, says) in RULES.items():
        bad, path, _ = explore(set(RULES) - {name})
        print(f'without "{says}":', (bad + ': ' + '; '.join(path)) if bad else 'NOT FOUND')
        failed |= not bad
    return failed


if __name__ == '__main__':
    sys.exit(main())
