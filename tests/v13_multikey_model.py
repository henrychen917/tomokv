#!/usr/bin/env python3
"""Every order of steps of the rules in docs/design/multi-key-commands.md, for small sizes. python3 -B, no server.

Who goes first (rules A1 to A8 of the note, not built yet) and one unit per worker (U1). How much may be
open is in v13_window_model.cc. Two kinds:

  group  a blind MSET. Its worker stamps it with an age when it admits it. Each owner installs its
         part, one slice (the keys of one shard) after the other, and may pause between two slices.
         A slice that has to wait leaves a mark. When every slice is installed the group is decided.
         Nobody sees it before.
  unit   EXEC, script, DEL, MSETNX, FLUSH: it reads its keys and then writes them. It leaves a
         mark at each owner, gets its age when all marks are there, collects a grant per owner, and
         with all of them ("complete") reads, writes and is decided.

A decided group or unit comes again as a new, youngest one, as often as the schedule wants: the
flow never ends. All claims exclude each other here; read claims share in the server (less waiting).

Checked over all reachable states:
  WRONG   a decision changes a key that a unit has read and not yet answered for. (Everything takes
          effect at its decision, so without this the order of the decisions explains every result.)
  STUCK   somebody is unfinished and no owner has a step left.
  STARVE  somebody can stay unfinished for ever although every step that stays possible is taken
          sooner or later (a strongly connected set of states, weakly fair to every owner's steps).

A run that hits the state limit is INCOMPLETE and fails. Each rule is then taken out in turn: at
least one scenario has to fail without it.
"""
import itertools
import sys

LIMIT = 1_500_000

# name: ([slices of each group], [keys of each unit]). A key is (owner, shard on that owner).
a, b, c, a2 = (0, 0), (1, 0), (2, 0), (0, 1)
SCENARIOS = {
    'ring of units': ([], [(a, b), (b, c), (c, a)]),
    'group begins elsewhere': ([(a, c), (b, c), (a, b)], [(a, b)]),
    'whole keyspace': ([(a, b), (b, c)], [(a, b, c)]),
    'two shards, one worker': ([(a, a2, b)], [(a2, b), (a, b)]),
    'one group, two units': ([(a, b)], [(a, b), (a, b)]),
}
LONG = {  # with --long, all rules only: some minutes
    'two groups, two units': ([(a, b), (a, b)], [(a, b), (a, b)]),
    'ring of units, a group': ([(a, b, c)], [(a, b), (b, c), (c, a)]),
    'two shards, two groups': ([(a, a2, b), (a2, b)], [(a2, b), (a, b)]),
    'whole keyspace, a unit': ([(a, b), (b, c)], [(a, b, c), (b, c)]),
}
RULES = {
    'A1': 'a younger group waits at an older mark',
    'A2': 'an older group passes, and takes back the incomplete grant that it passes',
    'A3': 'the age is drawn after the last mark, above every group that was there before',
    'A4': 'no grant while an undecided group has a key',
    'A5': 'a complete set of grants cannot be taken back',
    'A6': 'an older unit takes an incomplete grant back',
    'A7': 'a unit gets no grant past an older one that waits',
    'A8': 'a group that has to wait leaves a mark, and units that come later go behind it',
    'U1': 'after a pause a unit looks at the marks again',
}


