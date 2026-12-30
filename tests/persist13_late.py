#!/usr/bin/env python3
"""everysec and no are promises in seconds, on a slow device too (storage_io.h, rule 3).

The memory for records that wait was the only bound: a third of what is free. With 700 GB free, a device of
10 MB/s and writers that never stop the log was hours behind before a writer was held, and a crash lost that
much. Now an owner takes no new command either while its own oldest record waits for longer than two seconds,
for its sync under everysec and for its write under no, as Redis stops for a sync that is two seconds late; and
while more is staged than the log writes in the time that it has.

  kill     the syscall engine on a device of 10 MB/s (persist13_slowdisk.c), 64 GB of memory to stage in, a
           kill -9 at a random moment, for each policy. A restart tells what the crash has lost: the age of the
           oldest lost write, and how long a stretch of acknowledged writes is gone. The clients go at the pace
           of the device before the kill, and none of them waits for long.
  groups   the same device under MSET and MULTI over the shards of all workers, with single writes between: a
           held worker holds up groups of others, and all of it goes on, ends, and comes back whole.
  sync     writes are fast and a sync takes 3 s (persist13_slowsync.c). Nothing is refused, so only the age
           holds: the workers that write stand still and go on with each sync. PING goes on everywhere, and so
           do the reads of a worker without late records.
  healthy  a device that keeps up: writers without a pause for some seconds, and no owner ever waits.
  away     the worker that writes the log sits in one command. That says nothing about the device: the writers
           of the others go on, and are held only when the log is late for them, after two seconds."""
import argparse
import os
from pathlib import Path
import random
import signal
import subprocess
import sys
import threading
import time
import traceback

import _lib
from persist13_lib import LEGS, Load, Run, Server

BOUND = 2.0
RATE = 10e6


def shim(run, name):
    path = run.path / (name + '.so')
    if not path.exists():
        subprocess.run(['cc', '-O1', '-shared', '-fPIC', '-o', path, Path(__file__).with_name('persist13_%s.c' % name)], check=True)
    return str(path)


def slow_disk(run):
    return {'LD_PRELOAD': shim(run, 'slowdisk'), 'PERSIST13_RATE': str(RATE), 'PERSIST13_LATE': '1',
            'TOMO_STORAGE_ROOM': str(64 << 30)}


def holds(c):
    p = _lib.info(c, 'persistence')
    return int(p['aof_holds_memory']), int(p['aof_holds_late'])


class Groups(threading.Thread):
    """MSET or MULTI over keys of every worker, all of one value."""

    def __init__(self, conn, name, keys, multi):
        super().__init__(daemon=True)
        self.conn, self.keys, self.multi, self.stop, self.i, self.slowest = conn, ['%s:%s' % (name, k) for k in keys], multi, False, -1, 0
        self.dead = None

    def run(self):
        try:
            self.work()
        except (OSError, EOFError, TimeoutError) as error:
            self.dead = repr(error)[:120]

    def work(self):
        while not self.stop:
            value, at = 'g%d:%s' % (self.i + 1, 'x' * 200), time.monotonic()
            pairs = [w for k in self.keys for w in (k, value)]
            if self.multi:
                self.conn.raw(_lib.encode('MULTI') + b''.join(_lib.encode('SET', *pairs[i:i + 2]) for i in range(0, len(pairs), 2)) + _lib.encode('EXEC'))
                replies = [self.conn.read() for _ in range(len(self.keys) + 2)]
                assert replies[-1] == [b'OK'] * len(self.keys), replies[-1]
            else:
                assert self.conn.cmd('MSET', *pairs) == b'OK'
            self.slowest = max(self.slowest, time.monotonic() - at)
            self.i += 1


def lost(load, server_state, killed):
    """(age, stretch, writes) of what a crash took from one connection. Its keys come round in turn, so the
    first write behind the one that a key came back with is the oldest lost one."""
    oldest, writes = None, 0
    for sid, keys in load.shards.items():
        mine = keys[load.slot::load.slots]
        for place, key in enumerate(mine):
            if key not in load.acked:
                continue
            last = int(load.acked[key].split(':')[1])
            back = server_state(key)
            back = int(back.split(b':')[1]) if back else place - len(mine)
            missing = range(back + len(mine), last + 1, len(mine))
            writes += len(missing)
            if missing:  # the kill can have cut the last pipeline between two replies
                at = load.done[missing[0]] if missing[0] < len(load.done) else killed
                oldest = min(oldest, at) if oldest else at
    return (killed - oldest, load.done[-1] - oldest, writes) if oldest else (0., 0., 0)


