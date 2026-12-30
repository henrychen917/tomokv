"""The balancer's rule on EVERY placement of a few units (docs/design/balancing.md). Exact fractions, no noise.

A worker's pass serves each of its connections once and works off the owner work that arrives meanwhile, so its length is
  pass = (h + sum of its connections) / (1 - sum of its shards)        [h: what an empty pass takes]
which is what somebody who arrives waits for. Units: shards (a part of the time of whoever owns them) and connections (time in
each pass of whoever serves them). A move of a unit from A to B is accepted by the three conditions of src/core/pull.h:
  1. A has more work of the unit's kind than B, by more than k times the unit (a shard: owner work; a connection: all work),
     and half of the difference is at least one part in 32 of A's work: less is left alone;
  2. the same by count: here the counts are exact, so 1 and 2 are one;
  3. one waits longer at A than at B by more than k times the unit's part of a pass of A, over B's time free of owner work.
Checked for every placement of every set of units, every giver, taker and unit:
  falls   every accepted move makes the list of all waits, sorted from the longest down, smaller (compared from the top)
  ends    so no sequence of accepted moves comes back: the graph of accepted moves has no cycle
  rests   where nothing is accepted, no single move of a shard that may move would make the longer wait of the two shorter
          (or what the two could even out is less than that one part in 32)
  hot     a shard that is more than the difference stays, and a worker's only shard never leaves
  joins   a newcomer placed where the work is least (src/core/accept_place.h, burdens() in pull.h: its connections, and the
          owner work that a worker has more than the one with the least at what a connection takes, if that is more than two parts
          in 32 of its work) is not moved on. For
          connections that are alike: the listener cannot know what a new one will ask for, and takes it for an average one.
A connection that is at home where it is (accept_place.h) stays as long as the listener would leave it there. That only refuses
moves, so what falls goes on falling and what ends goes on ending. And as the listener asks the same function with the same
burdens, a newcomer that was left at home is not moved on either.
Then each condition is taken out: without it one of these must fail, or the condition is not needed.

What the conditions are fed with is measured, interval by interval, and no single interval may decide anything, least of all where
a connection goes that then stays for good. With gathers of 3 instead of 32 (rounds::width), for every history of that kind:
  once    where the workers are alike or idle but for ONE interval, in which each may have done anything, the listener finds nothing:
          a newcomer goes by the number. And beside a load that lasts the one interval adds nothing.
  lasts   an excess that lasts counts from a gather of intervals after the one in which it began, as much as the least of them says, and
          with the first interval without it that is over.
  passes  a pass, however long, lies in one interval, and nobody who is at work counts as idle: for every pattern of passes and
          pauses of a worker and every moment of counting.
"""
from fractions import Fraction as F
from itertools import combinations_with_replacement, product
import re
import sys