class Order:
    """State: (order, groups, units). order lists the live ids, oldest first; ids of units follow
    those of groups. A group is None or (slices done, slices looked at, slices waiting), masks.
    A unit is None or (arrived, aged, granted, done, seen); the first four are masks of owners
    (aged is 0 or 1), seen is a mask of groups."""

    def __init__(self, scenario, without=None):
        groups, units = {**SCENARIOS, **LONG}[scenario]
        self.without = without
        self.g = [[(k[0], k) for k in keys] for keys in groups]
        self.u = [{o: {k for k in keys if k[0] == o} for o in sorted({k[0] for k in keys})}
                  for keys in units]
        self.ng, self.nu = len(groups), len(units)
        self.full = [sum(1 << o for o in u) for u in self.u]
        self.start = ((), (None,) * self.ng, (None,) * self.nu)

    def having(self, groups, keys, part):
        """Groups with one of these keys installed and undecided (part 0) or waiting (part 2)."""
        return [i for i, g in enumerate(groups) if g and
                any(g[part] >> s & 1 and k in keys for s, (_, k) in enumerate(self.g[i]))]

    def steps(self, state):
        """Yields (label, fair, next state or None if WRONG)."""
        order, groups, units = state
        off = self.without
        rank = {e: n for n, e in enumerate(order)}

        def put(tup, i, value):
            return tup[:i] + (value,) + tup[i + 1:]

        def finish(e):
            return tuple(x for x in order if x != e)

        def disturbs(keys, me):
            """Would this decision change what another unit has read? A script reads with the grant and
            reads again after a new one, so every grant that is held counts as a read."""
            for j, v in enumerate(units):
                if v and j != me and any((v[2] | v[3]) >> o & 1 and ks & keys
                                         for o, ks in self.u[j].items()):
                    return True
            return False

        for i, g in enumerate(groups):
            slices = self.g[i]
            if g is None:
                yield ('admit', i), False, (order + (i,), put(groups, i, (0, 0, 0)), units)
                continue
            done, looked, waits = g
            if done == (1 << len(slices)) - 1:
                bad = disturbs({k for _, k in slices}, None)
                # A decided group is no longer "seen": it stands in nobody's way.
                left = tuple(v and v[:4] + (v[4] & ~(1 << i),) for v in units)
                yield ('decide', i), True, None if bad else (finish(i), put(groups, i, None), left)
                continue
            for s, (owner, key) in enumerate(slices):
                if done >> s & 1 or any(o == owner and not done >> q & 1
                                        for q, (o, _) in enumerate(slices[:s])):
                    continue
                marks, blocked = units, False
                if not (off == 'U1' and looked >> s & 1):
                    # Without U1 the whole unit is looked at once, before its first slice.
                    ahead = {k for q, (o, k) in enumerate(slices) if o == owner and
                             (q == s or off == 'U1')}
                    for j, v in enumerate(units):
                        if not v or not v[0] >> owner & 1 or not ahead & self.u[j].get(owner, set()):
                            continue
                        if v[2] == self.full[j] and off != 'A5':
                            blocked = True  # complete: it waits for nobody and is soon done
                        elif not v[1] and not v[4] >> i & 1:
                            blocked = True  # its age is about to come, and could be below ours
                        elif v[1] and rank[self.ng + j] < rank[i] and off != 'A1':
                            blocked = True
                        elif v[2] >> owner & 1:  # we pass
                            if off == 'A2':
                                blocked = True
                            else:
                                marks = put(marks, j, v[:2] + (v[2] & ~(1 << owner),) + v[3:])
                if blocked:
                    if not waits >> s & 1 and off != 'A8':
                        yield (('look', i, s), True,
                               (order, put(groups, i, (done, looked, waits | 1 << s)), units))
                    continue
                mine = sum(1 << q for q, (o, _) in enumerate(slices) if o == owner)
                yield (('look', i, s), True,
                       (order, put(groups, i, (done | 1 << s, looked | mine if off == 'U1' else 0,
                                               waits & ~(1 << s))), marks))

        for j, v in enumerate(units):
            me, keys = self.ng + j, self.u[j]
            if v is None:
                yield ('dispatch', j), False, (order + (me,), groups, put(units, j, (0, 0, 0, 0, 0)))
                continue
            arrived, aged, granted, done, seen = v
            for o in keys:
                if not arrived >> o & 1:
                    found = sum(1 << i for i in set(self.having(groups, keys[o], 0) +
                                                    self.having(groups, keys[o], 2)))
                    yield (('mark', j, o), True, (order, groups, put(
                        units, j, (arrived | 1 << o, aged, granted, done, seen | found))))
            if arrived == self.full[j] and not aged:
                after = max([rank[i] for i in range(self.ng) if seen >> i & 1] + [rank[me]])
                if off == 'A3':
                    after = rank[me]
                moved = [x for n, x in enumerate(order) if x != me and n <= after] + [me] + \
                        [x for n, x in enumerate(order) if x != me and n > after]
                yield (('age', j), True,
                       (tuple(moved), groups, put(units, j, (arrived, 1, granted, done, 0))))
            for o in keys:
                if granted == self.full[j] or granted >> o & 1 or not arrived >> o & 1:
                    continue
                if off != 'A4' and self.having(groups, keys[o], 0):
                    continue
                if off != 'A7' and any(not aged or rank[i] < rank[me]
                                       for i in self.having(groups, keys[o], 2)):
                    continue
                ready, others = True, units
                for q, w in enumerate(units):
                    if q == j or not w or not w[0] >> o & 1 or not keys[o] & self.u[q].get(o, set()):
                        continue
                    # Without an age it is the youngest of all.
                    older = w[1] and (not aged or rank[self.ng + q] < rank[me])
                    if w[2] == self.full[q] and off != 'A5':
                        ready = False
                    elif w[2] >> o & 1:
                        if older or not aged or off == 'A6':
                            ready = False
                        else:
                            others = put(others, q, w[:2] + (w[2] & ~(1 << o),) + w[3:])
                    elif older and off != 'A7':
                        ready = False
                if ready:
                    yield (('grant', j, o), True, (order, groups, put(
                        others, j, (arrived, aged, granted | 1 << o, done, seen))))
            if granted == self.full[j] or done:
                for o in keys:
                    if not done >> o & 1:
                        yield (('serve', j, o), True, (order, groups, put(
                            units, j, (arrived, aged, granted, done | 1 << o, seen))))
                if done == self.full[j]:
                    bad = disturbs(set().union(*keys.values()), j)
                    yield ('commit', j), True, None if bad else (finish(me), groups,
                                                                  put(units, j, None))

    def explore(self):
        """Returns (number of states, the first fault found, complete?)."""
        ids, edges, todo = {self.start: 0}, [], [self.start]
        for state in todo:
            out = []
            for label, fair, nxt in self.steps(state):
                if nxt is None:
                    return len(todo), {'WRONG'}, True
                if nxt not in ids:
                    ids[nxt] = len(todo)
                    todo.append(nxt)
                    if len(todo) > LIMIT:
                        return len(todo), set(), False
                out.append((label, fair, ids[nxt]))
            edges.append(out)
            if state[0] and not any(fair for _, fair, _ in out):
                return len(todo), {'STUCK'}, True
        for e in range(self.ng + self.nu):
            if self.starves(todo, edges, e):
                return len(todo), {'STARVE'}, True
        return len(todo), set(), True

    def starves(self, states, edges, e):
        """Is there a weakly fair set of states in which e stays unfinished for ever?"""
        end = ('decide', e) if e < self.ng else ('commit', e - self.ng)
        live = [e in s[0] for s in states]
        nxt = [[(lab, fair, t) for lab, fair, t in edges[s] if lab != end and live[t]]
               if live[s] else [] for s in range(len(states))]
        for comp in components(nxt, live):
            inside = set(comp)
            taken, always = set(), None
            for s in comp:
                here = set()
                for lab, fair, t in edges[s]:
                    if fair:
                        here.add(lab)
                        if lab != end and t in inside:
                            taken.add(lab)
                always = here if always is None else always & here
            if len(comp) > 1 and always <= taken:
                return True
        return False