def kill(run, policy, leg, size, seconds, round_, mixed=False):
    label = 'kill-%s-%s-%d%s' % (leg, policy, round_, '-groups' if mixed else '')
    args = ['--net-io', 'epoll', '--appendonly', 'yes', '--appendfsync', policy, '--key-lb', '0', '--client-lb', '0',
            '--strict-order', '1' if leg == 'strict' else '0']
    with Server(run, label, args, env=slow_disk(run)) as server:
        table = server.owners(candidates=2000)
        monitor = server.on(0, timeout=60)
        loads = [Load(conn, {sid: keys[:4] for sid, keys in table[owner].items()}, slot, 2, size)
                 for owner in sorted(table) if owner != max(table)
                 for slot, conn in enumerate(server.on(owner, timeout=60, count=2))]
        # With groups over all shards a write can have to stand behind one that is not decided.
        many = [Groups(server.conn(60), 'g%d' % i, [keys[5] for shards in table.values() for keys in shards.values()], i % 2)
                for i in range(4 if mixed else 0)]
        begin = time.monotonic()
        for load in loads + many: load.start()
        time.sleep(seconds)
        counted = holds(monitor)
        killed = time.monotonic()
        server.stop(sig=signal.SIGKILL)
        for load in loads + many: load.join(timeout=60)
        # Record and frame headers, key and counters beside the value. A frame can hold several records.
        pace = sum(load.ok for load in loads) * (size + 86) / (killed - begin)
        gap = max(load.gap(begin, killed) for load in loads)
        errors = [e for load in loads for e in load.errors]
        monitor.close()
    with Server(run, label, args) as server:
        c = server.conn(60)
        losses = [lost(load, lambda key: c.cmd('GET', key), killed) for load in loads]
        torn = [t.keys[0] for t in many if len({c.cmd('GET', k) for k in t.keys}) != 1]
        c.close()
        server.stop()
    age, stretch, writes = max(x[0] for x in losses), max(x[1] for x in losses), sum(x[2] for x in losses)
    print('%s: killed after %.1f s; %.1f MB/s; longest wait %.2f s; %d of %d acknowledged writes lost, the oldest %.2f s '
          'before the kill, a stretch of %.2f s; owners held %d times for memory, %d for time' % (
              label, seconds, pace / 1e6, gap, writes, sum(load.ok for load in loads), age, stretch, *counted), flush=True)
    for load in loads + many: load.conn.close()
    if mixed:
        print('%s: %d groups, the slowest %.2f s' % (label, sum(t.i + 1 for t in many), max(t.slowest for t in many)), flush=True)
        run.check(label + ': no group is torn', torn, [])
    run.check(label + ': no write was refused', errors[:3], [])
    # The strict engine's replies wait for the write, so its clients pace themselves.
    run.check(label + ': owners waited for time and not for memory', counted, lambda n: n[0] == 0 and (n[1] > 0 or leg == 'strict'))
    # Beyond what the device has written there is what waits, and that is worth two seconds at most.
    run.check(label + ': clients go at the pace of the device (MB/s)', round(pace / 1e6, 1),
              lambda rate: .5 * RATE / 1e6 <= rate <= RATE / 1e6 * 1.1 * (seconds + BOUND) / seconds)
    # (One that stood behind a group waits for that first: about one write more.)
    run.check(label + ': the oldest lost write (s before the kill)', round(age, 2),
              lambda s: s <= (0 if leg == 'strict' else BOUND + .25 + (1. if mixed else 0)))
    # Once, at the begin, all that memory took before the device had shown how slow it is: a write has to be under
    # way for 10 ms, and then every owner ends its pass of commands. 20 to 35 MB here.
    run.check(label + ': no client waits for long', round(gap, 2), lambda s: s <= BOUND + 2.)
    return age, stretch, gap