SRC = open('src/core/pull.h').read() + open('src/core/accept_place.h').read()
# The conditions as the header has them. If one is changed there, this file has to be looked at again.
for name, text in {
    'shard, 1': 'if (!(took > 0 && more_owner > k*took)) continue;',
    'shard, 3': 'if (room <= k*in_pass*gains) continue;',
    'shard, 2': 'if (!certain || least_begun <= k*most) continue;',
    'connection, 1 and 3': 'if (!(certain && waiters > 0 && more > k*share*asks && room > k*in_pass*gains)) return 0.0;',
    'connection, 2': 'const bool certain = least > std::max(k*average*asks,2*(asks + w.did[id].part*w.owned)/rounds::width);',
    'worth a move': 'const bool certain = least_begun / 2 > worthwhile && s.stamp >= w.hold[0];',
    'gains': 'const double gains = span > peer_owner ? span / (span - peer_owner) : 0;',
    'k': 'double dearer() const { return pre > 0 ? std::max(1.0,post / pre) : 1; }',
    'newcomer': 'const double excess = std::min(did.owns.value()*w.dear,did.ahead)*connections + did.asks.value();',
    'newcomer, worth it': 'return excess > 2*all/rounds::width ? excess : 0;',
    'at home, the rule of both': 'return home <= 2 * least;',
    'at home, the balancer': 'const bool settled = one > 0 && homely(host,w,id,to);',
    'at home, it stays': 'if (settled && !host.roaming(id)) one = 0;',
    'newcomer, commands as counted': 'did.started = commands;',
    'newcomer, by commands': 'did.owns.add(started > 0 ? did.busy * (did.started - least_started) / started : 0);',
    'newcomer, by time': 'did.ahead = served > 0 ? (did.time.value() - least_time) / served : 0;',
    'certain, none': 'if (!(x > 0)) { *this = {}; return; }',
    'certain, the first': 'if (!n++) return;',
    'certain, the least': 'least = std::min(least,x);',
    'certain, a gather': 'if (n % rounds::width == 1) before = std::exchange(least,all);',
    'certain, value': 'double value() const { return std::min(before,least); }',
    'steady, add': 'void add(double x) { sum += x; most = std::max(most,x); }',
    'steady, turn': 'void turn() { last = sum - most; sum = most = 0; }',
    'steady, value': 'double value() const { return last + sum - most; }',
    'steady, a price': 'static double per(const Steady& a, const Steady& b) { return b.value() > 0 ? a.value() / b.value() : 0; }',
    'an interval': 'if (first || p == id || did.next.passes != did.at.passes || asleep(host,p)) continue;',
    'its length': 'w.shortest = std::max<uint64_t>(1,uint64_t(w.spent.value() / w.steps.value() * double(2*square)));',
    'k, twice': 'book(a.from,id).k[a.from < id] = {std::min(each,a.here),a.each};',
}.items():
    assert SRC.count(text) >= 1, f'condition "{name}" is not in src/core/pull.h as modelled'

H = F(1, 50)


def waits(place, shards, conns, n):
    owner, serve = [F(0)] * n, [H] * n
    for unit, w in enumerate(place):
        if unit < len(shards): owner[w] += shards[unit]
        else: serve[w] += conns[unit - len(shards)]
    # More owner work than time: its queue grows for ever, and longer the more there is.
    return owner, serve, [s / (1 - o) if o < 1 else 10**9 * (1 + o) for s, o in zip(serve, owner)]


def matters(owner, serve, wait, a, more):
    """Half of the difference is what the two can even out. A's work: owner work and its connections, per ns."""
    return more / 2 > (owner[a] + serve[a] / max(wait)) / 32


def accepts(rule, place, shards, conns, n, unit, b, k=F(1), pace=None):
    """Would the rule move this unit from its worker to b?"""
    owner, serve, wait = waits(place, shards, conns, n)
    a = place[unit]
    if a == b: return False
    is_shard = unit < len(shards)
    if is_shard:
        size, part = shards[unit], shards[unit] * wait[a]       # its time in a pass of A
        more = owner[a] - owner[b]
    else:
        size = part = conns[unit - len(shards)]
        # All work of a worker per ns when each connection is served at the same pace: owner work plus its connections.
        # Shards that can still leave do not count (the header's "loose"), or connections would leave for them.
        loose = sum((s for i, s in enumerate(shards) if place[i] == a and owner[a] - owner[b] > s), F(0))
        stuck = owner[a] - owner[b]
        stuck = max(F(0), stuck - loose) if stuck > 0 else stuck
        pace = pace or 1 / max(wait)                              # turns per ns, the same for all: a demand, not a speed
        more, size = stuck + (serve[a] - serve[b]) * pace, size * pace
    if not matters(owner, serve, wait, a, more): return False
    if '1' in rule and not more > k * size: return False
    if '3' in rule and not wait[a] - wait[b] > k * part / (1 - owner[b]): return False
    return more > 0 or wait[a] > wait[b] if len(rule) < 2 else True


