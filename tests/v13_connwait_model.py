#!/usr/bin/env python3
"""Every order of steps around a connection that leaves its worker's walk (docs/design/sleep-and-wakeup.md).

One connection has a command on another worker, the owner, and a next step that must wait for it:
until that command has executed, until it is retired, or (a blocked command) until the owner asks
for its next step and there is room to take it. The worker runs its loop: take the notice, look,
leave the walk, serve, and sleep when nothing was work. The search covers every interleaving with
the steps of the owner. Three things must be impossible:
  lost  a state from which the next step never starts, although the owner has done its part;
  late  the next step starts only because the timer of the idle worker looked again. (The room of
        the blocked command is the known exception: nobody announces it, so it stays in the walk.)
        In 'executed, log' the log never ends: what has executed must be enough;
  spin  the worker goes round without sleeping while the owner does nothing.
The rules are read out of the source; one whose text is gone is gone from the model too. Then each
rule is removed in turn, and the search must find what it prevents."""
from collections import deque
from pathlib import Path
import sys
from typing import NamedTuple

from v13_litmus import ACQ, REL, SC, cxx, fence, load, rmw, selftest, store, tso

SRC = Path(__file__).resolve().parents[1] / 'src'
# rule -> (file, text that carries it, what it says)
RULES = {
    'done_first': ('core/ex_execute.inc', 'op.state.store(OpState::Done, std::memory_order_release);\n#if',
                   'the owner stores the result before it gives the notice'),
    'notice_marks': ('core/io_loop.h', 'if (c->held_up() || (tls_context_ && c->is_tls())) mark_active(c);',
                     'a notice puts a connection whose input waits back into the walk'),
    'retire_is_work': ('core/io_loop.h', 'return n + pubsub_work;', 'after a notice and after a retirement the worker makes another pass'),
    'owed_serve_stays': ('core/io_loop.h', '(c.serve_pending() && (tls || c.has_input() || !c.recv_armed())))\n            return false;',
                         'one whose input waits behind replies still to be served, here or in the socket, stays in the walk'),
    'wait_is_no_work': ('core/io_loop.h', 'work += !parse_waits(dispatch_result);', 'looking at a frame that waits is not work'),
    'ask_then_look': ('core/io_loop.h', 'c.want_executed();\n        return DispatchResult::Progress;',
                      'after the first request the state is looked at once more'),
    'held_announced': ('core/ex_execute.inc', 'if (t.client->wants_executed()) notify_sender(t.client);\n        return true;',
                       'a command that waits for the log gives notice if it was asked to'),
    'owed_step_stays': ('core/io_loop.h', 'c.capacity_wait() || !blocking_resume_owed(c);',
                        'a blocked command whose next step is due stays in the walk'),
}


class S(NamedTuple):
    owner: int = 0       # position in the owner's list of steps
    p: int = 0           # 0 runs, 1 has executed and waits for the log, 2 done / next step asked for
    bit: bool = False    # the notice
    asked: bool = False
    room: bool = False
    pc: int = 0
    work: bool = False
    walk: bool = True
    serve: bool = False
    retired: bool = False
    seen: str = ''
    asleep: bool = False
    started: bool = False


def owner_steps(kind, rules):
    done = [('p', 2), ('bit',)] if 'done_first' in rules else [('bit',), ('p', 2)]
    if kind == 'executed, log': return [('p', 1)] + [('bit if asked',)] * ('held_announced' in rules)
    if kind == 'blocked': return done + [('room',)]
    return done


def io_step(s, kind, rules):
    if s.pc == 0:  # take the notice
        s = s._replace(pc=1, work=False)
        if s.bit: s = s._replace(bit=False, serve=True, work='retire_is_work' in rules, walk=s.walk or 'notice_marks' in rules)
        return s
    if s.pc == 1:  # look
        if not s.walk or s.started: return s._replace(pc=3)
        ready = {'executed': s.p >= 1, 'executed, log': s.p >= 1, 'retired': s.retired,
                 'blocked': s.p == 2 and s.room}[kind]
        if ready: return s._replace(pc=2, started=True, work=True, seen='go')
        if kind == 'executed, log' and not s.asked:
            return s._replace(pc=5)
        seen = 'due' if kind == 'blocked' and s.p == 2 and 'owed_step_stays' in rules else 'wait'
        return s._replace(pc=2, seen=seen, work=s.work or 'wait_is_no_work' not in rules)
    if s.pc == 5:  # ask to be told, too late for the look just made
        again = 'ask_then_look' in rules
        return s._replace(pc=2, asked=True, seen='again' if again else 'wait', work=s.work or again)
    if s.pc == 2:  # leave the walk
        stays = s.seen != 'wait' or (s.serve and 'owed_serve_stays' in rules)
        return s._replace(pc=3, walk=stays, seen='')
    if s.pc == 3:  # serve
        gone = s.serve and s.p == 2 and not s.retired and kind != 'blocked'
        return s._replace(pc=4, serve=False, retired=s.retired or gone,
                          work=s.work or (gone and 'retire_is_work' in rules))
    # The doorbell is checked before the sleep (v13_wake_litmus.py has that protocol).
    return s._replace(pc=0, asleep=not s.work and not s.bit)


