#!/usr/bin/env python3
"""Every order of steps of the rule in docs/design/session-reads.md, for small sizes. python3 -B, no server.

One connection sends W1 (a command that writes), P (a read of key a), R (a read of a, b and d) and W2 (a write to
b), as one pipeline. Keys a and d are on owner 1, b is on owner 2. W1 writes a, or only looks at its newest state
(the source of a COPY), or does this to another key of owner 1. Two foreign commits run beside it: the groups G,
which adds itself to a and b, and H, to b and d, or N, on other keys, which can hold the watermark. A writer adds
itself to the value it finds, so a value tells everything it stands on. A commit draws its ticket in one step
and is decided in a later one. The watermark M lags behind: it moves when no commit is open, or when somebody who
needs a ticket asks. Each owner cleans up: it samples M, then the floor that readers have registered, and folds
what lies below both into one value.

Checked in every state:
  TORN   R sees a group on one of its two keys and not on the other
  OLD    a command finds less on key a than an earlier one of the connection has found or made
  EARLY  R sees W2
  AHEAD  a ticket at or below M is not decided
And no state without a next step may leave anybody unfinished.

The rules are those of the page. Each one is taken out in turn, and the scenario beside it has to fail then.
"""
from pathlib import Path
import sys

import source_tokens as cpp

LIMIT = 4_000_000
ROUNDS = 1  # of cleaning, for each owner
# rule: (what it says, the scenario that needs it)
RULES = {
    'wait': ('R is sent to its owners when W1 is over, if W1 names one of its keys, and takes its cut then', 'W1 writes, R'),
    'saw': ('the owner notes the ticket that W1 has made or found before W1 is over', 'W1 looks, P'),
    'seen': ('R reads at that ticket at least, and P if W1 named its key', 'W1 looks, P'),
    'key': ('P does not read at a ticket that the connection has from another key', 'W1 elsewhere, P, R'),
    'reach': ('before that everything up to that ticket is decided, and M goes there', 'W1 writes, R'),
    'floor': ('the cut of R is registered before anything is read', 'W1 writes, R'),
    'confirm': ('M is read again after the registration, and adopted if it has moved', 'W1 writes, R'),
    'order': ('an owner runs the commands of a connection in the order sent', 'W1 writes, R takes own versions'),
}
# (what W1 does to key a, a read takes the versions of its own connection whatever their ticket, what is behind W1,
#  who runs beside)
SCENARIOS = {'W1 writes, R': ('writes', False, 'R', 'GH'), 'W1 writes, R takes own versions': ('writes', True, 'R', 'GH'),
             'W1 looks, R': ('looks', False, 'R', 'GH'),
             'W1 writes, R, a commit elsewhere': ('writes', False, 'R', 'GN'),
             'W1 looks, R, a commit elsewhere': ('looks', False, 'R', 'GN'),
             'W1 writes, P': ('writes', True, 'P', 'GN'), 'W1 looks, P': ('looks', True, 'P', 'GN'),
             'W1 looks, P, R': ('looks', True, 'PR', 'G'), 'W1 writes, P, R': ('writes', True, 'PR', 'G'),
             'W1 elsewhere, P, R': ('', True, 'PR', 'GN')}
KEYS = {'a': 0, 'b': 1, 'd': 0}  # the owner of each
GROUPS = {'G': 'ab', 'H': 'bd', 'N': ''}
A, B, D = 0, 1, 2


def put(row, i, value):
    return row[:i] + (value,) + row[i + 1:]


