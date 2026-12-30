#!/usr/bin/env python3
"""When may the first client with CLIENT TRACKING be told OK? Every order of the steps, in a small model.

Two keys with an owner each, one connection that writes both keys in units, and a client that switches tracking on, reads
and keeps both keys, goes, and comes a second time. An owner reports a change if its own copy of the setting (the mask) says
so when it makes the change. A unit is over when both keys are changed. It is shown later, and then the client is told
of what was reported. The client must never keep a value that is replaced without a word.

The rule: when all owners report, the fence is raised for this period. The worker of the writer then notes the
units that are under way, and says "none left" for this period when they are over and shown. Then the client gets its OK.
Each part of the rule is left out once, and then a value stays old.
"""
import sys

UNITS, PERIODS = 3, 2


def successors(state, leave_out):
    """conf: the number of the setting, odd while the client tracks. masks: the setting that each owner has.
    units: for each (posted, changed keys, reported keys, shown). noted: (period, units). left: the period without any left.
    client: what it does next, and for each key the unit whose value it keeps, or None."""
    conf, masks, fence, units, noted, left, (step, kept) = state
    for k in (0, 1):
        if masks[k] != conf:
            yield conf, tuple(conf if i == k else m for i, m in enumerate(masks)), fence, units, noted, left, (step, kept)
    if conf % 2 and fence != conf and (masks == (conf, conf) or 'fence' in leave_out):
        yield conf, masks, conf, units, noted, left, (step, kept)
    if fence == conf and conf % 2 and noted[0] != conf:
        yield conf, masks, fence, units, (conf, frozenset(i for i, u in enumerate(units) if u[0])), left, (step, kept)
    if noted[0] == conf and conf % 2 and left != conf and all(
            units[i][3] or ('shown' in leave_out and units[i][1] == (1, 1)) for i in noted[1]):
        yield conf, masks, fence, units, noted, conf, (step, kept)
    for i, (posted, changed, reported, shown) in enumerate(units):
        def unit(*new):
            return units[:i] + (new,) + units[i + 1:]
        if not posted:
            if not i or units[i - 1][0]:
                yield conf, masks, fence, unit(1, changed, reported, 0), noted, left, (step, kept)
            continue
        for k in (0, 1):
            # The units of one connection keep their order on each key.
            if not changed[k] and (not i or units[i - 1][1][k]):
                yield (conf, masks, fence, unit(1, tuple(1 if j == k else c for j, c in enumerate(changed)),
                                                tuple(masks[k] % 2 if j == k else r for j, r in enumerate(reported)), 0),
                       noted, left, (step, kept))
        if changed == (1, 1) and not shown and (not i or units[i - 1][3]):
            told = tuple(None if reported[k] else kept[k] for k in (0, 1))
            yield conf, masks, fence, unit(1, changed, reported, 1), noted, left, (step, told)
    current = sum(u[3] for u in units)
    if step == 'on':
        yield conf + 1, masks, fence, units, noted, left, ('ok', kept)
    elif step == 'ok':
        said = left == conf or ('period' in leave_out and left) or ('wait' in leave_out and masks == (conf, conf))
        if said:
            yield conf, masks, fence, units, noted, left, (0, kept)
    elif step in (0, 1):
        yield (conf, masks, fence, units, noted, left,
               (step + 1, tuple(current if k == step else v for k, v in enumerate(kept))))
    elif step == 2:
        yield conf + 1, masks, fence, units, noted, left, ('on' if conf + 1 < 2 * PERIODS else 'gone', (None, None))


def explore(leave_out=()):
    """The number of states, whether some value stays old, and whether the client can always reach its end."""
    start = (0, (0, 0), 0, ((0, (0, 0), (0, 0), 0),) * UNITS, (0, frozenset()), 0, ('on', (None, None)))
    seen, todo, old, before = {start}, [start], False, {}
    ends = []
    while todo:
        state = todo.pop()
        units, kept = state[3], state[6][1]
        current = sum(u[3] for u in units)
        old |= any(v is not None and v != current for v in kept)
        following = list(successors(state, leave_out))
        if not following:
            ends.append(state)
        for new in following:
            before.setdefault(new, []).append(state)
            if new not in seen:
                seen.add(new)
                todo.append(new)
    good = {s for s in ends if s[6][0] == 'gone'}
    todo = list(good)
    while todo:
        for state in before.get(todo.pop(), ()):
            if state not in good:
                good.add(state)
                todo.append(state)
    return len(seen), old, len(good) == len(seen)


def main():
    states, old, ends = explore()
    print(f'the rule: {states} states, {"a value stays old" if old else "no value stays old"}, '
          f'{"everybody comes to an end" if ends else "somebody waits for ever"}')
    failed = old or not ends
    for part, what in (('wait', 'OK as soon as all owners report'), ('fence', 'notes before all owners report'),
                       ('shown', 'the units need only be over'), ('period', '"none left" from an earlier period counts')):
        states, old, _ = explore((part,))
        print(f'without {part} ({what}): {states} states, {"a value stays old" if old else "NOT FOUND"}')
        failed |= not old
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
