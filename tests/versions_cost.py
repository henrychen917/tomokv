#!/usr/bin/env python3
"""A command at the present costs the same however many old versions wait (docs/design/versions.md, FlatStore::atomic_from).

While a slow read holds its read point, each write over several keys leaves a version of each key. Commands
on such a key used to pass all of them: with 4,000 versions a GET took 80 us instead of 4. Each command
runs behind a held read on 8 keys that have 1 version or 4,000, and the user instructions of the workers
are compared, never times: the least of three readings. The worker that holds the read back is not counted.
Half as much again is allowed. Walking over the versions costs far more, down to 3 times for an EXEC."""
import argparse
from pathlib import Path
import signal
import subprocess
import sys
import time
import traceback

from authfix import Run, Server
from versions_kept import frame, spread_keys, stat, wait

COMMANDS = {
    'GET': (lambda keys, i: frame('GET', keys[i % 8]), 12800),
    'SET': (lambda keys, i: frame('SET', keys[i % 8], 'v' * 16), 12800),
    'MGET of 8 keys': (lambda keys, i: frame('MGET', *keys), 1280),
    'MSET of 8 keys': (lambda keys, i: frame('MSET', *[x for k in keys for x in (k, 'v' * 16)]), 1280),
    'DEL of 8 keys': (lambda keys, i: frame('DEL', *keys), 640),
    'EXEC of 2 writes': (lambda keys, i: frame('MULTI') + frame('INCR', 'n:' + keys[i % 8]) + frame('INCR', 'n:' + keys[(i + 1) % 8]) + frame('EXEC'), 640),
}


def instructions(server, work):
    """User instructions per thread while `work` runs, without the thread that did most."""
    perf = subprocess.Popen(['perf', 'stat', '-x,', '-e', 'instructions:u', '--per-thread', '-p', str(server.process.pid)],
                            stderr=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True)
    time.sleep(.2)
    work()
    perf.send_signal(signal.SIGINT)
    text = perf.communicate(timeout=20)[1]
    counts = sorted(int(row.split(',')[1]) for row in text.splitlines() if 'instructions' in row and row.split(',')[1].isdigit())
    assert len(counts) > 1, ('perf counts nothing', text[:400])
    return sum(counts[:-1])


def cost(server, name, versions, enough):
    make, count = COMMANDS[name]
    with server.client() as ctl, server.client() as reader, server.client() as writer:
        clients = [server.client() for _ in range(8)]
        for client in [reader, writer] + clients:
            client.sock.settimeout(30)
        keys = spread_keys(ctl, 'hot', 8)
        # The held read has two parts. One of them waits, so one worker is busy with it, and only that one.
        # It waits for ten seconds, the most there is, or until the server stops.
        held = spread_keys(ctl, 'held', 2)
        ctl.cmd('MSET', *[x for k in keys + held + ['n:' + k for k in keys] for x in (k, 1)])
        assert wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 10)
        assert ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 10000000) == b'OK'
        reader.sock.sendall(frame('MULTI') + b''.join(frame('GET', k) for k in held) + frame('EXEC'))
        time.sleep(.1)
        ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0)
        fill = frame('MSET', *[x for k in keys + ['n:' + k for k in keys] for x in (k, 1)])
        for start in range(0, versions, 100):
            some = min(100, versions - start)
            writer.sock.sendall(fill * some)
            for _ in range(some):
                writer.read()
        replies = 4 if name.startswith('EXEC') else 1
        # Eight pipelines, so that the work of the loops around the commands is shared by many.
        batches = [b''.join(make(keys, n + i) for i in range(16)) for n in range(len(clients))]
        rounds = count // (16 * len(clients))

        def work():
            for _ in range(rounds):
                for client, batch in zip(clients, batches):
                    client.sock.sendall(batch)
                for client in clients:
                    for _ in range(16 * replies):
                        client.read()
        clients[0].cmd('GET', keys[0])
        # The workers also count what their loops do between two pipelines: up to as much again, by chance. The
        # least of several is what the commands need, and a cost of the versions is in every one of them.
        spent = instructions(server, work)
        for take in range(1, 16):
            if take >= 5 and spent / (rounds * 16 * len(clients)) <= enough:
                break
            spent = min(spent, instructions(server, work))
        waiting, = stat(ctl, 'atomic_pending_entries')
        assert waiting >= versions, ('the held read ended before the commands were through', waiting)
        for client in clients:
            client.__exit__()
    return spent / (rounds * 16 * len(clients))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default='uring-0,uring-1', help='engine-strict, comma separated')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    args.databases = 16
    for leg in args.legs.split(','):
        engine, strict = leg.split('-')
        label = f'{engine}-strict{strict}'
        extra = ['--net-io', engine, '--strict-order', strict, '--enable-debug-command', 'yes']
        for name in COMMANDS:
            spent = []
            try:
                for versions in (1, 4000):
                    with Server(run, f'{label}-{name.split()[0]}-{versions}', '1s', extra=extra) as server:
                        spent.append(cost(server, name, versions, spent[0] * 1.5 if spent else float('inf')))
                run.check(f'{label}: {name}: {spent[0]:.0f} instructions with 1 version of a key, {spent[1]:.0f} with 4,000',
                          spent[1] < spent[0] * 1.5, True)
            except Exception:
                traceback.print_exc()
                run.check(f'{label}: {name}: measured', False, True)
    failures = run.finish()
    print(f'versions_cost: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