def groups(run, leg, seconds):
    label = 'groups-' + leg
    args = ['--net-io', 'epoll', '--appendonly', 'yes', '--appendfsync', 'no', '--key-lb', '0', '--client-lb', '0', '--atomic', '1',
            '--strict-order', '1' if leg == 'strict' else '0']
    with Server(run, label, args, env=slow_disk(run)) as server:
        table = server.owners(candidates=2000)
        monitor = server.on(0, timeout=60)
        # One key of every shard: a group has a part on each worker, held or not.
        spread = [keys[5] for shards in table.values() for keys in shards.values()]
        singles = [Load(conn, {sid: keys[:4] for sid, keys in table[owner].items()}, slot, 2, 1000)
                   for owner in sorted(table) if owner != max(table)
                   for slot, conn in enumerate(server.on(owner, timeout=60, count=2))]
        many = [Groups(server.conn(90), 'g%d' % i, spread, i % 2) for i in range(8)]
        for t in singles + many: t.start()
        most, end = 0, time.monotonic() + seconds
        empty = server.rss()
        while time.monotonic() < end:
            most = max(most, server.rss())
            time.sleep(.05)
        counted = holds(monitor)
        for t in singles: t.stop.set()
        for t in many: t.stop = True
        begin = time.monotonic()
        for t in singles + many: t.join(90)
        ended = time.monotonic() - begin
        hung = [t for t in singles + many if t.is_alive()]
        print('%s: %d groups, %d single writes; the slowest group %.2f s; all quiet after %.2f s; %d MB more memory at most; owners '
              'held %d and %d times' % (label, sum(t.i + 1 for t in many), sum(t.ok for t in singles), max(t.slowest for t in many),
                                        ended, (most - empty) >> 20, *counted), flush=True)
        run.check(label + ': what waits is worth seconds of the device, also behind groups (MB more memory)', (most - empty) >> 20,
                  lambda mb: mb < 100)
        run.check(label + ': every group and every write ends', (len(hung), [t.dead for t in singles + many if t.dead]), (0, []))
        run.check(label + ': every connection made its groups', min(t.i for t in many), lambda n: n >= 1)
        run.check(label + ': owners were held for time', counted[1], lambda n: n > 0 or leg == 'strict')
        run.check(label + ': a clean stop writes the rest', server.stop(), 0)
        monitor.close()
        for t in singles + many: t.conn.close()
    with Server(run, label, args) as server:
        c = server.conn(60)
        torn = [(t.keys[0], len(got)) for t in many for got in [{c.cmd('GET', k) for k in t.keys}] if len(got) != 1 or not next(iter(got)).startswith(b'g%d:' % t.i)]
        run.check(label + ': each group is back whole, with its last value', torn, [])
        bad = [k for t in singles for k, v in t.acked.items() if c.cmd('GET', k) != v.encode()]
        run.check(label + ': so is each single write', bad[:3], [])
        c.close()
        server.stop()


