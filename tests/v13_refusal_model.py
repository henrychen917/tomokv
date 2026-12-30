#!/usr/bin/env python3
"""A unit that a refusal holds needs no time to wait (docs/design/sleep-and-wakeup.md, "Refusals"): every order of steps.

A unit with claims (EXEC, MSETNX, DEL, a script) has keys on two shards. Blind groups (MSET) write the
same keys. A group that is under way on one of them crosses the unit's placement, and the unit gives way:
it takes its claims back and starts over at once. There was a time between two attempts, 1 us to 1 ms, and
a worker that looked at its clock. Shown here for up to three groups, in every order:

1. Everybody sleeps when his look finds nothing, and is looked at again only when somebody rings. From
   every state the end is reached, and nobody is left asleep with a way on.
2. There are at most as many new attempts as groups that were on their way before the unit listed its keys.

Each rule is taken out in turn. Each time somebody sleeps for ever, or the attempts have no bound.
"""
from pathlib import Path
import sys
from typing import NamedTuple

SRC = Path(__file__).resolve().parents[1] / 'src'
RULES = ('a decision rings', 'the last arrival rings', 'giving way rings', 'the end of the unit rings',
         'an arrival waits for open groups', 'the unit lists its keys', 'a crossing gives way')
SHARDS = (0, 1)


def bind():
    """The source has these rules, and no time in them."""
    def text(path, start=None, end='\n}\n'):
        body = (SRC / path).read_text()
        return body if start is None else body.split(start, 1)[1].split(end, 1)[0]
    arrive = text('cmd/txn_group.inc', 'bool txn_group_arrive(')
    ready = text('cmd/txn_group.inc', 'bool /* TOMO_TOOL_BIND txn_group_ready */ txn_group_ready(')
    blind = text('cmd/txn_group.inc', 'TxnBlind txn_group_blind(')
    watch = text('cmd/multi.inc', 'execute_watch_phase(MultiExecState& state, Shard& shard,')
    cancel = text('cmd/multi.inc', 'uint64_t /* TOMO_TOOL_BIND multi_cancel_decision */ multi_cancel_decision(')
    flush = text('cmd/scatter_engine.inc', 'inline void xshard_flush_commits_impl(')
    for fragment, words in (
            (arrive, ('txn_group_blind(state, shard, attempt->slots.at(shard.id()).local()) != TxnBlind::Clear', 'step_wait_known = true;',
                      'attempt->participants)', 'step_taken(')),
            (ready, ('blind == TxnBlind::Crossing', 'TxnPhase::Wounded', 'state.aborted.store(true', 'step_taken(')),
            (blind, ('blind != TxnBlind::Clear', 'txn_group_refused(state)')),
            (watch, ('TxnBlind::Clear', 'multi_refused(state);', 'ExecPollWait::OlderUnit', 'blind == TxnBlind::Crossing',
                     'multi_cancel_decision(')),
            (cancel, ('decision.aborted.store(true', 'multi_ring_participants(')),
            (flush, ('step_sleepers().any()', 'ring_step_sleepers('))):
        at = -1
        for word in words:
            at = fragment.find(word, at + 1)
            assert at >= 0, ('the source has changed', word)
    everything = ''.join(p.read_text() for p in (SRC / 'cmd').glob('*.inc')) + text('core/io_loop.h')
    for gone in ('retry_after_ns', 'multi_deadline_ns_', 'kTxnRetryBackoff'):
        assert gone not in everything, ('a retry waits for a time again', gone)


class State(NamedTuple):
    phase: tuple = ('new', 'new')     # of the unit's part on each shard: new, arrived, placed
    awake: tuple = (True, True)       # it is looked at in the next pass
    done: bool = False
    attempts: int = 1
    listed: bool = False
    coming: tuple = ()                # per group and shard: 0 on its way, 1 installed, 2 refused, asleep
    decided: tuple = ()
    late: tuple = ()                  # parsed after the listing: such a group takes claims, behind the unit
    parsed: tuple = ()
    early: int = 0                    # groups that were parsed before the listing


def put(row, at, value):
    return row[:at] + (value,) + row[at + 1:]


