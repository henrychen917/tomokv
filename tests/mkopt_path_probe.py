#!/usr/bin/env python3
"""MKOPT path probe (functional, NOT a throughput measurement): boot one strict server, run a short
memtier MGET:MSET load with 8 keys per command (uniform keys over 1M), read the INFO strict_mkread_*
counters, and report attempts per MGET, retries, fallbacks and the accepted lean routes (one shard /
remote mark check / owner validation). One run per cell on a shared box; memtier's own throughput
line is kept in the log for orientation only. Server: LC_ALL=C, PID-owned (strict_boot.launch)."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
import _lib  # noqa: E402
from strict_boot import launch  # noqa: E402

FIELDS = ('strict_mkread_attempts', 'strict_mkread_retries', 'strict_mkread_fallbacks',
          'strict_mkread_lean_single', 'strict_mkread_lean_remote', 'strict_mkread_lean_owner')


def counters(port):
    conn = _lib.Conn('127.0.0.1', port)
    table = _lib.info(conn)
    stats = _lib.info(conn, 'commandstats')
    conn.close()
    out = {k: int(table.get(k, 0)) for k in FIELDS}
    for name in ('mget', 'mset'):
        m = re.search(r'calls=(\d+)', stats.get(f'cmdstat_{name}', ''))
        out[f'calls_{name}'] = int(m.group(1)) if m else 0
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True); p.add_argument('--output', required=True)
    p.add_argument('--cores', default='0-15'); p.add_argument('--client-cores', default='128-143')
    p.add_argument('--port', type=int, default=22110); p.add_argument('--seconds', type=int, default=5)
    p.add_argument('--read-local', type=int, default=0)
    a = p.parse_args(); out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    args = ['--port', a.port, '--shards', 16, '--thread-mode', '1s', '--strict-order', 1, '--atomic', 1,
            '--read-local', a.read_local, '--reorder', 0, '--net-io', 'epoll', '--net-incoming-cpu', 0,
            '--key-lb', 0, '--client-lb', 0, '--save', '']
    keys8 = ' '.join(['__key__'] * 8)
    kv8 = ' '.join(['__key__ __data__'] * 8)
    rows = []
    with launch(Path(a.binary).resolve(), args, a.cores, out, a.port):
        for ratio, pipeline in ((1, 1), (9, 1), (1, 16), (9, 16)):
            before = counters(a.port)
            cmd = ['taskset', '-c', a.client_cores, 'memtier_benchmark', '-s', '127.0.0.1', '-p', str(a.port),
                   '--protocol=redis', '-t', '4', '-c', '16', f'--pipeline={pipeline}',
                   '--test-time', str(a.seconds), '--key-maximum=1000000', '-d', '16', '--hide-histogram',
                   '--command=MGET ' + keys8, f'--command-ratio={ratio}', '--command-key-pattern=R',
                   '--command=MSET ' + kv8, '--command-ratio=1', '--command-key-pattern=R']
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.seconds + 120)
            tag = f'mget{ratio}-mset1-p{pipeline}'
            (out / f'memtier-{tag}.log').write_text(r.stdout + r.stderr)
            after = counters(a.port)
            d = {k: after[k] - before[k] for k in after}
            mgets = max(d['calls_mget'], 1)
            accepted = d['strict_mkread_lean_single'] + d['strict_mkread_lean_remote'] + d['strict_mkread_lean_owner']
            totals = re.search(r'^Totals\s+([\d.]+)', r.stdout, re.M)
            row = dict(cell=tag, memtier_rc=r.returncode, mget_calls=d['calls_mget'], mset_calls=d['calls_mset'],
                       attempts_per_mget=round(d['strict_mkread_attempts'] / mgets, 4),
                       retries_per_mget=round(d['strict_mkread_retries'] / mgets, 5),
                       fallbacks_per_mget=round(d['strict_mkread_fallbacks'] / mgets, 5),
                       accepted_lean=accepted, route_single=d['strict_mkread_lean_single'],
                       route_remote=d['strict_mkread_lean_remote'], route_owner=d['strict_mkread_lean_owner'],
                       memtier_totals_ops_per_sec_orientation_only=float(totals.group(1)) if totals else None,
                       deltas=d)
            rows.append(row)
            print(json.dumps(row), flush=True)
    (out / 'result.json').write_text(json.dumps(rows, indent=1) + '\n')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