def explore(rule, shards, conns, n, mobile=('shard', 'connection')):
    """All placements of these units. Returns the names of the claims that fail, with an example."""
    failed, edges = {}, {}
    units = len(shards) + len(conns)
    for place in product(range(n), repeat=units):
        owner, serve, wait = waits(place, shards, conns, n)
        if max(owner) >= 1: continue  # the fixed load does not fit here at all
        top = sorted(wait, reverse=True)
        out = []
        for unit in range(units):
            is_shard = unit < len(shards)
            if ('shard' if is_shard else 'connection') not in mobile: continue
            a = place[unit]
            for b in range(n):
                if a == b: continue
                after = place[:unit] + (b,) + place[unit + 1:]
                owner2, _, wait2 = waits(after, shards, conns, n)
                if max(owner2) >= 1: continue
                if accepts(rule, place, shards, conns, n, unit, b):
                    out.append(after)
                    if not sorted(wait2, reverse=True) < top: failed.setdefault('falls', (place, unit, b))
                    if is_shard and (owner[a] - owner[b] <= shards[unit] or owner[a] == shards[unit]):
                        failed.setdefault('hot', (place, unit, b))
                elif len(rule) == 2 and wait[a] > wait[b] and max(wait2[a], wait2[b]) < wait[a]:
                    # Not accepted although it would help the pair. For a shard: only if it is not less than the owner
                    # work that A has more, so that it would only change places with the problem. For a connection:
                    # only if A does not have more to do, but for shards that can leave.
                    if is_shard and owner[a] - owner[b] > shards[unit] and matters(owner, serve, wait, a, owner[a] - owner[b]):
                        failed.setdefault('rests', (place, unit, b))
        edges[place] = out
        # A newcomer goes where the work is least, and then the rule does not want it elsewhere.
        if len(set(conns)) == 1 and 'connection' in mobile:
            size, pace = conns[0], 1 / max(wait)
            number, extra = [(serve[w] - H) / size for w in range(n)], [(owner[w] - min(owner)) / (size * pace) for w in range(n)]
            work = [number[w] + (extra[w] if extra[w] > (number[w] + owner[w] / (size * pace)) / 16 else 0) for w in range(n)]
            home = min(range(n), key=work.__getitem__)
            grown = place + (home,)
            for b in range(n):
                if b != home and accepts(rule, grown, shards, conns + (size,), n, units, b, pace=pace):
                    failed.setdefault('joins', (grown, units, b))
    # No way back: a walk over accepted moves never meets a placement of its own past.
    colour = {}
    for start in edges:
        stack = [(start, iter(edges[start]))] if start not in colour else []
        if stack: colour[start] = 1
        while stack:
            node, rest = stack[-1]
            for nxt in rest:
                if colour.get(nxt) == 1: failed.setdefault('ends', (node, nxt))
                elif nxt not in colour and nxt in edges:
                    colour[nxt] = 1
                    stack.append((nxt, iter(edges[nxt])))
                    break
            else:
                colour[node] = 2
                stack.pop()
    return failed, len(edges), sum(map(len, edges.values()))


GATHER = 3


class Certain:
    """As in the header. `least`: False takes the mean of a gather instead. `ends`: False ignores an interval without excess."""
    def __init__(self, least=True, ends=True):
        self.rule = least, ends
        self.clear()

    def clear(self): self.n, self.now, self.before = 0, [], None

    def add(self, x):
        if x <= 0:
            if self.rule[1]: self.clear()
            return
        self.n += 1
        if self.n == 1: return
        self.now.append(x)
        if self.n % GATHER == 1: self.before, self.now = self.say(self.now), []

    def say(self, xs): return min(xs) if self.rule[0] else F(sum(xs), len(xs))
    def value(self): return 0 if self.before is None else min([self.before] + ([self.say(self.now)] if self.now else []))


class Steady:
    """`all`: True leaves nothing out."""
    def __init__(self, all=False): self.all, self.sum, self.most, self.last = all, 0, 0, 0
    def add(self, x): self.sum, self.most = self.sum + x, 0 if self.all else max(self.most, x)
    def turn(self): self.last, self.sum, self.most = self.value() - self.last, 0, 0
    def value(self): return self.last + self.sum - self.most


