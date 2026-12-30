#!/usr/bin/env python3
"""The cron of a worker rests when it has nothing left to do (docs/design/sleep-and-wakeup.md, "Times"): every order of steps.

A worker sleeps without a limit now, so what the cron does must not be needed after it has gone to rest.
It gives back what clients leave behind once they are silent: it goes round them, one at each beat here,
and rests after a round in which nothing happened and every client was silent. Work for a client comes with
something that arrives, or with a timer of the worker itself, and it can take several passes, with beats in
between. So the beat that finds that something has happened only begins a round and does not count. Shown
for up to three clients and two pieces of work, in every order:

1. A worker that sleeps at rest has nothing to give back.
2. Whatever happens, it comes to rest once no more work comes.

Each condition is taken out in turn, and each time a worker rests too early.
"""
from pathlib import Path
import sys
from typing import NamedTuple

SRC = Path(__file__).resolve().parents[1] / 'src'
RULES = ('an arrival starts a new round', 'a timer starts a new round', 'work under way starts a new round',
         'the first beat of a round does not count', 'a client that is not silent is visited again',
         'the round takes all clients')


def bind():
    """The source decides by the same conditions."""
    text = (SRC / 'core/io_loop.h').read_text()
    def part(start, end='\n    }\n'):
        assert text.count(start) == 1, ('the source has changed', start)
        return text.split(start, 1)[1].split(end, 1)[0]
    begin = part('void cron_round_begin(bool worked) {')
    for words in ('worked || round.rests || round.timer', 'arrivals != round.arrivals', 'parks == round.parks',
                  'round.counts = !fresh;'):
        assert words in begin, ('the source has changed', words)
    assert 'round.counts && IdleBuffers::silent(c, cached_now_s_) ? round.settled + 1 : 0' in \
        part('void cron_visited(Client& c, uint32_t timeout) {')
    assert 'round.settled >= self_->clients().size()' in part('uint32_t cron_round_end(uint32_t work) {')
    assert 'cron_round_.rests && !upkeep_left() ? cron_round_.due_ms : client_cron_beat_ms_' in part('uint64_t cron_deadline_ns() const {')
    assert 'cron_round_.timer |= now_ns() >= timer_due;' in part('void idle_timer_return(wblat::Thread* groups, uint64_t timer_due) {')
    assert 'cached_now_ms_ >= client_cron_beat_ms_' in text  # a wake at rest finds the beat overdue


class State(NamedTuple):
    left: tuple            # per client: it has left something behind
    silent: tuple          # per client: nothing came from it for the two seconds that a visit asks for
    work: int = -1         # the client for which work is under way, or -1
    slept: bool = False    # since the last beat
    arrived: bool = False  # since the last beat
    timer: bool = False
    cursor: int = 0
    settled: int = 0
    rests: bool = False
    asleep: bool = False
    pieces: int = 2        # work that may still come


def put(row, at, value):
    return row[:at] + (value,) + row[at + 1:]


class World:
    def __init__(self, clients, off=None):
        self.clients, self.off = clients, off

    def on(self, rule):
        return self.off != rule

    def beat(self, s):
        n = self.clients
        fresh = (s.arrived and self.on('an arrival starts a new round')) or \
            (s.timer and self.on('a timer starts a new round')) or \
            ((s.work >= 0 or not s.slept) and self.on('work under way starts a new round')) or s.rests
        at = s.cursor
        left, settled = s.left, 0 if fresh else s.settled + 1
        if fresh and not self.on('the first beat of a round does not count'):
            settled = 1
        if s.silent[at]:
            if s.work != at:
                left = put(left, at, False)
        elif self.on('a client that is not silent is visited again'):
            settled = 0
        round_done = settled >= (n if self.on('the round takes all clients') else 1)
        return s._replace(left=left, settled=min(settled, n), cursor=(at + 1) % n, rests=round_done,
                          slept=False, arrived=False, timer=False)

    def steps(self, s):
        n = self.clients
        if s.asleep:
            if s.pieces:
                for c in range(n):  # a message, or a timer of this worker with work for a client
                    yield 'arrival', s._replace(asleep=False, work=c, arrived=True, pieces=s.pieces - 1, silent=put(s.silent, c, False))
                    yield 'timer', s._replace(asleep=False, work=c, timer=True, pieces=s.pieces - 1)
            if not s.rests:
                yield 'beat', self.beat(s._replace(asleep=False))
        else:
            if s.work >= 0:  # the work ends, or the next pass goes on with it, with or without a beat
                yield 'done', s._replace(work=-1, left=put(s.left, s.work, True))
                yield 'beat', self.beat(s)
            else:
                yield 'sleep', s._replace(asleep=True, slept=True)
                if s.rests and (s.arrived or s.timer):  # the beat of a resting worker is overdue
                    yield 'beat', self.beat(s)
        for c in range(n):
            if not s.silent[c] and s.work != c:
                yield 'silence', s._replace(silent=put(s.silent, c, True))

    def must_beat(self, s):
        """Awake after rest: the first pass runs the overdue beat before it can sleep."""
        return not s.asleep and s.rests and (s.arrived or s.timer)


def walk(world):
    n = world.clients
    start = State((False,) * n, (True,) * n)
    seen, todo, back = {start}, [start], {start: []}
    while todo:
        s = todo.pop()
        if s.asleep and s.rests and any(s.left):
            return 'rests too early', len(seen)
        for name, t in world.steps(s):
            if name == 'sleep' and world.must_beat(s):
                continue
            if t not in seen:
                seen.add(t)
                todo.append(t)
                back[t] = []
            back[t].append(s)
    good = [s for s in seen if s.asleep and s.rests]
    reach = set(good)
    while good:
        for t in back[good.pop()]:
            if t not in reach:
                reach.add(t)
                good.append(t)
    return ('ok' if len(reach) == len(seen) else 'never rests'), len(seen)


def main():
    bind()
    failed = 0
    for clients in (1, 2, 3):
        verdict, states = walk(World(clients))
        print(f'as built, {clients} clients: {verdict}, {states} states')
        failed += verdict != 'ok'
    for rule in RULES:
        verdict = next((v for v in (walk(World(n, rule))[0] for n in (1, 2, 3)) if v != 'ok'), 'ok')
        print(f'   without "{rule}": {verdict}')
        failed += verdict == 'ok'
    print('cron rest model:', 'PASS' if not failed else f'{failed} FAILED')
    return bool(failed)


if __name__ == '__main__':
    sys.exit(main())