def slow_sync(run, leg, took, seconds):
    label = 'sync-' + leg
    env = {'LD_PRELOAD': shim(run, 'slowsync'), 'PERSIST13_SYNC_MS': str(int(took * 1000)), 'TOMO_STORAGE_ROOM': str(64 << 30)}
    args = ['--net-io', 'epoll', '--appendonly', 'yes', '--appendfsync', 'everysec', '--key-lb', '0', '--client-lb', '0',
            '--strict-order', '1' if leg == 'strict' else '0']
    with Server(run, label, args, env=env) as server:
        table = server.owners(candidates=2000)
        tids = sorted(table)
        quiet, writers = tids[0], tids[1:]  # `quiet` gets no write but one before the start
        monitor = server.on(quiet, timeout=60)
        key = next(iter(table[quiet].values()))[0]
        assert monitor.cmd('SET', key, 'old') == b'OK'
        time.sleep(2 * took + 1)
        loads = [Load(server.on(owner, timeout=60), {sid: keys[:2] for sid, keys in table[owner].items()}, 0, 1) for owner in writers]
        pings = {tid: server.on(tid, timeout=60) for tid in tids}
        slowest = {'PING': 0, 'GET': 0}
        before = holds(monitor)
        begin = time.monotonic()
        for load in loads: load.start()
        while time.monotonic() < begin + seconds:
            for name, conns, words in (('PING', pings.values(), ('PING',)), ('GET', [monitor], ('GET', key))):
                for conn in conns:
                    at = time.monotonic()
                    assert conn.cmd(*words) in (b'PONG', b'old')
                    slowest[name] = max(slowest[name], time.monotonic() - at)
            time.sleep(.01)
        end = time.monotonic()
        for load in loads: load.stop.set()
        for load in loads: load.join(60)
        after = holds(monitor)
        gaps = [load.gap(begin, end) for load in loads]
        # Seconds in which some pipeline was answered: writers stand still for a part of the time.
        print('%s: a sync takes %.1f s; writers waited %.2f to %.2f s at a time; slowest PING %.3f s, read of a worker without '
              'late records %.3f s; owners held %d and %d times' % (label, took, min(gaps), max(gaps), slowest['PING'], slowest['GET'],
                                                                   after[0] - before[0], after[1] - before[1]), flush=True)
        run.check(label + ': no write was refused, no connection died', ([e for x in loads for e in x.errors][:3], [x.dead for x in loads if x.dead]), ([], []))
        run.check(label + ': each writing worker was held for time, more than once, and none for memory',
                  (after[0] - before[0], after[1] - before[1]), lambda n: n[0] == 0 and n[1] >= 2 * len(writers))
        run.check(label + ': writers stand still from two seconds on until a sync has ended', round(min(gaps), 2),
                  lambda s: s >= took - BOUND - .3)
        # At worst a record waits for the rest of one sync and the whole next one.
        run.check(label + ': and each hold ends', round(max(gaps), 2), lambda s: s <= 2 * took)
        run.check(label + ': PING and the reads of other workers go on', {k: round(v, 3) for k, v in slowest.items()}, lambda s: max(s.values()) < .3)
        run.check(label + ': clean stop', server.stop(), 0)
        for conn in list(pings.values()) + [monitor] + [x.conn for x in loads]: conn.close()


def healthy(run, leg, policy, seconds):
    label = 'healthy-%s-%s' % (leg, policy)
    args = ['--appendonly', 'yes', '--appendfsync', policy, '--key-lb', '0', '--client-lb', '0'] + LEGS[leg]
    with Server(run, label, args) as server:
        table = server.owners(candidates=2000)
        monitor = server.on(0, timeout=60)
        loads = [Load(conn, {sid: keys[:4] for sid, keys in table[owner].items()}, slot, 2, 100)
                 for owner in sorted(table) for slot, conn in enumerate(server.on(owner, timeout=60, count=2))]
        many = [Groups(server.conn(60), 'g%d' % i, [keys[5] for shards in table.values() for keys in shards.values()][i::4], i % 2) for i in range(4)]
        begin = time.monotonic()
        for load in loads + many: load.start()
        time.sleep(seconds)
        counted, end = holds(monitor), time.monotonic()
        for load in loads: load.stop.set()
        for t in many: t.stop = True
        for load in loads + many: load.join(60)
        print('%s: %d writes, longest wait %.2f s; %d groups, the slowest %.3f s; owners held %d and %d times' % (
            label, sum(load.ok for load in loads), max(load.gap(begin, end) for load in loads), sum(t.i + 1 for t in many),
            max(t.slowest for t in many), *counted), flush=True)
        run.check(label + ': nobody waits for a log that keeps up', counted, (0, 0))
        run.check(label + ': clean stop', server.stop(), 0)
        for conn in [monitor] + [x.conn for x in loads + many]: conn.close()


BUSY = 'local n = 0 for i = 1, tonumber(ARGV[1]) do n = n + i % 7 end return 1'  # the clock stands still in a script


