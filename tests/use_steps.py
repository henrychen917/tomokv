#!/usr/bin/env python3
"""When a key was last used: LRU eviction and OBJECT IDLETIME (docs/design/memory-and-eviction.md). One case per finding:

lru     Which keys go when room is needed (audit STORE.11, T4). Every third key is read again shortly
        before the pressure. With steps of 256 seconds as many of them were evicted as of the others.
        A small and a large data set, with a quiet server and with other clients at work, beside Redis
        7.4 under the same commands; with one shard and with many.
idle    OBJECT IDLETIME in seconds: after a pause, a read, a NO-TOUCH read, a RESTORE that names it, and
        beyond the 8,192 seconds after which a clock of five bits began anew.
reload  Keys that DEBUG RELOAD and DEBUG LOADAOF load count as used then (audit STORE.17, T26a). They had
        an idle time of up to 7,936 seconds, and were the first to be evicted."""
import argparse
from pathlib import Path
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server
from memory_budget import KB, MB, info, legs, pipeline

DEBUG = ['--enable-debug-command', 'yes']


class Busy:
    """Other clients that read keys of their own all the time."""
    def __init__(self, port, keys):
        self.port, self.keys, self.stop, self.done = port, keys, False, 0

    def work(self, number):
        with Resp(self.port) as c:
            c.sock.settimeout(60)
            batch = [('GET', f'busy:{(number * 7919 + j) % self.keys}') for j in range(self.keys)]
            while not self.stop:
                for at in range(0, len(batch), 100):
                    if self.stop: break
                    pipeline(c, batch[at:at + 100])
                    self.done += 100

    def __enter__(self):
        self.threads = [threading.Thread(target=self.work, args=(i,), daemon=True) for i in range(2)]
        for t in self.threads: t.start()
        return self

    def __exit__(self, *_):
        self.stop = True
        for t in self.threads: t.join()


