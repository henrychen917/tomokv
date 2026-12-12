#!/usr/bin/env python3
"""strict3fix live regression campaign: the retained L2a and L2b live suites.

Per build: L2b multikey reads at read-local/reorder 0/0 and 1/1, the versioned
MP/LB ALLOW witnesses at 0/0 and 1/1, the L2a main witnesses, the L2a
read-local rows, and the L2a plumbing matrix. Every server boot is made by the
existing runners (LC_ALL=C, caller cores and port, PID-owned stop). This
driver and its clients run on the caller's SMT client cores.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SUPP = str(ROOT / 'tests/rlhash_tsan.supp')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', type=Path, required=True); p.add_argument('--flavor', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', required=True, help='server cores (inside 0-111)')
    p.add_argument('--client-cores', required=True, help='SMT client cores (inside 128-239)')
    p.add_argument('--port', type=int, required=True, help='first of 7 ports (inside --port-range)')
    p.add_argument('--port-range', default='40000-40999', help="the caller's reserved port block")
    a = p.parse_args(); out = a.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    low, high = map(int, a.port_range.split('-'))
    assert low <= a.port and a.port + 7 <= high + 1, ('ports outside the reserved block', a.port, a.port_range)
    binary = a.binary.resolve(); sha = hashlib.sha256(binary.read_bytes()).hexdigest()
    base = {'LC_ALL': 'C', 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1',
            'UBSAN_OPTIONS': 'halt_on_error=1', 'TSAN_OPTIONS': 'halt_on_error=1'}
    qualified = dict(base, TSAN_OPTIONS='halt_on_error=1:suppressions=' + SUPP)
    runs = [
        ('multikey-00', 'strict3mget_live.py', [], base),
        ('multikey-11', 'strict3mget_live.py', ['--read-local', '1', '--reorder', '1'], base),
        ('versioned-allow-00', 'strict3mget_live.py', ['--versioned-allow-only'],
         qualified if a.flavor == 'tsan' else base),
        ('versioned-allow-11', 'strict3mget_live.py', ['--versioned-allow-only', '--read-local', '1',
                                                       '--reorder', '1'],
         qualified if a.flavor == 'tsan' else base),
        ('l2a-main', 'strict3gate_live.py', [], base),
        ('l2a-local', 'strict3gate_live.py', ['--local-only'], qualified if a.flavor == 'tsan' else base),
        ('plumbing', 'strictplumb_live.py', [], base),
    ]
    rows = []
    for offset, (name, script, extra, env) in enumerate(runs):
        dest = out / (a.flavor + '-' + name)
        argv = ['taskset', '-c', a.client_cores, sys.executable, str(ROOT / 'tests' / script),
                '--binary', str(binary), '--output', str(dest), '--cores', a.cores,
                '--port', str(a.port + offset), *extra]
        log = out / (a.flavor + '-' + name + '.log')
        with log.open('w') as f:
            try:
                rc = subprocess.run(argv, cwd=ROOT, env={**os.environ, **env}, stdout=f,
                                    stderr=subprocess.STDOUT, timeout=3600).returncode
            except subprocess.TimeoutExpired:
                rc = 124
        result = dest / 'result.json'
        checks = None
        if result.exists():
            data = json.loads(result.read_text())
            rowset = data if isinstance(data, list) else data.get('rows', data.get('checks', []))
            if isinstance(rowset, list): checks = len(rowset)
        rows.append(dict(name=name, flavor=a.flavor, status='PASS' if rc == 0 else 'FAIL',
                         returncode=rc, checks=checks, argv=argv, env=env, log=str(log),
                         binary=str(binary), binary_sha256=sha))
        print(json.dumps(rows[-1]), flush=True)
        (out / (a.flavor + '-campaign.json')).write_text(json.dumps(rows, indent=2) + '\n')
    return int(any(row['status'] != 'PASS' for row in rows))


if __name__ == '__main__':
    raise SystemExit(main())