class Model:
    """State, a tuple:
      drawn, mark  tickets drawn so far, and the watermark
      open_        tickets drawn and not decided
      keys         for a, b, d: versions oldest first, (ticket or the name of its group, value, own)
      groups       for the two beside it: (keys installed, ticket drawn or 0, decided)
      stamp        the cut that the parser has put on P and R, None before
      w1           None, 'drew' + ticket, or what it has found on a
      seen         the ticket that the connection has seen
      p            what P has read
      r            (step, cut, what each owner has read)
      w2           run or not
      clean        for each owner: (rounds, sampled M, sampled bound)
    """

    def __init__(self, scenario, without=None):
        self.does, self.own, self.behind, self.beside = SCENARIOS[scenario]
        self.off = without

    def start(self):
        base = ((0, '', False),)
        return (0, 0, frozenset(), (base, base, base), (('', 0, False),) * len(self.beside), None, None, 0,
                None if 'P' in self.behind else '', ('new' if 'R' in self.behind else 'none', None, (None, None)),
                'R' not in self.behind or 'P' in self.behind, ((0, None, None),) * 2)

    def steps(self, s):
        drawn, mark, open_, keys, groups, stamp, w1, seen, p, r, w2, clean = s

        def after(**new):
            names = ('drawn', 'mark', 'open_', 'keys', 'groups', 'stamp', 'w1', 'seen', 'p', 'r', 'w2', 'clean')
            return tuple(new.get(name, old) for name, old in zip(names, s))

        def number(ticket):
            """The ticket of a version, None while its group is undecided."""
            if isinstance(ticket, int):
                return ticket
            _, drew, decided = groups[self.beside.index(ticket)]
            return drew if decided else None

        def newest(key):
            """What a writer stands on: the decided version with the highest ticket."""
            return max((v for v in keys[key] if number(v[0]) is not None), key=lambda v: number(v[0]))

        def settled(key):
            return all(number(v[0]) is not None for v in keys[key])

        def value(key, cut):
            """What a read finds at the cut. What has been cleaned away it finds as the table has it, newer."""
            best = None
            for ticket, text, own in keys[key]:
                at = number(ticket)
                if at is not None and (at <= cut or (own and self.own)) and (best is None or at >= best[0]):
                    best = (at, text)
            return best[1] if best else keys[key][0][1]

        def free(owner):
            """From the ticket of W1 to its version owner 1 does nothing else."""
            return owner or not (w1 and w1.startswith('drew'))

        def publish(left):
            """The last commit that is open takes the watermark along."""
            return drawn if not left else mark

        for i, name in enumerate(self.beside):
            done, ticket, decided = groups[i]
            for letter in GROUPS[name]:
                key = 'abd'.index(letter)
                if letter not in done and free(KEYS[letter]) and settled(key):
                    yield f'{name} on {letter}', after(
                        keys=put(keys, key, keys[key] + ((name, newest(key)[1] + name, False),)),
                        groups=put(groups, i, (done + letter, 0, False)))
            if len(done) == len(GROUPS[name]) and not ticket:
                yield f'{name} draws', after(drawn=drawn + 1, open_=open_ | {drawn + 1},
                                             groups=put(groups, i, (done, drawn + 1, False)))
            if ticket and not decided:
                left = open_ - {ticket}
                yield f'{name} decided', after(mark=publish(left), open_=left,
                                               groups=put(groups, i, (done, ticket, True)))

        def noted(ticket):
            return seen if self.off == 'saw' else max(seen, ticket)

        if stamp is None:
            yield 'the pass begins', after(stamp=mark)
        elif w1 is None and settled(A):
            if not self.does:  # the key that it names has a version with a ticket, of the newest commit
                yield 'W1', after(w1='=', seen=noted(max([t for _, t, decided in groups if decided], default=0)))
            elif self.does == 'writes':
                yield 'W1 draws', after(drawn=drawn + 1, open_=open_ | {drawn + 1}, w1=f'drew{drawn + 1}')
                # Or it changes the newest version where it is.
                old = newest(A)
                rows = tuple((t, v + '1', True) if (t, v, o) == old else (t, v, o) for t, v, o in keys[A])
                yield 'W1 in place', after(keys=put(keys, A, rows), w1='=' + old[1] + '1', seen=noted(number(old[0])))
            else:
                yield 'W1 looks', after(w1='=' + newest(A)[1], seen=noted(number(newest(A)[0])))
        elif w1 and w1.startswith('drew'):
            ticket = int(w1[4:])
            left = open_ - {ticket}
            text = newest(A)[1] + '1'
            yield 'W1 done', after(mark=publish(left), open_=left, keys=put(keys, A, keys[A] + ((ticket, text, True),)),
                                   w1='=' + text, seen=noted(ticket))
        ran = bool(w1) and w1.startswith('=')

        def reach(ticket):
            """The watermark once it has got there, None as long as it can not."""
            if self.off == 'reach':
                return mark
            return None if any(t <= ticket for t in open_) else max(mark, ticket)

        need = seen if self.off != 'seen' and (self.does or self.off == 'key') else 0
        if p is None and stamp is not None and free(0) and (ran or self.off == 'order') and reach(need) is not None:
            yield 'P reads', after(mark=reach(need), p=value(A, max(stamp, need)))

        # Nobody waits for a command on other keys: the cut is that of the pass, W1 may still be under way.
        need = seen if self.off != 'seen' and self.does else 0
        step, cut, got = r
        if step == 'new' and stamp is not None and (ran or self.off == 'wait' or not self.does) and \
                reach(need) is not None:
            yield 'R takes its cut', after(mark=reach(need), r=('cut', max(stamp, need), got))
        elif step == 'cut':
            yield 'R registers', after(r=('floor', cut, got))
        elif step == 'floor':
            yield 'R confirms', after(r=('sent', max(cut, mark) if self.off != 'confirm' else cut, got))
        elif step == 'sent':
            for owner in (0, 1):
                if got[owner] is None and free(owner) and (owner == 1 or (ran and p is not None) or self.off == 'order'):
                    now = put(got, owner, (value(A, cut), value(D, cut)) if owner == 0 else (value(B, cut),))
                    yield f'R reads at {owner + 1}', after(r=('sent' if None in now else 'read', cut, now))
        if not w2 and step in ('sent', 'read') and settled(B) and (got[1] is not None or self.off == 'order'):
            yield 'W2', after(drawn=drawn + 1, mark=drawn + 1 if not open_ else mark, w2=True,
                              keys=put(keys, B, keys[B] + ((drawn + 1, newest(B)[1] + '2', True),)))

        for i, (rounds, sample, bound) in enumerate(clean):
            if not free(i):
                continue
            if sample is None:
                if rounds < ROUNDS:
                    yield f'{i + 1} samples M', after(clean=put(clean, i, (rounds, mark, None)))
            elif bound is None:
                held = cut if step in ('floor', 'sent') and self.off != 'floor' else sample
                yield f'{i + 1} samples the floor', after(clean=put(clean, i, (rounds, sample, min(sample, held))))
            else:
                rows = list(keys)
                for key in (A, B, D):
                    if KEYS['abd'[key]] != i:
                        continue
                    below = [n for n, v in enumerate(keys[key]) if number(v[0]) is not None and number(v[0]) <= bound]
                    keep = max(below, key=lambda n: number(keys[key][n][0]), default=None)
                    rows[key] = tuple(v for n, v in enumerate(keys[key]) if n not in below or n == keep)
                yield f'{i + 1} cleans', after(keys=tuple(rows), clean=put(clean, i, (rounds + 1, None, None)))

    def wrong(self, s):
        _, mark, open_, _, _, _, w1, _, p, (step, _, got), _, _ = s
        if any(t <= mark for t in open_):
            return 'AHEAD'
        found = w1[1:] if w1 and w1.startswith('=') else None
        if 'P' in self.behind and p is not None and not set(found or '') <= set(p):
            return f'OLD W1 found {found!r}, P {p!r}'
        if step == 'read':
            (a, d), (b,) = got
            if ('G' in a) != ('G' in b) or ('H' in b) != ('H' in d):
                return f'TORN a={a!r} b={b!r} d={d!r}'
            if not set(found or '') | set(p or '') <= set(a):
                return f'OLD W1 found {found!r}, P {p!r}, R {a!r}'
            if '2' in b:
                return f'EARLY b={b!r}'
        return None

    @staticmethod
    def finished(s):
        return all(g[2] for g in s[4]) and s[6] and s[6][0] == '=' and s[8] is not None and \
            s[9][0] in ('read', 'none') and s[10]

    def run(self):
        start = self.start()
        came = {start: None}
        todo = [start]
        behind = 0
        while todo:
            s = todo.pop()
            bad = self.wrong(s)
            last = True
            behind += s[7] > s[1]
            if not bad:
                for label, new in self.steps(s):
                    last = False
                    if new not in came:
                        came[new] = (label, s)
                        todo.append(new)
                if last and not self.finished(s):
                    bad = 'STUCK'
            if bad:
                path = []
                while came[s]:
                    path.append(came[s][0])
                    s = came[s][1]
                return len(came), behind, bad + ' after ' + '; '.join(reversed([x for x in path if 'amples' not in x]))
            if len(came) > LIMIT:
                return len(came), behind, 'INCOMPLETE'
        return len(came), behind, None