def components(nxt, live):
    """Tarjan, without recursion."""
    index, low, on, stack, count = {}, {}, set(), [], itertools.count()
    for root in range(len(nxt)):
        if not live[root] or root in index:
            continue
        work = [(root, iter(nxt[root]))]
        index[root] = low[root] = next(count)
        stack.append(root)
        on.add(root)
        while work:
            s, it = work[-1]
            for _, _, t in it:
                if t not in index:
                    index[t] = low[t] = next(count)
                    stack.append(t)
                    on.add(t)
                    work.append((t, iter(nxt[t])))
                    break
                if t in on:
                    low[s] = min(low[s], index[t])
            else:
                work.pop()
                if work:
                    low[work[-1][0]] = min(low[work[-1][0]], low[s])
                if low[s] == index[s]:
                    comp = []
                    while True:
                        t = stack.pop()
                        on.discard(t)
                        comp.append(t)
                        if t == s:
                            break
                    yield comp


def main():
    bad = 0
    print('who goes first, one unit per worker')
    for without in [None] + list(RULES):
        broken = []
        for name in list(SCENARIOS) + (list(LONG) if '--long' in sys.argv and not without else []):
            n, faults, complete = Order(name, without).explore()
            if not complete:
                print(f'  INCOMPLETE {name} without {without} at {n} states')
                bad += 1
            if without is None:
                print(f'  {name}: {n} states, {" ".join(sorted(faults)) or "no fault"}')
                bad += bool(faults)
            elif faults:
                broken.append(f'{name}: {" ".join(sorted(faults))}')
        if without:
            print(f'  without {without} ({RULES[without]}): {"; ".join(broken) or "NO SCENARIO FAILS"}')
            bad += not broken
    print('OK' if not bad else f'{bad} PROBLEMS')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
