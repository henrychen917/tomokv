#!/usr/bin/env python3
"""Memory that was freed goes back to the system also when nobody asks the server for anything (audit
STORE.19, T22). The allocator keeps freed pages for ten seconds and then gives them back, but it looked at the
clock only while its thread allocated or freed: what the workers had freed last, by a mass expiry, stayed
resident until the next commands. Each worker frees into an arena of its own.

The time is a second here (MALLOC_CONF), and the server says itself what its arenas hold (MEMORY MALLOC-STATS).

The same for clients: what their replies and transactions had grown goes back when they fall silent, and all of it
when they leave."""
import argparse
import os
from pathlib import Path
import re
import sys
import time
import traceback

from authfix import Resp, Run, Server
from memory_budget import info, legs, pipeline

DECAY = 1.0
KEYS, SIZE = 60000, 500


def free_and_resident(c):
    """KiB in each arena that are free and have not been given back."""
    out = {}
    for part in re.split(r'\narenas\[', c.cmd('MEMORY', 'MALLOC-STATS').decode())[1:]:
        dirty = re.search(r'\n\s*dirty:\s+\S+\s+(\d+)', part)
        muzzy = re.search(r'\n\s*muzzy:\s+\S+\s+(\d+)', part)
        if dirty: out[part.split(']')[0]] = os.sysconf('SC_PAGESIZE') // 1024 * (int(dirty[1]) + (int(muzzy[1]) if muzzy else 0))
    assert out, 'MEMORY MALLOC-STATS did not report any arenas'
    return out


def deleted(run, label, server, c):
    """Witness the resident burst, all the deletions and the fall, without INFO or a command in between."""
    def rss():
        status = Path(f'/proc/{server.process.pid}/status').read_text()
        return int(re.search(r'VmRSS:\s+(\d+)', status)[1]) * 1024
    empty = rss()
    value = b'v' * SIZE
    for at in range(0, KEYS, 2000):
        keys = range(at, at + 2000)
        assert pipeline(c, [('SET', f'd{j}', value) for j in keys]) == [b'OK'] * len(keys)
    peak = rss()
    run.check(f'{label}: resident payload before DEL', peak - empty, lambda n: n >= KEYS * SIZE // 2)
    assert pipeline(c, [('DEL', f'd{j}') for j in range(KEYS)]) == [1] * KEYS
    time.sleep(1.3 + 2 * DECAY)
    after = rss()
    print(f'{label}: DEL RSS bytes {empty} -> {peak} -> {after}', flush=True)
    run.check(f'{label}: most of the resident burst went back', peak - after, lambda n: n > (peak - empty) // 2)
    run.check(f'{label}: arenas after DEL', {a: n for a, n in free_and_resident(c).items() if n >= 512}, {})
    run.check(f'{label}: no keys left after DEL', c.cmd('DBSIZE'), 0)


def clients(run, label, server, c):
    kept = lambda: [info(c, 'retained_reply_bytes'), info(c, 'retained_exec_bytes')]
    value = b'x' * 1500
    assert c.cmd('SET', 'value', value) == b'OK'
    # The sample is on a wall-clock second. If a slow setup missed the interval
    # before the first clients went idle, start over on new sockets and keys.
    # Once armed, test that very population. Never repeat a failed release.
    attempts = []
    for trial in range(3):
        many = [Resp(server.port) for _ in range(300)]
        tx = [('MULTI',), *(('INCR', f'n{trial}:{i}') for i in range(32)), ('EXEC',)]
        for n, one in enumerate(many, 1):
            assert pipeline(one, [('GET', 'value')] * 64) == [value] * 64
            assert pipeline(one, tx) == [b'OK'] + [b'QUEUED'] * 32 + [[n] * 32]
        time.sleep(1.1)
        reply, execute = kept()
        attempts.append((reply, execute))
        if reply > len(many) * 64 * len(value) and execute > 0: break
        for one in many: one.__exit__()
        time.sleep(1.1)
        assert kept() == [0, 0], 'retained bytes from the previous population'
    else:
        raise AssertionError(f'{label}: reply and EXEC retention never armed: {attempts}')
    print(f'{label}: retained reply and EXEC bytes before silence {attempts}', flush=True)
    time.sleep(5 + 2 * DECAY)
    run.check(f'{label}: nothing when they have been silent for some seconds', kept(), [0, 0])
    arenas = lambda: {a: f'{kib} KiB' for a, kib in free_and_resident(c).items() if kib >= 512}
    run.check(f'{label}: nor do the arenas', arenas(), {})
    run.check(f'{label}: they are served as before', [one.cmd('GET', 'value') for one in many], [value] * len(many))
    for one in many:
        assert pipeline(one, [('GET', 'value')] * 64) == [value] * 64
        one.__exit__()
    time.sleep(1.3 + 2 * DECAY)
    run.check(f'{label}: arenas that hold half a MiB or more after they have left', arenas(), {})


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default='all', help='all, or one of: ' + ' '.join(n for n, _ in legs()))
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    os.environ['MALLOC_CONF'] = f'dirty_decay_ms:{int(DECAY * 1000)},muzzy_decay_ms:0'
    run = Run(args, args.binary, False)
    for label, extra in legs():
        if args.legs not in ('all', label): continue
        args.databases = 1 if 'db1' in label else 16
        try:
            with Server(run, label, '1s', extra=extra) as server, Resp(server.port) as c:
                c.sock.settimeout(60)
                value = b'v' * SIZE
                for at in range(0, KEYS, 2000):
                    pipeline(c, [('SET', f'k{j}', value) for j in range(at, at + 2000)])
                pipeline(c, [('PEXPIRE', f'k{j}', 300) for j in range(KEYS)], 2000)
                # The keys go, and then what a decay time takes, twice. Without a word: any command would
                # have the allocators look at the clock.
                time.sleep(1.3 + 2 * DECAY)
                left = free_and_resident(c)
                run.check(f'{label}: arenas that hold half a MiB or more of free memory after {2 * DECAY:.0f} idle seconds',
                          {a: f'{kib} KiB' for a, kib in left.items() if kib >= 512}, {})
                run.check(f'{label}: every key had expired', info(c, 'expired_keys'), KEYS)
                deleted(run, label, server, c)
                clients(run, label, server, c)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed', False, True)
    failures = run.finish()
    print(f'idle_memory: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
