#!/usr/bin/env python3
"""STRICTFIX8 orientation micro-benchmark: SCAN and MEMORY USAGE cost on keys without pending versions,
negative-control image (e8d700379c) vs fixed image, in ABBA order on identical boots. Pipelined client
wall time (the server's work dominates it; INFO commandstats carries no timing without
--latency-tracking). One engine configuration per call.

  load: 200,000 string keys with SET (no version records remain)
  scan step: 10,000 SCAN 0 COUNT 1000, pipelined 50 deep (us per call)
  scan full: 3 full iterations at COUNT 100, sequential (ms per iteration)
  memory: 100,000 MEMORY USAGE calls on existing keys, pipelined 100 deep (us per call)
Servers: LC_ALL=C, CPU-pinned, stopped by their own PID.
"""
import argparse
import json
from pathlib import Path
import random
import statistics
import time
import _lib
from strictfix8_live import Server


def bench(binary, port, cores, out, strict, atomic, keys):
    srv = Server(binary, port, cores, out, strict, atomic)
    try:
        c = _lib.Conn('127.0.0.1', port)
        for start in range(0, keys, 1000):
            for i in range(start, min(keys, start + 1000)):
                c.send('SET', f'b:{i}', 'v' * 16)
            for i in range(start, min(keys, start + 1000)):
                c.read()
        c.must('CONFIG', 'RESETSTAT')
        # SCAN step cost: 10,000 pipelined SCAN 0 COUNT 1000 (each walks 1,000 homes of one shard).
        t0 = time.perf_counter()
        returned = 0
        for _ in range(200):
            for _ in range(50):
                c.send('SCAN', 0, 'COUNT', 1000)
            for _ in range(50):
                returned += len(c.read()[1])
        scan_step_wall = time.perf_counter() - t0
        # Full iterations (COUNT 100), sequential.
        t0 = time.perf_counter()
        scanned = 0
        for _ in range(3):
            cursor = b'0'
            while True:
                cursor, ks = c.must('SCAN', cursor, 'COUNT', 100)
                scanned += len(ks)
                if cursor == b'0':
                    break
        scan_full_wall = time.perf_counter() - t0
        rng = random.Random(7)
        t0 = time.perf_counter()
        for _ in range(1000):
            names = [f'b:{rng.randrange(keys)}' for _ in range(100)]
            for n in names:
                c.send('MEMORY', 'USAGE', n)
            for _ in names:
                assert isinstance(c.read(), int)
        mem_wall = time.perf_counter() - t0
        c.close()
        return dict(scan_step_us=round(1e6 * scan_step_wall / 10000, 3), scan_step_keys=returned,
                    scan_full_ms=round(1e3 * scan_full_wall / 3, 3), scan_full_keys=scanned // 3,
                    memory_us=round(1e6 * mem_wall / 100000, 3))
    finally:
        srv.stop()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--base', required=True, type=Path)
    p.add_argument('--fix', required=True, type=Path)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--cores', default='96-103')
    p.add_argument('--port', type=int, default=22660)
    p.add_argument('--strict', type=int, default=0)
    p.add_argument('--atomic', type=int, default=1)
    p.add_argument('--keys', type=int, default=200000)
    p.add_argument('--rounds', type=int, default=2, help='ABBA blocks')
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    runs = []
    order = []
    for r in range(a.rounds):
        order += ['base', 'fix', 'fix', 'base'] if r % 2 == 0 else ['fix', 'base', 'base', 'fix']
    for i, name in enumerate(order):
        binary = a.base if name == 'base' else a.fix
        row = bench(binary.resolve(), a.port, a.cores, a.output / f'{i}-{name}', a.strict, a.atomic, a.keys)
        row.update(image=name, index=i)
        runs.append(row)
        print(json.dumps(row), flush=True)
    summary = dict(strict=a.strict, atomic=a.atomic, keys=a.keys, order=order)
    for metric in ('scan_step_us', 'scan_full_ms', 'memory_us'):
        for name in ('base', 'fix'):
            vals = [r[metric] for r in runs if r['image'] == name and r[metric] is not None]
            summary[f'{metric}_{name}_median'] = statistics.median(vals) if vals else None
            summary[f'{metric}_{name}_all'] = vals
        b, f = summary[f'{metric}_base_median'], summary[f'{metric}_fix_median']
        summary[f'{metric}_fix_vs_base_pct'] = round(100.0 * (f - b) / b, 2) if b and f is not None else None
    (a.output / 'runs.json').write_text(json.dumps(runs, indent=2) + '\n')
    (a.output / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(json.dumps({k: v for k, v in summary.items() if 'median' in k or 'pct' in k}))


if __name__ == '__main__':
    main()
