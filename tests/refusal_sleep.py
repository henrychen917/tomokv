#!/usr/bin/env python3
"""Whoever was refused sleeps, and the end of the refusal wakes him (docs/design/sleep-and-wakeup.md, "Refusals").

Three refusals that used to be asked about in every pass, or after a time of 1 us to 1 ms:
- a commit that is still open holds the commit watermark below the ticket of a version that a unit with
  claims meets. DEBUG ATOMIC-COMMIT-DELAY keeps one open for as long as the test needs, in strict order
  DEBUG STRICT-M-HOLD;
- a read from before holds a FLUSH. DEBUG ATOMIC-FANOUT-DEFER keeps the parts of an MGET back;
- a multi-key write under way crosses an EXEC, which then starts over.
The first two parts measure the CPU time of all threads while the refusal lasts, and how long the command
takes once it is over. The third one is load: every command is answered, and no timer finds work that
nobody has announced. With strict order also a reply is held behind an open commit. Its worker used to
wake every millisecond for it."""
import argparse
import os
from pathlib import Path
import random
import re
import select
import sys
import threading
import time
import traceback

from authfix import Run, Server
from step_sleep import connect_off, thread_cpu
from versions_kept import frame, stat, wait


def keys_by_worker(c, want):
    """Workers with keys on `want` different shards of theirs: [(worker, [keys])]."""
    batch = [f'k{i}' for i in range(2000)]
    found = {}
    for key, (shard, who) in zip(batch, c.cmd('DEBUG', 'SHARDS', *batch)):
        found.setdefault(who, {}).setdefault(shard, key)
    return [(who, list(shards.values())[:want]) for who, shards in sorted(found.items()) if len(shards) >= want]


def busy_threads(server, seconds):
    before, since = thread_cpu(server.process.pid), time.monotonic()
    time.sleep(seconds)
    after, took = thread_cpu(server.process.pid), time.monotonic() - since
    return [round(s, 2) for s in sorted(((after[t] - before[t]) / took for t in after if t in before), reverse=True)[:5]]


def hold_m(control, on):
    """In strict order whoever needs the time waits for an open commit (src/core/command_clock.h), which lasts a few
    instructions, so ATOMIC-COMMIT-DELAY would delay every command. This keeps the watermark back and lets the others go."""
    control.cmd('DEBUG', 'STRICT-M-HOLD', 'on' if on else 'off')


def open_commit(run, label, server, ctl, strict):
    (stalled, (x, x2)), (_, (y, y2)), (_, (z, _z2)) = keys_by_worker(ctl, 2)[:3]
    commands = {
        'DEL': [('DEL', y, z)], 'MSETNX': [('MSETNX', y, 1, z, 1)], 'RENAME': [('RENAME', y, z)],
        'EXEC': [('MULTI',), ('INCR', y), ('INCR', z), ('EXEC',)],
        'EXEC reads': [('MULTI',), ('GET', y), ('GET', z), ('EXEC',)],
        'EXEC on one shard': [('MULTI',), ('GET', y), ('EXEC',)],
        'EVAL': [('EVAL', "redis.call('SET',KEYS[1],1); return redis.call('SET',KEYS[2],1)", 2, y, z)],
    }
    for name, sent in commands.items():
        conns = [connect_off(server, stalled, []) for _ in range(4)]
        control, a, b, c = conns
        try:
            if strict:
                hold_m(control, True)
            else:
                control.cmd('DEBUG', 'ATOMIC-COMMIT-DELAY', 500000)
                a.sock.sendall(frame('MSET', x, 1, x2, 1))
                time.sleep(.05)
                control.cmd('DEBUG', 'ATOMIC-COMMIT-DELAY', 0)
            b.sock.sendall(frame('MSET', y, 1, z, 1))  # decided, and above the watermark
            time.sleep(.02)
            c.sock.sendall(b''.join(frame(*cmd) for cmd in sent))
            time.sleep(.03)
            share = busy_threads(server, .25)
            if strict:
                run.check(f'{label} open commit, {name}: nobody is busy', share, lambda v: v[0] < .3)
                if len(sent) == 1:  # MULTI and what is queued are answered at once
                    run.check(f'{label} open commit, {name}: it waits', not select.select([c.sock], [], [], 0)[0], True)
                hold_m(control, False)
            else:
                run.check(f'{label} open commit, {name}: only the worker that commits is busy', share, lambda v: v[0] > .5 and v[1] < .3)
                a.read()
            free = time.monotonic()
            b.read()
            for _ in sent:
                c.read()
            lag = round((time.monotonic() - free) * 1000, 1)
            run.check(f'{label} open commit, {name}: goes on at once when it has closed (ms)', lag, lambda v: v < 25)
        finally:
            for conn in conns:
                conn.__exit__(None, None, None)


def sleeps(pid):
    """How often the threads of the server have gone to sleep."""
    count = 0
    for tid in os.listdir(f'/proc/{pid}/task'):
        text = Path(f'/proc/{pid}/task/{tid}/status').read_text()
        count += int(re.search(r'\nvoluntary_ctxt_switches:\s+(\d+)', text)[1])
    return count