def listener(history, rule):
    """What the listener has for each worker after each interval, per connection, and which part of all commands is certain. An
    interval: (owner time, commands, busy) of each worker and the time all of them read and answered."""
    n = len(history[0][0])
    owns, time = [Certain(**rule.get('certain', {})) for _ in range(n)], [Steady(**rule.get('steady', {})) for _ in range(n)]
    owner, other, out = Steady(**rule.get('steady', {})), Steady(**rule.get('steady', {})), []
    for i, (workers, served) in enumerate(history, 1):
        started, least = sum(w[1] for w in workers), min(w[1] for w in workers)
        for x, v in [(owner, sum(w[0] for w in workers)), (other, served)] + [(time[p], workers[p][0]) for p in range(n)]:
            x.add(v)
            if i % GATHER == 0: x.turn()
        for p, (_, commands, busy) in enumerate(workers): owns[p].add(F(busy * (commands - least), started) if started else 0)
        dear = F(owner.value()) / other.value() if other.value() > 0 else 0
        low = min(t.value() for t in time)
        out.append(([min(owns[p].value() * dear, F(time[p].value() - low) / other.value() if other.value() > 0 else 0) for p in range(n)],
                    [x.value() for x in owns]))
    return out


def once(rule):
    """One interval in which anybody may have done anything, in a history without a difference or beside one that lasts."""
    failed, histories = {}, 0
    quiet, even = ([(0, 0, 0)] * 3, 0), ([(4, 8, 1)] * 3, 6)
    hot = ([(16, 32, 1), (4, 8, 1), (4, 8, 1)], 6)
    worker = [(0, 0, 0), (4, 1, 1), (10**6, 1, 1), (10**6, 10**6, 1), (1, 10**6, 1)]  # idle, one command, a long one, many dear, many cheap
    for name, base in (('quiet', quiet), ('even', even), ('hot', hot)):
        usual = listener([base] * (4 * GATHER + 1), rule)
        for at in range(3 * GATHER):
            for what in product(worker, repeat=3):
                for served in (0, 6, 10**6):
                    seen = listener([base] * at + [(list(what), served)] + [base] * (4 * GATHER - at), rule)
                    histories += 1
                    for i, (more, sure) in enumerate(seen):
                        # Nothing for anybody else, no more commands than lastingly, and the price of a gather less one interval
                        # may say as much more: N - 1 against N - 2 of them.
                        if any(more) if name != 'hot' else (any(more[1:]) or sure[0] > usual[i][1][0] or
                                                            more[0] > usual[-1][0][0] * F(GATHER, GATHER - 2)):
                            failed.setdefault('once', (name, at, what, served, i, more))
    return failed, histories


def lasts(rule):
    """An excess of these sizes begins in the interval `begins`, which has only some of it, and ends."""
    failed, histories = {}, 0
    even = ([(4, 8, 1)] * 2, 6)
    load = lambda extra: ([(4 + extra, 8 + 2 * extra, 1), (4, 8, 1)], 6)
    for begins in range(2 * GATHER):
        for sizes in product((2, 6, 40), repeat=GATHER + 2):
            seen = listener([even] * begins + [load(1)] + [load(x) for x in sizes] + [even] * 2, rule)
            histories += 1
            first = begins + 1 + GATHER
            last = begins + 1 + len(sizes)
            if any(any(more) for more, _ in seen[:first - 1]) or not all(more[0] > 0 for more, _ in seen[first:last]):
                failed.setdefault('lasts', (begins, sizes, seen))
            if any(any(more) for more, _ in seen[last:]): failed.setdefault('lasts', (begins, sizes, 'after it'))
            part = [F(2 * x, 16 + 2 * x) for x in sizes]
            if not all(min(part[:i - begins]) <= seen[i][1][0] <= min(part[max(0, i - begins - GATHER):i - begins]) for i in range(first, last)):
                failed.setdefault('lasts', (begins, sizes, 'not the least of them'))
    return failed, histories