def survivors(c, port, limit, keys, size, busy, pause):
    """Percent of the keys that were read again, and of the others, that are there after the pressure."""
    assert c.cmd('CONFIG', 'SET', 'maxmemory', 0) == b'OK' and c.cmd('FLUSHALL') == b'OK'
    assert c.cmd('CONFIG', 'SET', 'maxmemory-policy', 'allkeys-lru') == b'OK'
    assert c.cmd('CONFIG', 'SET', 'maxmemory', limit) == b'OK'
    value = b'v' * size
    others = keys // 20
    pipeline(c, [('SET', f'busy:{j}', value) for j in range(others)], 1000)
    clients = Busy(port, others) if busy else None
    if clients: clients.__enter__()
    try:
        pipeline(c, [('SET', 'c%06d' % j, value) for j in range(keys)], 1000)
        time.sleep(pause)
        for _ in range(3): pipeline(c, [('GET', 'c%06d' % j) for j in range(0, keys, 3)], 1000)
        time.sleep(pause)
        pipeline(c, [('SET', 'f%06d' % j, value) for j in range(keys * 5 // 4)], 1000)
    finally:
        if clients: clients.__exit__()
    there = pipeline(c, [('EXISTS', 'c%06d' % j) for j in range(keys)], 2000)
    kept = [there[j] for j in range(keys)]
    warm, cold = kept[::3], [kept[j] for j in range(keys) if j % 3]
    return 100 * sum(warm) / len(warm), 100 * sum(cold) / len(cold)


SETS = {'small': (5 * MB, 3000, 1000), 'large': (100 * MB, 60000, 1000)}


def idle(run, label, c, oracle, exact):
    """`exact`: to the second, as Redis. Uses by workers that read without the owner are exact to 256 seconds."""
    seconds = lambda key: c.cmd('OBJECT', 'IDLETIME', key)
    assert c.cmd('CONFIG', 'SET', 'maxmemory-policy', 'allkeys-lru') == b'OK'
    assert c.cmd('CONFIG', 'SET', 'maxmemory', 512 * MB) == b'OK'
    pipeline(c, [('SET', f'i:{j}', 'v') for j in range(500)])
    began = time.monotonic()
    run.check(f'{label}: a new key', seconds('i:0'), 0)
    # Other keys are used every quarter of a second, as on any server.
    while time.monotonic() - began < 4.2:
        pipeline(c, [('GET', f'i:{j}') for j in range(400, 500)])
        time.sleep(.25)
    ages = pipeline(c, [('OBJECT', 'IDLETIME', f'i:{j}') for j in range(400)])
    run.check(f'{label}: 400 keys after 4.2 seconds', [a for a in ages if not ((2 if exact else 0) <= a <= 5)], [])
    ages = pipeline(c, [('OBJECT', 'IDLETIME', f'i:{j}') for j in range(400, 500)])
    run.check(f'{label}: and 100 that were used all the time', [a for a in ages if a > 1], [])
    c.cmd('CLIENT', 'NO-TOUCH', 'ON')
    pipeline(c, [('GET', f'i:{j}') for j in range(10)])
    run.check(f'{label}: a NO-TOUCH read leaves it', [a for a in pipeline(
        c, [('OBJECT', 'IDLETIME', f'i:{j}') for j in range(10)]) if exact and a < 2], [])
    c.cmd('CLIENT', 'NO-TOUCH', 'OFF')
    pipeline(c, [('GET', f'i:{j}') for j in range(10)] + [('SET', f'i:{j}', 'w') for j in range(10, 20)])
    run.check(f'{label}: a read and a write end it', [a for a in pipeline(
        c, [('OBJECT', 'IDLETIME', f'i:{j}') for j in range(20)]) if a > 1], [])
    dump = c.cmd('DUMP', 'i:0')
    for said in (0, 5, 100, 1000, 5000, 8191, 8192, 100000, 10000000):  # Redis' clock begins anew after 2^24
        run.check(f'{label}: RESTORE IDLETIME {said}', c.cmd('RESTORE', f'r:{said}', 0, dump, 'IDLETIME', said), b'OK')
        run.check(f'{label}: OBJECT IDLETIME after RESTORE IDLETIME {said}', seconds(f'r:{said}'),
                  lambda a, said=said: said - 1 <= a <= said + 2 or not exact and said <= 256 and a <= said + 2)
    run.check(f'{label}: the key with the longest idle time is read', c.cmd('GET', 'r:10000000'), b'v')
    run.check(f'{label}: and is a used one', seconds('r:10000000'), lambda a: a <= 1)


def reload(run, label, c, how):
    if how == 'LOADAOF':
        assert c.cmd('CONFIG', 'SET', 'appendonly', 'yes') == b'OK'
        until = time.monotonic() + 10
        while info(c, 'aof_rewrite_in_progress') and time.monotonic() < until: time.sleep(.05)
    assert c.cmd('CONFIG', 'SET', 'maxmemory-policy', 'allkeys-lru') == b'OK'
    assert c.cmd('CONFIG', 'SET', 'maxmemory', 512 * MB) == b'OK'
    pipeline(c, [('SET', f'l:{j}', 'v') for j in range(300)])
    run.check(f'{label}: DEBUG {how}', c.cmd('DEBUG', how), b'OK')
    ages = pipeline(c, [('OBJECT', 'IDLETIME', f'l:{j}') for j in range(300)])
    run.check(f'{label}: idle times after it', [a for a in ages if a > 5], [])


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--case', choices=('lru', 'idle', 'reload'), required=True)
    p.add_argument('--legs', default='all', help='all, or one of: ' + ' '.join(n for n, _ in legs()))
    p.add_argument('--show', action='store_true', help='print what survives')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    failures, redis = 0, {}
    for binary, oracle in [(args.oracle, True), (args.binary, False)]:
        if oracle and args.case == 'reload': continue
        run = Run(args, binary, oracle)
        for label, extra in ([('redis', [])] if oracle else legs()):
            if not oracle and args.legs not in ('all', label): continue
            args.databases = 1 if 'db1' in label else 16
            # One shard as the audit had it, and as many as a server has. Not with local readers: they
            # report a use per millisecond and shard, so one shard of 60,000 keys needs a minute to hear
            # of all that is read (docs/design/memory-and-eviction.md). Two legs get all four loads, the others, which run
            # the same rule, two.
            both = label in ('uring-strict0-db16', 'readlocal-strict0-db16')
            shards = [['--shards', '1'], []] if label == 'uring-strict0-db16' and args.case == 'lru' else [[]]
            try:
                for one in shards:
                    name = label + ('-1shard' if one else '')
                    with Server(run, name, '1s', extra=[*extra, *DEBUG, *one]) as server, Resp(server.port) as c:
                        c.sock.settimeout(60)
                        if args.case == 'idle': idle(run, name, c, oracle, oracle or 'readlocal' not in label)
                        if args.case == 'reload': reload(run, name, c, 'RELOAD')
                        if args.case != 'lru': continue
                        for size, (limit, keys, value) in SETS.items():
                            for busy in (False, True):
                                if not (oracle or both) and busy != (size == 'small'): continue
                                warm, cold = survivors(c, server.port, limit, keys, value, busy, 1.2)
                                if args.show or oracle:
                                    print('%-32s %-5s %-5s of the keys that were read again %5.1f%% are left, of the '
                                          'others %5.1f%%' % (name, size, 'busy' if busy else 'quiet', warm, cold), flush=True)
                                if oracle:
                                    redis[size, busy] = warm, cold
                                    continue
                                # Redis keeps the best of its samples from one eviction to the next and
                                # so comes nearer to the oldest key. Exact ages without that give nine
                                # tenths of its distance here, chance alone none.
                                want = redis[size, busy][0] - redis[size, busy][1]
                                run.check(f'{name}: {size} data set, {"busy" if busy else "quiet"}: read again '
                                          f'{warm:.1f}%, others {cold:.1f}%, apart as in Redis ({want:.1f})',
                                          warm - cold >= .7 * want, True)
                if args.case == 'reload':
                    with Server(run, label + '-log', '1s', extra=[*extra, *DEBUG]) as server, Resp(server.port) as c:
                        c.sock.settimeout(60)
                        reload(run, label + '-log', c, 'LOADAOF')
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'use_steps {args.case}: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