def local_runs():
    """Two commits to both keys beside a queued MGET, GET, MGET, GET.

    All four reads touch a. Reduce each owner read to its decision at
    preparation, since the owner FIFO and the two-key cut are checked
    above. A successful local copy sees a clean base, which remains
    visible even at the oldest cut. A fifth frame needs an owner cut.
    """
    root = Path(__file__).resolve().parents[1] / 'src'
    io = cpp.compact((root / 'core/io_loop.h').read_text())
    rob = cpp.compact((root / 'net/rob.h').read_text())
    parser = cpp.compact((root / 'core/read_local_parse.inc').read_text())
    rules = {
        'last': 'local_mget_fence_id_=dispatch_id();' in rob,
        'wait': '&&behind_local_mget())break;' in io and 'if(behind_local_mget()||' in parser,
        'refresh': 'if(local_run)op.set_read_cut(loop.srv_->atomic_snapshot());' in io,
        'carry': 'rob.at(storage_->ids[j]).set_read_cut(cut);' in io,
    }
    assert all(rules.values()), rules

    def explore(off):
        # index, fence id, watermark, base, last reply, saved cut,
        # number of reads left in this wave, forced to owners
        todo = [(0, 0 if off == 'last' else 2, 0, 0, 0, 0, 0, False)]
        visited = set()
        while todo:
            s = todo.pop()
            if s in visited:
                continue
            visited.add(s)
            i, fence, mark, base, last, saved, wave, forced = s
            if last < 0:
                return len(visited), 'older read'
            if not wave and (fence is None or off == 'wait') and i <= 2:
                return len(visited), 'owner frame admitted before the last MGET'
            if mark < 2:
                todo.append(put(s, 2, mark + 1))
            if i == 4:
                continue
            next_fence = None if fence is None or i >= fence else fence
            if not wave:
                if not forced:
                    # A clean capture completes before the next probe.
                    todo.append((i + 1, next_fence, mark, mark, mark, saved, 0, False))
                # A failed capture, or a held suffix. Every nonempty
                # prefix that can obtain room is a possible wave.
                for count in range(1, 5 - i):
                    todo.append(put(s, 6, count))
                continue
            # The planner sees the fence throughout preparation. The
            # final point can also be in a wave of its own after release.
            run = fence is not None
            point = i in (1, 3)
            cut = saved if point and (not run or off == 'refresh') else mark
            shown = max(base, cut)
            if wave == 1 and run and off != 'carry':
                saved = mark
            todo.append((i + 1, next_fence if wave == 1 else fence, mark, base,
                         shown if shown >= last else -1, saved, wave - 1, True))
        return len(visited), None

    for off in (None, *rules):
        states, bad = explore(off)
        print(f'local run without {off}: {states} states, {bad or "ok"}', flush=True)
        assert bool(bad) == bool(off)


def main():
    local_runs()
    failed = lagged = 0
    for scenario in SCENARIOS:
        states, behind, bad = Model(scenario).run()
        print(f'{scenario}: {states} states, the watermark is behind the connection in {behind}: {bad or "ok"}', flush=True)
        failed += bad is not None
        lagged += behind
    failed += not lagged  # the rules about a watermark that is behind have not been tried
    for rule, (text, scenario) in RULES.items():
        bad = Model(scenario, rule).run()[2]
        broken = bad and bad != 'INCOMPLETE'
        print(f'without "{rule}" ({text}): {scenario}: {bad if broken else "NOTHING BREAKS"}', flush=True)
        failed += not broken
    print(f'v13_owncut_model: {failed} failed')
    return bool(failed)


if __name__ == '__main__':
    sys.exit(main())
