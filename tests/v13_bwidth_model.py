#!/usr/bin/env python3
"""The width of a gather decides speed only (docs/design/worker-scheduling.md).

Every order of steps of two producers and one owner, for lanes of K slots and gathers of G commands. The producers
never run out of commands. The rules are those of src/core/fused_drain_budget.h and are looked up there first:
  end      a visit ends where its lane ended when the sweep began (Visit::capture)
  retire   slots are given back after their commands ran (inbox.retire_n after exec)
  close    a gather closes when it is full or nothing captured is left; it waits for nobody
Claims, for every G from 1 to 2K: commands of a lane run in order and once; who sees all lanes empty knows that all
that was posted has run; at most 2K commands of the other lane run between the posting of a command and its own run.
The bound does not contain G. Taking out any rule breaks a claim."""
import pathlib
import re
import sys

SOURCE = (pathlib.Path(__file__).resolve().parent.parent / 'src/core/fused_drain_budget.h').read_text()
for what, pattern in (('end', r's\.lanes\[p\]\.capture\(n\);'),
                      ('retire', r'const auto service = exec\(shares\.total\);.*?inbox\.retire_n\(lane, n\);'),
                      ('close', r'while \(shares\.total < rounds::\w+ && s\.has_work\(\)\);')):
    if not re.search(pattern, SOURCE, re.S):
        sys.exit(f'rule "{what}" is no longer in the source as the model has it')

LIMIT = 2_000_000


def run(k, g, without=None):
    """States: for each lane the waiting commands, oldest first, each as the number of commands of the other lane that
    ran since it was posted; the rest of the owner's sweep; the gather in hand. Returns (states, broken claim)."""
    start = (((), ()), None, ())
    seen, work, bound = {start}, [start], 2 * k
    while work:
        lanes, sweep, hand = work.pop()
        out = []
        kept = [sum(1 for p, _ in hand if p == lane) for lane in (0, 1)]  # taken, not given back
        if without == 'retire':
            if hand and not lanes[0] and not lanes[1]:
                return len(seen), 'all lanes empty, and a posted command has not run'
            kept = [0, 0]
        for p in (0, 1):
            if len(lanes[p]) + kept[p] < k:
                out.append((tuple(l + (0,) if i == p else l for i, l in enumerate(lanes)), sweep, hand))
        if sweep is None:
            if lanes[0] or lanes[1]:
                out.append((lanes, (len(lanes[0]), len(lanes[1])), hand))
        else:
            left = [len(l) if without == 'end' and s else s for l, s in zip(lanes, sweep)]
            p = 0 if left[0] else 1
            if left[p] and len(hand) < g:
                rest = tuple(l[1:] if i == p else l for i, l in enumerate(lanes))
                left[p] -= 1
                if without == 'end' and p == 0 and rest[0]:
                    left[0] = len(rest[0])
                out.append((rest, tuple(left), hand + ((p, lanes[p][0]),)))
            elif without == 'close' and len(hand) < g:
                pass  # waits until the gather is full
            else:  # the gather runs, then its slots are given back
                ages = [list(l) for l in lanes]
                todo = list(hand)
                while todo:
                    p, age = todo.pop(0)
                    if age > bound:
                        return len(seen), f'{age} commands of the other lane went first'
                    todo = [(q, a + (q != p)) for q, a in todo]
                    ages[1 - p] = [a + 1 for a in ages[1 - p]]
                done = not left[0] and not left[1]
                out.append((tuple(map(tuple, ages)), None if done else tuple(left), ()))
        # A producer may stop for ever: then the owner alone has to get on.
        if (lanes[0] or lanes[1] or hand) and not any(
                o[1] != sweep or o[2] != hand for o in out):
            return len(seen), 'commands wait and the owner has no step'
        for o in out:
            if max((a for l in o[0] for a in l), default=0) > bound:
                return len(seen), 'a waiting command was passed too often'
            if o not in seen:
                if len(seen) >= LIMIT:
                    return len(seen), 'INCOMPLETE'
                seen.add(o)
                work.append(o)
    return len(seen), None


bad = 0
for k in (1, 2, 3):
    for g in range(1, 2 * k + 1):
        n, broken = run(k, g)
        print(f'K={k} G={g}: {n} states, {broken or "all claims hold"}')
        bad += broken is not None
for rule, g in (('end', 1), ('retire', 3), ('close', 3)):  # a lane refills between gathers: G < K shows it
    n, broken = run(2, g, rule)
    print(f'without "{rule}": {broken or "NOTHING BREAKS"}')
    bad += broken is None or broken == 'INCOMPLETE'
sys.exit(bool(bad))
