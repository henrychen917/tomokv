#!/usr/bin/env python3
"""Old versions cannot use up the memory that is left (docs/design/versions.md, ExLoop::version_room).

While a read point is in use, every write over several keys leaves one version per key behind it,
and none of them can go. A slow command and a fast writer could fill any machine that way. So when
what the kernel has left has halved since versions were first kept, new writes over several keys
wait for the read. Nobody gets an error, and everything goes on when the read is through.

Each case runs twice on a fresh server: with plenty of memory, where the process has to grow by more
than 96 MB, or the test shows nothing, and as in a container that has 96 MB left, where it must not.
What counts is the memory of the process: a version of 16 bytes takes 800 with all that it pins.

And the question what is left has to stay rare, because a worker reads a few files for it."""
import argparse
import os
from pathlib import Path
import sys
import threading
import time
import traceback

from authfix import Run, Server
from versions_kept import frame, spread_keys, stat, wait

LEFT = 96 << 20
ROUNDS = 80


def rss(server):
    return int(Path(f'/proc/{server.process.pid}/statm').read_text().split()[1]) * os.sysconf('SC_PAGESIZE')


def commands(ctl):
    """A write that gives every key a group's version, and per case the frames of one round and their replies."""
    spread = spread_keys(ctl, 'room', 8)
    shard = ctl.cmd('DEBUG', 'SHARDS', spread[0])[0][0]
    same, i = [], 0
    while len(same) < 8:
        key = f'same:{i}'
        i += 1
        if ctl.cmd('DEBUG', 'SHARDS', key)[0][0] == shard:
            same.append(key)

    def mset(keys, value):
        return frame('MSET', *[x for k in keys for x in (k, value)])
    large, small = b'v' * (256 << 10), b'v' * 16
    return ['MSET', *[x for k in spread + same for x in (k, 'first')]], {
        'MSET of 256 KB values': (mset(spread, large), b'+OK\r\n'),
        # Over many keys: on a few, every write walks the versions of its key, and the writers get slow.
        'MSET of 16 B values': (b''.join(mset([f'small:{i}:{j}' for j in range(8)], small) for i in range(200)),
                                b'+OK\r\n' * 200),
        'MSET on one shard': (mset(same, large), b'+OK\r\n'),
        'EXEC': (frame('MULTI') + b''.join(frame('SET', k, large) for k in spread) + frame('EXEC'),
                 b'+OK\r\n' + b'+QUEUED\r\n' * 8 + b'*8\r\n' + b'+OK\r\n' * 8),
    }


def grow(run, label, server, name, left):
    """How much the process grows while the writes run behind a held read, how far they get, and the waits."""
    peak, errors, answered = 0, [], [0]
    with server.client() as ctl, server.client() as reader:
        reader.sock.settimeout(30)
        first, cases = commands(ctl)
        sent, replies = cases[name]
        held = spread_keys(ctl, 'held', 8)
        ctl.cmd('MSET', *[x for k in held for x in (k, 'old')])
        wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 10)
        # Before the first version, as in a container. After a park net the server asks again.
        ctl.cmd('DEBUG', 'VERSION-ROOM', left)
        before = rss(server)
        time.sleep(.1)
        # An EXEC and no MGET: with local reads or strict order an MGET holds no read point.
        ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 2500000)
        reader.sock.sendall(frame('MULTI') + b''.join(frame('GET', k) for k in held) + frame('EXEC'))
        time.sleep(.1)
        ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0)
        ctl.cmd(*first)

        def writer():
            try:
                with server.client() as c:
                    c.sock.settimeout(30)
                    for _ in range(ROUNDS):
                        c.sock.sendall(sent)
                        got = b''
                        while len(got) < len(replies):
                            data = c.sock.recv(65536)
                            if not data:
                                raise EOFError
                            got += data
                        if got != replies:
                            errors.append(got[:100])
                        answered[0] += 1
            except Exception as error:
                errors.append(repr(error))

        threads = [threading.Thread(target=writer) for _ in range(3)]
        started = time.monotonic()
        for t in threads:
            t.start()
        while time.monotonic() - started < 2.1:
            peak = max(peak, rss(server) - before)
            time.sleep(.005)
        early = answered[0]
        for _ in range(len(held) + 2):
            reader.read()
        for t in threads:
            t.join()
        waits, = stat(ctl, 'atomic_version_waits')
        run.check(f'{label}: every write is answered, none refused', (answered[0], errors[:2]), (ROUNDS * 3, []))
        run.check(f'{label}: and the versions go', wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 10), True)
    return peak >> 20, early == ROUNDS * 3, waits


def asks(run, label, server):
    """Four clients send one or sixteen writes of two keys at a time: a worker keeps none, one, a few
    and none again within microseconds. One question for a hundred writes, and those of the cron's beat."""
    writes, begin = [], time.monotonic()

    def write(k):
        count = 1 if k % 2 else 16
        frames = b''.join(frame('MSET', *[x for j in range(2) for x in (f'ask:{k}:{i}:{j}', 'v')]) for i in range(count))
        with server.client() as c:
            for _ in range(2000):
                c.sock.sendall(frames)
                for _ in range(count):
                    c.read()
        writes.append(2000 * count)
    with server.client() as ctl:
        before = ctl.cmd('DEBUG', 'VERSION-ROOM', 'ASKED')
        threads = [threading.Thread(target=write, args=(k,)) for k in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        asked = ctl.cmd('DEBUG', 'VERSION-ROOM', 'ASKED') - before
        workers = len(ctl.cmd('INFO', 'everything').decode().split('idle_thread_')) - 1
    seconds = time.monotonic() - begin
    run.check(f'{label}: short writes hardly ever ask what memory is left', (asked, sum(writes)),
              lambda v: v[1] == 68000 and v[0] <= v[1] // 100 + 20 * seconds * workers)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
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
            for n, name in enumerate(('MSET of 256 KB values', 'MSET of 16 B values', 'MSET on one shard', 'EXEC')):
                with Server(run, f'{label}-{n}-plenty', '1s', extra=extra) as server:
                    if not n:
                        with server.client() as ctl:
                            available = next(int(row.split()[1]) * 1024 for row in open('/proc/meminfo') if row.startswith('MemAvailable:'))
                            run.check(f'{label}: the server knows what is left', ctl.cmd('DEBUG', 'VERSION-ROOM'),
                                      lambda v: 0 < v <= available * 1.1)
                        asks(run, label, server)
                    much, _, waits = grow(run, f'{label} {name}, plenty left', server, name, -1)
                    run.check(f'{label} {name}, plenty left: the process grows by more than 96 MB, and nobody waits',
                              (much, waits), lambda v: v[0] > LEFT >> 20 and not v[1])
                with Server(run, f'{label}-{n}-little', '1s', extra=extra) as server:
                    little, done, waits = grow(run, f'{label} {name}, 96 MB left', server, name, LEFT)
                    run.check(f'{label} {name}, 96 MB left: the process grows by less (MB), because writes wait',
                              (little, done, waits), lambda v: v[0] < LEFT >> 20 and not v[1] and v[2] > 0)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed', False, True)
    failures = run.finish()
    print(f'version_room: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