def away(run, leg):
    label = 'away-%s' % leg
    args = ['--appendonly', 'yes', '--appendfsync', 'everysec', '--key-lb', '0', '--client-lb', '0', '--busy-reply-threshold', '600000',
            '--auto-aof-rewrite-percentage', '0'] + LEGS[leg]
    with Server(run, label, args) as server:
        table = server.owners(candidates=2000)
        monitor, writer = server.on(0, timeout=60), max(table)
        stuck, key = server.on(writer, timeout=60), next(iter(table[writer].values()))[0]
        loads = [Load(server.on(owner, timeout=60), {sid: keys[:2] for sid, keys in table[owner].items()}, 0, 1, 100)
                 for owner in sorted(table) if owner != writer]
        def busy(count):
            at = time.monotonic()
            assert stuck.cmd('EVAL', BUSY, 1, key, int(count)) == 1
            return time.monotonic() - at
        rate = 2e7 / min(busy(2e7) for _ in range(3))
        for load in loads: load.start()
        time.sleep(1.)
        found = {}
        for name, commands in (('short', [.1] * 5 + [.3] * 4), ('long', [4.])):
            before, begin = holds(monitor), time.monotonic()
            for seconds in commands:
                busy(seconds * rate)
                time.sleep(.02)
            end, after = time.monotonic(), holds(monitor)
            time.sleep(3.)
            # The longest wait that began beside the command: its time, and when it began.
            marks = [[begin] + [t for t in load.done if t >= begin] for load in loads]
            wait, at = max((b - a, a - begin) for m in marks for a, b in zip(m, m[1:]) if a <= end)
            found[name] = wait, at, after[0] - before[0], after[1] - before[1], end - begin
        for load in loads: load.stop.set()
        for load in loads: load.join(60)
        print('%s: %d writes; longest wait and holds for memory and time while the worker that writes the log is in commands of 0.1 and 0.3 s: '
              '%.3f s (after %.2f), %d, %d; in one of 4 s: %.3f s (after %.2f), %d, %d' % ((label, sum(load.ok for load in loads)) + found['short'][:4] + found['long'][:4]), flush=True)
        run.check(label + ': the writers of the others go on beside it', (round(found['short'][0], 3),) + found['short'][2:4],
                  lambda x: x[0] < .15 and x[1] == 0)
        # A sync begins once a second. So the oldest record is up to a second old when the worker goes away, and is owed
        # for two seconds one to two seconds later. They wait until the command has ended and the log has synced.
        run.check(label + ': and wait when their records are owed for two seconds, not before',
                  tuple(round(x, 2) for x in found['long']),
                  lambda x: .9 < x[1] < 2.3 and x[0] + x[1] < x[4] + 1. and x[2] == 0 and x[3] >= len(loads))
        run.check(label + ': everybody was answered', [load.errors[:2] or load.dead for load in loads if load.errors or load.dead], [])
        run.check(label + ': clean stop', server.stop(), 0)
        for conn in [monitor, stuck] + [load.conn for load in loads]: conn.close()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--rounds', type=int, default=2, help='kills for each policy')
    p.add_argument('--arms', default='kill,groups,sync,healthy,away')
    p.add_argument('--seed', type=int, default=13)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, memory=True)
    dice = random.Random(args.seed)
    cases = []
    if 'kill' in args.arms:
        for i in range(args.rounds):
            for policy in ('everysec', 'no'):
                cases.append(lambda i=i, policy=policy: kill(run, policy, 'epoll', dice.choice((100, 1000, 20000)), dice.uniform(3., 9.), i))
        cases.append(lambda: kill(run, 'everysec', 'strict', 1000, 5., 0))
        cases += [lambda policy=policy: kill(run, policy, 'epoll', 1000, 6., 0, True) for policy in ('everysec', 'no')]
    if 'groups' in args.arms: cases += [lambda leg=leg: groups(run, leg, 8.) for leg in ('epoll', 'strict')]
    if 'sync' in args.arms: cases += [lambda leg=leg: slow_sync(run, leg, 3., 14.) for leg in ('epoll', 'strict')]
    if 'healthy' in args.arms:
        cases += [lambda leg=leg: healthy(run, leg, 'everysec', 5.) for leg in LEGS] + [lambda: healthy(run, 'uring', 'no', 5.)]
    if 'away' in args.arms: cases += [lambda leg=leg: away(run, leg) for leg in ('uring', 'epoll')]
    worst = []
    for case in cases:
        try:
            result = case()
            if result: worst.append(result)
        except Exception:
            traceback.print_exc()
            run.check('completed', False, True)
    if worst:
        print('over %d kills: the oldest lost write %.2f s before the kill, the longest lost stretch %.2f s, the longest wait of a '
              'client %.2f s' % (len(worst), max(w[0] for w in worst), max(w[1] for w in worst), max(w[2] for w in worst)), flush=True)
    return bool(run.finish('persist13_late'))


if __name__ == '__main__':
    sys.exit(main())