class World:
    def __init__(self, groups, off=None):
        self.groups, self.off = groups, off

    def on(self, rule):
        return self.off != rule

    def start(self):
        return State(coming=((0, 0),) * self.groups, decided=(False,) * self.groups, late=(False,) * self.groups,
                     parsed=(False,) * self.groups)

    def finished(self, s):
        return s.done and all(s.decided)

    def let_go(self, s, rule):
        """The claims are gone: whoever was refused by them may be looked at again."""
        if not self.on(rule):
            return s
        return s._replace(coming=tuple(tuple(0 if c == 2 else c for c in row) for row in s.coming))

    def steps(self, s):
        for g in range(self.groups):
            if not s.parsed[g]:
                yield s._replace(parsed=put(s.parsed, g, True), early=s.early + (not s.listed),
                                 late=put(s.late, g, s.listed and self.on('the unit lists its keys')))
                continue
            for shard in SHARDS:
                if s.coming[g][shard] == 0:
                    held = not s.done and (s.phase[shard] == 'placed' or s.late[g])
                    yield s._replace(coming=put(s.coming, g, put(s.coming[g], shard, 2 if held else 1)))
            if s.coming[g] == (1, 1) and not s.decided[g]:
                yield s._replace(decided=put(s.decided, g, True),
                                 awake=(True, True) if self.on('a decision rings') else s.awake)
        for shard in SHARDS:
            if s.awake[shard] and not s.done:
                yield self.look(s, shard)

    def look(self, s, shard):
        asleep = s._replace(awake=put(s.awake, shard, False))
        open_here = [g for g in range(self.groups) if s.coming[g][shard] == 1 and not s.decided[g]]
        if s.phase[shard] == 'new':
            if open_here and self.on('an arrival waits for open groups'):
                return asleep._replace(listed=True)
            s = s._replace(phase=put(s.phase, shard, 'arrived'))
            if 'new' not in s.phase:
                return s._replace(awake=(True, True)) if self.on('the last arrival rings') else s
            return s._replace(awake=put(s.awake, shard, False))
        if s.phase[shard] == 'placed' or 'new' in s.phase:
            return asleep
        if any(0 in s.coming[g] or 2 in s.coming[g] for g in open_here) and self.on('a crossing gives way'):
            again = s._replace(phase=('new', 'new'), awake=(True, True), attempts=s.attempts + 1, listed=True)
            return self.let_go(again, 'giving way rings')
        if open_here:
            return asleep._replace(listed=True)
        s = s._replace(phase=put(s.phase, shard, 'placed'))
        if s.phase == ('placed', 'placed'):
            return self.let_go(s._replace(done=True), 'the end of the unit rings')
        return s


def walk(world):
    start = world.start()
    before, todo, stuck = {start: []}, [start], []
    while todo:
        s = todo.pop()
        moved = False
        for t in world.steps(s):
            if t == s:
                continue
            moved = True
            if t.attempts > 1 + t.early:
                return 'attempts without a bound', len(before)
            if t not in before:
                before[t] = []
                todo.append(t)
            before[t].append(s)
        if not moved and not world.finished(s):
            stuck.append(s)
    if stuck:
        return 'asleep for ever', len(before)
    good = [s for s in before if world.finished(s)]
    seen = set(good)
    while good:
        for t in before[good.pop()]:
            if t not in seen:
                seen.add(t)
                good.append(t)
    return ('ok' if len(seen) == len(before) else 'never ends'), len(before)


def main():
    bind()
    failed = 0
    for groups in (1, 2, 3):
        verdict, states = walk(World(groups))
        print(f'as built, {groups} groups: {verdict}, new attempts at most as many as groups before the listing, {states} states')
        failed += verdict != 'ok'
    for rule in RULES:
        verdict = next((v for v in (walk(World(groups, rule))[0] for groups in (1, 2, 3)) if v != 'ok'), 'ok')
        print(f'   without "{rule}": {verdict}')
        failed += verdict == 'ok'
    print('refusal model:', 'PASS' if not failed else f'{failed} FAILED')
    return bool(failed)


if __name__ == '__main__':
    sys.exit(main())