def passes(waits_for_all, whole):
    """One worker's passes and pauses, and a listener that tries to count at every tick or every second or third one.
    `waits_for_all`: an interval is over only when the worker has ended a pass in it or sleeps. `whole`: a pass counts when it ends."""
    failed, patterns = {}, 0
    for lengths in product((1, 2, 11), (0, 2), repeat=3):
        spans, t = [], 1
        for length, pause in zip(lengths[::2], lengths[1::2]):
            spans.append((t, t + length))
            t += length + pause
        for step in (1, 2, 3):
            patterns += 1
            closed, had, last, told = [], 0, 0, 0
            for now in range(0, t + 6, step):
                ended = sum(b <= now for _, b in spans)
                inside = next(((a, b) for a, b in spans if a <= now < b), None)
                if waits_for_all and now and inside and ended == had: continue
                total = sum(b - a for a, b in spans if b <= now) + (0 if whole or not inside else now - inside[0])
                if now: closed.append((last, now, total - told))
                had, last, told = ended, now, total
            for a, b in spans:
                # In how many intervals does this pass show? Take it out and see which ones change.
                shows = [(x, y) for x, y, _ in closed if (x < b <= y if whole else x < b and y > a)]
                if len(shows) > 1: failed.setdefault('passes', ('one pass in several intervals', spans, step, shows))
            for x, y, work in closed:
                if not work and any(a <= x and y < b for a, b in spans): failed.setdefault('passes', ('idle while at work', spans, step, (x, y)))
    return failed, patterns


def measured():
    """The claims about what is measured, and each condition taken out."""
    bad = 0
    for name, check in (('once', once), ('lasts', lasts)):
        failed, histories = check({})
        assert not failed, failed
        print(f'PASS {name}: {histories} histories')
    failed, patterns = passes(True, True)
    assert not failed, failed
    print(f'PASS passes: {patterns} patterns of passes and moments of counting')
    out = [('with the mean of a gather instead of the least', lambda: once({'certain': dict(least=False)})[0]),
           ('with a difference that need not be there in every interval', lambda: lasts({'certain': dict(ends=False)})[0]),
           ('with sums that leave nothing out', lambda: once({'steady': dict(all=True)})[0]),
           ('with intervals that end while somebody is inside a pass', lambda: passes(False, True)[0]),
           ('with the time of a pass that is not over yet', lambda: passes(True, False)[0] or passes(False, False)[0])]
    for what, check in out:
        seen = check()
        print(f'{"caught" if seen else "MISSED"} {what}: fails {", ".join(sorted(seen)) or "nothing"}')
        bad += not seen
    return bad


def main():
    sizes = [F(1, 20), F(1, 10), F(1, 5), F(2, 5)]
    serve = [F(1, 20), F(1, 8)]
    total = moves = sets = 0
    for n, shard_count, conn_count in ((2, 3, 3), (3, 3, 2), (4, 3, 1), (2, 5, 1), (3, 4, 0)):
        for shards in combinations_with_replacement(sizes, shard_count):
            for conns in combinations_with_replacement(serve, conn_count):
                failed, places, accepted = explore('13', shards, tuple(conns), n)
                assert not failed, (n, shards, conns, failed)
                total, moves, sets = total + places, moves + accepted, sets + 1
    print(f'PASS every accepted move lowers the sorted list of waits, no move sequence returns, the hot shard stays, rest is a '
          f'pairwise optimum, a newcomer is not moved on: {sets} sets of units, {total} placements, {moves} accepted moves')
    bad = 0
    for rule, what in (('3', 'without 1 (more work of its kind)'), ('1', 'without 3 (one waits longer at the giver)')):
        seen = {}
        for shards in combinations_with_replacement(sizes, 3):
            for conns in combinations_with_replacement(serve, 2):
                for name, example in explore(rule, shards, tuple(conns), 2)[0].items(): seen.setdefault(name, example)
        print(f'{"caught" if seen else "MISSED"} {what}: fails {", ".join(sorted(seen)) or "nothing"}')
        bad += not seen
    return bad + measured()


sys.exit(main())