def successors(s, kind, rules):
    if not s.asleep: yield 'io', io_step(s, kind, rules)
    elif s.bit: yield 'wake', s._replace(asleep=False)
    else: yield 'beat', s._replace(asleep=False)  # the timer of an idle worker; it looks at the walk only
    steps = owner_steps(kind, rules)
    if s.owner < len(steps):
        what, t = steps[s.owner], s._replace(owner=s.owner + 1)
        if what[0] == 'p': t = t._replace(p=what[1])
        elif what[0] == 'room': t = t._replace(room=True)
        elif what[0] == 'bit' or s.asked: t = t._replace(bit=True)
        yield 'owner', t


def explore(kind, rules):
    edges, queue = {}, deque([S()])
    while queue:
        s = queue.popleft()
        if s in edges: continue
        edges[s] = list(successors(s, kind, rules))
        queue.extend(t for _, t in edges[s])
    back = {}
    for s, out in edges.items():
        for what, t in out: back.setdefault(t, []).append((what, s))
    def reaches_start(timer):
        good, queue = set(), deque(s for s in edges if s.started)
        while queue:
            s = queue.popleft()
            if s in good: continue
            good.add(s)
            queue.extend(t for what, t in back.get(s, ()) if timer or what != 'beat')
        return len(good) == len(edges)
    found = set()
    if not reaches_start(True): found.add('lost')
    elif kind != 'blocked' and not reaches_start(False): found.add('late')
    # Without the owner the worker's steps are a function: follow them until it sleeps.
    for s in edges:
        if s.started: continue
        path = set()
        while not s.asleep and not s.started and s not in path:
            path.add(s)
            s = io_step(s, kind, rules)
        if s in path: found.add('spin')
    return found, len(edges)


def asked(io_fence, owner_sc, x86=False):
    """The request and the state cross each other: one side must see the other.
    On x86 a seq_cst store is an exchange, which drains the store buffer."""
    def put(loc, sc):
        if x86 and sc: return rmw(loc, lambda _: 1)
        return store(loc, 1, SC if sc else REL)

    def io():
        yield put('asked', True)
        if io_fence: yield fence()
        return (yield load('state', ACQ))

    def owner():
        yield put('state', owner_sc)
        return (yield load('asked', SC))
    return {'io': io, 'owner': owner}, {'asked': 0, 'state': 0}


def main():
    failed = 0
    def check(label, ok):
        nonlocal failed
        failed += not ok
        print('ok  ' if ok else 'FAIL', label)
    rules = {name for name, (path, text, _) in RULES.items() if text in (SRC / path).read_text()}
    check('every rule is in the source' + ''.join(f'; missing: {r}' for r in RULES if r not in rules),
          rules == set(RULES))
    kinds = ('executed', 'executed, log', 'retired', 'blocked')
    for kind in kinds:
        found, states = explore(kind, rules)
        check(f'{kind}: {states} states, {sorted(found) or "nothing lost or late, no spin"}', not found)
    for rule in RULES:
        found = {kind: sorted(f) for kind in kinds if (f := explore(kind, set(RULES) - {rule})[0])}
        check(f'without "{RULES[rule][2]}": {found}', bool(found))
    selftest()
    def missed(io_fence, owner_sc):
        return any(not any(value for _, value in seen) for model, x86 in ((cxx, False), (tso, True))
                   for seen, _ in model(*asked(io_fence, owner_sc, x86)))
    conn = (SRC / 'net/conn.h').read_text().split('void want_executed()', 1)[1].split('}', 1)[0]
    aof = (SRC / 'persist/aof.cc').read_text()
    has_fence = 'atomic_thread_fence(std::memory_order_seq_cst)' in conn
    has_sc = 'op.state.store(OpState::AofWait, std::memory_order_seq_cst);' in aof
    check('request and state: one side sees the other', not missed(has_fence, has_sc))
    check('without the fence of the request', missed(False, True))
    check('without the order of the owner\'s store', missed(True, False))
    print(f'v13_connwait_model: {failed} failed checks')
    return bool(failed)


if __name__ == '__main__':
    sys.exit(main())