def held_reply(run, label, server, ctl):
    """Strict order: a write is done, and its reply waits for the older commit that is still open."""
    (stalled, _), (_, (y, _y2)), (_, (z, _z2)) = keys_by_worker(ctl, 2)[:3]
    conns = [connect_off(server, stalled, []) for _ in range(2)]
    control, b = conns
    try:
        hold_m(control, True)
        b.sock.sendall(frame('MSET', y, 1, z, 1))
        time.sleep(.05)
        before = sleeps(server.process.pid)
        time.sleep(.25)
        woken = sleeps(server.process.pid) - before
        run.check(f'{label} held reply: it waits for the older commit', not select.select([b.sock], [], [], 0)[0], True)
        hold_m(control, False)
        free = time.monotonic()
        b.read()
        run.check(f'{label} held reply: nobody wakes every millisecond meanwhile (wakes in 0.25 s)', woken, lambda v: v < 100)
        run.check(f'{label} held reply: goes on at once when it has closed (ms)', round((time.monotonic() - free) * 1000, 1), lambda v: v < 25)
    finally:
        for conn in conns:
            conn.__exit__(None, None, None)


def read_before_flush(run, label, server, ctl):
    (_, (y, _y2)), (_, (z, _z2)) = keys_by_worker(ctl, 2)[1:3]
    for name in ('FLUSHALL', 'FLUSHDB'):
        with server.client() as control, server.client() as reader, server.client() as flusher:
            for c in (control, reader, flusher):
                c.sock.settimeout(30)
            control.cmd('MSET', y, 1, z, 1)
            control.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 500000)
            # An EXEC takes its point when it is sent, also with local reads.
            reader.sock.sendall(b''.join(frame(*c) for c in (('MULTI',), ('GET', y), ('GET', z), ('EXEC',))))
            time.sleep(.05)
            control.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0)
            flusher.sock.sendall(frame(name))
            time.sleep(.05)
            share = busy_threads(server, .25)
            # The part of the read that the DEBUG command keeps back is asked about: that is one worker.
            run.check(f'{label} read before {name}: no other worker is busy', share, lambda v: v[1] < .3)
            reply = [reader.read() for _ in range(4)][-1]
            free = time.monotonic()
            run.check(f'{label} read before {name}: the read shows what was there', reply, [b'1', b'1'])
            flusher.read()
            run.check(f'{label} read before {name}: goes on at once when the read is through (ms)',
                      round((time.monotonic() - free) * 1000, 1), lambda v: v < 25)
            run.check(f'{label} read before {name}: the keys are gone', control.cmd('EXISTS', y, z), 0)


def crossing(run, label, server, seconds):
    """Multi-key writes on the keys of transactions. What crosses starts over, without a time in between."""
    stop, failed, taken, writes = time.monotonic() + seconds, [], [], [0]

    def writer(seed):
        r = random.Random(seed)
        try:
            with server.client() as c:
                c.sock.settimeout(20)
                while time.monotonic() < stop:
                    batch = [frame('MSET', *sum(([f'h{i}', seed] for i in r.sample(range(6), 3)), [])) for _ in range(16)]
                    c.sock.sendall(b''.join(batch))
                    writes[0] += sum(c.read() == b'OK' for _ in batch)
        except Exception as error:
            failed.append(f'writer {seed}: {error!r}')

    def unit(seed):
        r = random.Random(seed)
        try:
            with server.client() as c:
                c.sock.settimeout(20)
                while time.monotonic() < stop:
                    k = [f'h{i}' for i in r.sample(range(6), 3)]
                    batch = r.choice(([('MULTI',), ('INCR', k[0]), ('GET', k[1]), ('INCR', k[2]), ('EXEC',)],
                                      [('MSETNX', k[0], 1, k[1], 1)], [('DEL', *k)], [('COPY', k[0], k[1], 'REPLACE')]))
                    begin = time.monotonic()
                    c.sock.sendall(b''.join(frame(*x) for x in batch))
                    for _ in batch:
                        c.read()
                    taken.append(time.monotonic() - begin)
        except Exception as error:
            failed.append(f'unit {seed}: {error!r}')

    names = 'park_wakes_missing', 'park_work_unannounced', 'atomic_txn_blind_restarts'
    with server.client() as ctl:
        before = stat(ctl, *names)
        threads = [threading.Thread(target=f, args=(i,)) for i, f in enumerate([writer] * 4 + [unit] * 4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        after = stat(ctl, *names)
        taken.sort()
        run.check(f'{label} crossing writes: every command is answered', failed, [])
        run.check(f'{label} crossing writes: some units have started over', after[2] - before[2], lambda n: n > 0)
        run.check(f'{label} crossing writes: no timer found work that nobody had announced ({writes[0]} writes; {len(taken)} units, '
                  f'median {taken[len(taken) // 2] * 1000:.2f} ms, longest {taken[-1] * 1000:.0f} ms)',
                  [b - a for a, b in zip(before[:2], after[:2])], [0, 0])
        run.check(f'{label} crossing writes: nothing is left waiting', wait(lambda: stat(ctl, 'atomic_inflight')[0] == 0, 5), True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--seconds', type=float, default=3)
    p.add_argument('--legs', default='uring-0-16-0,epoll-0-1-0,uring-1-16-0,uring-0-16-1',
                   help='engine-strict-databases-readlocal, comma separated')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    for leg in args.legs.split(','):
        engine, strict, databases, read_local = leg.split('-')
        args.databases = int(databases)
        label = f'{engine}-strict{strict}-db{databases}-rl{read_local}'
        extra = ['--net-io', engine, '--strict-order', strict, '--read-local', read_local, '--enable-debug-command', 'yes']
        try:
            with Server(run, label, '1s', extra=extra) as server:
                with server.client() as ctl:
                    ctl.sock.settimeout(30)
                    open_commit(run, label, server, ctl, strict == '1')
                    if strict == '1':
                        held_reply(run, label, server, ctl)
                    read_before_flush(run, label, server, ctl)
                crossing(run, label, server, args.seconds)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed', False, True)
    failures = run.finish()
    print(f'refusal_sleep: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
