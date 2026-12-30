#!/usr/bin/env python3
"""A record larger than a frame does not hold its worker (PERSIST.6).

A value above 64 KiB is logged as a run of frames that no other frame may interrupt in the file.
The owner used to hand them to the writer one at a time and waited in a loop, at a full core,
until the writer had taken each: a 1 MB SET took as long as the writer was away, and so did a PING
or a GET of any other connection of that worker.

Now the record is serialized at once and goes to the writer as one unit. The owner never waits.

  wait    the writer worker is busy for --pause seconds. On another worker: a large SET, then a
          PING on a second connection and a GET of a small key. None waits for the writer (under
          appendfsync no nothing waits for the log; under always only the SET's own reply does),
          and the worker burns no core.
  mixed   large and small values on several shards of one worker while the writer comes and
          goes, a second large value on the writer's own worker, then SIGKILL under always and a
          restart: every acknowledged value is whole."""
import argparse
import hashlib
from pathlib import Path
import signal
import sys
import threading
import time
import traceback

import _lib
from persist13_lib import LEGS, Busy, Run, Server


def blob(seed, size):
    block = hashlib.sha256(str(seed).encode()).hexdigest().encode()
    return (block * (size // len(block) + 1))[:size]


def timed(conn, *command):
    begin = time.monotonic()
    reply = conn.cmd(*command)
    return time.monotonic() - begin, reply


def wait_arm(run, label, extra, policy, pause, size):
    args = ['--appendonly', 'yes', '--appendfsync', policy, '--key-lb', '0', '--client-lb', '0',
            '--busy-reply-threshold', '600000'] + extra
    with Server(run, label, args) as server:
        table = server.owners()
        writer = max(table)
        worker = min(table)
        keys = [k for shard in table[worker].values() for k in shard]
        a, b, d = server.on(worker, timeout=pause * 20 + 60, count=3)
        assert d.cmd('SET', keys[1], 'small') == b'OK'
        busy = Busy(server, next(iter(table[writer].values()))[0], pause).start()
        result = {}
        setter = threading.Thread(
            target=lambda: result.update(set=timed(a, 'SET', keys[0], blob(1, size))), daemon=True)
        begin = time.monotonic()
        setter.start()
        time.sleep(.2)
        before = server.cpu_ticks()
        ping = timed(b, 'PING')
        # A read shows data. Where the rules make such a reply wait for the log, it is no probe
        # of the worker.
        gated = policy == 'always' or 'strict' in label
        get = (0.0, b'small') if gated else timed(d, 'GET', keys[1])
        time.sleep(.5)
        after = server.cpu_ticks()
        window = .5 + ping[0] + get[0]
        spinning = sorted(t for t in after if after[t] - before.get(t, 0) > 50 * window)
        probed_busy = busy.running()
        setter.join(timeout=pause * 20 + 60)
        held = busy.join()
        took = result.get('set', (None, None))
        print('%s: writer t%d busy %.2f s; SET %d KB %.3f s, PING %.3f s, GET %.3f s, threads above '
              'half a core %d' % (label, writer, held or -1, size >> 10, took[0] or -1, ping[0],
                                  get[0], len(spinning)), flush=True)
        run.check(label + ': the writer was busy through the probes', probed_busy and held > 1, True)
        run.check(label + ': PING on the worker of the large SET is answered at once',
                  (ping[1], ping[0] < .2), (b'PONG', True))
        if not gated:
            run.check(label + ': GET of another key on that worker is answered at once',
                      (get[1], get[0] < .2), (b'small', True))
            run.check(label + ': the large SET does not wait for the writer', (took[1], took[0] < .5),
                      (b'OK', True))
        else:
            run.check(label + ': the large SET is acknowledged', took[1], b'OK')
        run.check(label + ': at most the busy writer uses more than half a core', len(spinning),
                  lambda n: n <= 1)
        run.check(label + ': the value reads back whole',
                  hashlib.sha256(d.cmd('GET', keys[0]) or b'').hexdigest(),
                  hashlib.sha256(blob(1, size)).hexdigest())
        for c in (a, b, d):
            c.close()
        run.check(label + ': clean stop', server.stop(), 0)
        run.check(label + ': the log did not close',
                  [line for line in server.text().splitlines() if 'AOF error' in line], [])


def mixed_arm(run, label, extra, size):
    args = ['--appendonly', 'yes', '--appendfsync', 'always', '--key-lb', '0', '--client-lb', '0',
            '--busy-reply-threshold', '600000'] + extra
    acked, flying = {}, {}

    def writer_thread(conn, keys, salt, rounds, big_every):
        try:
            for i in range(rounds):
                key = keys[i % len(keys)]
                value = blob((salt, i), size if i % big_every == 0 else 40 + i % 500)
                digest = hashlib.sha256(value).hexdigest()
                flying[key] = digest
                if conn.cmd('SET', key, value) == b'OK':
                    acked[key] = digest
        except (OSError, EOFError, TimeoutError):
            pass  # the kill

    factory = lambda: Server(run, label, args)
    with factory() as server:
        table = server.owners()
        writer = max(table)
        threads = []
        for owner in sorted(table):
            shards = sorted(table[owner])
            # Two connections per worker on different shards of it: their runs of frames share
            # the worker's one channel to the writer.
            for slot in (0, 1):
                keys = table[owner][shards[slot % len(shards)]][slot::2][:8]
                conn = server.on(owner, timeout=120)
                threads.append(threading.Thread(target=writer_thread, daemon=True,
                                                args=(conn, keys, (owner, slot), 400, 3 + slot)))
        for t in threads:
            t.start()
        # The writer leaves twice while the others log.
        for _ in range(2):
            time.sleep(.3)
            Busy(server, next(iter(table[writer].values()))[0], .6).start().join()
        time.sleep(.3)
        server.stop(signal.SIGKILL)
        for t in threads:
            t.join(timeout=30)
    with factory() as again:
        c = again.conn()
        # The kill can come between the sync of a write and its reply. Then the newer value is there.
        newer, wrong = 0, []
        for key, digest in acked.items():
            found = hashlib.sha256(c.cmd('GET', key) or b'').hexdigest()
            newer += found != digest and found == flying[key]
            if found not in (digest, flying[key]): wrong.append(key)
        c.close()
        print('%s: %d keys acknowledged before the kill; after the restart %d have the next value, whose reply '
              'was cut off, %d another one' % (label, len(acked), newer, len(wrong)), flush=True)
        run.check(label + ': at most one write per connection was on its way', newer, lambda n: n <= len(threads))
        run.check(label + ': something was acknowledged', len(acked), lambda n: n > 8)
        run.check(label + ': every acknowledged value is whole after SIGKILL and restart', wrong[:5], [])
        run.check(label + ': clean stop after recovery', again.stop(), 0)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--pause', type=float, default=2.0)
    p.add_argument('--size', type=int, default=1 << 20)
    p.add_argument('--legs', default=','.join(LEGS))
    p.add_argument('--arms', default='wait,mixed')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    for leg in args.legs.split(','):
        for name in args.arms.split(','):
            try:
                if name == 'wait':
                    for policy in ('no', 'always'):
                        wait_arm(run, '%s-wait-%s' % (leg, policy), LEGS[leg], policy, args.pause, args.size)
                else:
                    mixed_arm(run, '%s-mixed' % leg, LEGS[leg], 5 * (64 << 10) + 1000)
            except Exception:
                traceback.print_exc()
                run.check('%s-%s: completed' % (leg, name), False, True)
    return bool(run.finish('persist13_large'))


if __name__ == '__main__':
    sys.exit(main())
