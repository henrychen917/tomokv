#!/usr/bin/env python3
"""strict13aof item 2 orientation: CLIENT TRACKING invalidations per read under a multi-key write
load, default engine (--strict-order 0, --atomic 1), this image against a reference image.

Each run boots one image, then for --seconds: W writer connections pipeline MSET of 2-4 random keys
of a KEYS-key space (atomic groups across shards, so shards hold version records), and R tracking
connections (HELLO 3, CLIENT TRACKING ON) loop GET of a random key, counting every invalidation
push that arrives. Reported per run: reads, invalidations, invalidations per read, writes. The rule
applied to the default engine (a read on a shard holding version records certifies no world)
can only add invalidations (for keys whose write the read already saw), never remove one; the
difference between images under the same load is the orientation figure. Runs alternate images
(ABBA). Servers: LC_ALL=C, CPU-pinned, stopped by their own PID.
"""
import argparse
import json
import os
from pathlib import Path
import random
import signal
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _lib  # noqa: E402

ENC = _lib.encode


def run(a, binary, tag, out):
    root = out / tag
    root.mkdir(parents=True, exist_ok=False)
    args = ['--bind', '127.0.0.1', '--port', a.port, '--shards', 16, '--thread-mode', '1s',
            '--strict-order', 0, '--atomic', 1, '--protected-mode', 'no', '--save', '',
            '--appendonly', 'no', '--net-io', a.net]
    argv = ['taskset', '-c', a.cores, str(binary), *map(str, args)]
    _lib.wait_port_bindable(a.port, timeout=30)
    log = (root / 'server.log').open('w')
    proc = subprocess.Popen(argv, cwd=root, env={**os.environ, 'LC_ALL': 'C'}, stdout=log,
                            stderr=subprocess.STDOUT)
    stop = threading.Event()
    stats = dict(reads=0, invalidations=0, writes=0)
    lock = threading.Lock()
    errors = []

    def writer(seed):
        rng = random.Random(seed)
        try:
            c = _lib.Conn('127.0.0.1', a.port)
            while not stop.is_set():
                frames = []
                for _ in range(a.depth):
                    ks = rng.sample(range(a.keys), rng.randint(2, 4))
                    args = ['MSET']
                    for k in ks:
                        args += [f'tx:{k}', rng.randint(0, 1 << 30)]
                    frames.append(ENC(*args))
                c.raw(b''.join(frames))
                for _ in frames:
                    assert c.read() == b'OK'
                with lock:
                    stats['writes'] += len(frames)
        except Exception as error:  # noqa: BLE001
            if not stop.is_set():
                errors.append(repr(error))

    def tracker(seed):
        rng = random.Random(seed)
        try:
            c = _lib.Conn('127.0.0.1', a.port)
            c.must('HELLO', 3)
            c.must('CLIENT', 'TRACKING', 'ON')
            reads = inval = 0
            while not stop.is_set():
                c.send('GET', f'tx:{rng.randrange(a.keys)}')
                while True:
                    r = c.read()
                    if isinstance(r, list) and r and r[0] == b'invalidate':
                        inval += len(r[1]) if isinstance(r[1], list) else 1
                        continue
                    break
                reads += 1
            with lock:
                stats['reads'] += reads
                stats['invalidations'] += inval
        except Exception as error:  # noqa: BLE001
            if not stop.is_set():
                errors.append(repr(error))

    try:
        _lib.wait_ready('127.0.0.1', a.port, process=proc, log_path=root / 'server.log',
                        timeout=60).close()
        threads = [threading.Thread(target=writer, args=(i,)) for i in range(a.writers)]
        threads += [threading.Thread(target=tracker, args=(100 + i,)) for i in range(a.trackers)]
        for t in threads:
            t.start()
        time.sleep(a.seconds)
        stop.set()
        for t in threads:
            t.join(timeout=30)
    finally:
        stop.set()
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
        try:
            rc = proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            proc.kill()
            rc = proc.wait()
        log.close()
    row = dict(tag=tag, binary=str(binary), returncode=rc, errors=errors, **stats)
    row['invalidations_per_read'] = stats['invalidations'] / max(1, stats['reads'])
    (root / 'row.json').write_text(json.dumps(row, indent=2))
    return row


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--new', required=True, type=Path)
    p.add_argument('--base', required=True, type=Path)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--cores', default='64-71')
    p.add_argument('--port', type=int, default=22560)
    p.add_argument('--net', default='uring')
    p.add_argument('--seconds', type=float, default=8)
    p.add_argument('--writers', type=int, default=8)
    p.add_argument('--trackers', type=int, default=8)
    p.add_argument('--keys', type=int, default=4096)
    p.add_argument('--depth', type=int, default=16)
    p.add_argument('--rounds', type=int, default=2)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    rows = []
    for rnd in range(a.rounds):  # ABBA
        order = [('new', a.new), ('base', a.base)] if rnd % 2 == 0 else [('base', a.base),
                                                                          ('new', a.new)]
        for name, binary in order:
            row = run(a, binary.resolve(), f'{name}-{rnd}', a.output)
            row['image'] = name
            rows.append(row)
            print(json.dumps({k: row[k] for k in ('tag', 'reads', 'invalidations',
                                                  'invalidations_per_read', 'writes',
                                                  'errors')}), flush=True)
    agg = {}
    for name in ('new', 'base'):
        rs = [r for r in rows if r['image'] == name]
        reads = sum(r['reads'] for r in rs)
        inval = sum(r['invalidations'] for r in rs)
        agg[name] = dict(reads=reads, invalidations=inval, writes=sum(r['writes'] for r in rs),
                         invalidations_per_read=inval / max(1, reads))
    agg['extra_invalidations_per_read'] = (agg['new']['invalidations_per_read'] -
                                           agg['base']['invalidations_per_read'])
    (a.output / 'summary.json').write_text(json.dumps(dict(summary=agg, rows=rows), indent=2))
    print(json.dumps(agg))
    return 0 if all(not r['errors'] and r['returncode'] == 0 for r in rows) else 1


if __name__ == '__main__':
    sys.exit(main())
