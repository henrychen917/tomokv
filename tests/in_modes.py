#!/usr/bin/env python3
"""Run a test that takes HOST PORT against a server of its own in several modes, one after the other.

in_modes.py --binary B --port P --cores C --output DIR [--modes "default;--net-io epoll;..."] [--busy] SCRIPT [ARGS...]
--busy keeps every CPU of the server busy with something else, so that its workers are stopped at any moment."""
import argparse
import os
import subprocess
import sys
from pathlib import Path

from _lib import wait_ready

MODES = 'default;--net-io epoll;--strict-order 1;--databases 1;--read-local 1;--reorder 1'
p = argparse.ArgumentParser()
p.add_argument('--binary', required=True)
p.add_argument('--port', type=int, required=True)
p.add_argument('--cores', required=True)
p.add_argument('--output', type=Path, required=True)
p.add_argument('--modes', default=MODES)
p.add_argument('--busy', action='store_true')
p.add_argument('test', nargs=argparse.REMAINDER)
a = p.parse_args()
os.environ['LC_ALL'] = 'C'
cpus = [c for part in a.cores.split(',') for c in range(int(part.split('-')[0]), int(part.split('-')[-1]) + 1)]
loops = [subprocess.Popen(['taskset', '-c', str(c), sys.executable, '-c', 'while True: pass']) for c in cpus] if a.busy else []
failed = []
try:
    for n, mode in enumerate(a.modes.split(';')):
        data = a.output / f'{n}'
        data.mkdir(parents=True, exist_ok=True)
        options = [] if mode == 'default' else mode.split()
        with open(data / 'server.log', 'w') as log:
            server = subprocess.Popen(['taskset', '-c', a.cores, a.binary, '--port', str(a.port), '--bind', '127.0.0.1', '--dir', str(data),
                                       '--save', '', '--enable-debug-command', 'yes', *options], stdout=log, stderr=subprocess.STDOUT)
        try:
            # Of this server: the socket of the one before can outlive it for a moment (io_uring).
            wait_ready('127.0.0.1', a.port, timeout=60, process=server, pid=server.pid)
            run = subprocess.run([sys.executable, '-B', a.test[0], '127.0.0.1', str(a.port), *a.test[1:]], text=True,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            ended = server.poll()
            ok = run.returncode == 0 and ended is None
            print(f"{'ok  ' if ok else 'FAIL'} [{mode}]" + (f' the server ended with {ended}' if ended is not None else ''))
            print('     ' + run.stdout.strip().replace('\n', '\n     '), flush=True)
            if not ok:
                failed.append(mode)
        finally:
            server.kill()
            server.wait()
finally:
    for loop in loops:
        loop.kill()
print(f'{len(failed)} modes failed', failed or '')
sys.exit(bool(failed))
