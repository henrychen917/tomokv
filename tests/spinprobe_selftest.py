#!/usr/bin/env python3
"""Serverless self-test of tests/spinprobe.py --idle-only (rel123tix).

A small in-process RESP responder (not a TomoKV server) answers DEBUG IO-THREAD and DEBUG
LBSIGNALS with scripted owner counters, one scripted delta per quiet window, on 127.0.0.1 in the
unit-test port range 31100-31199. Each scenario runs the probe as a subprocess and checks its exit
status and attempt count:

  noisy-then-quiet  the sampler IO is 69 iterations over its 1 s window (the 1.2.1 gate shape),
                    then 25: the retry rule passes it; the single-attempt probe failed it
  persistent        70 on every window: fails after three attempts
  gross             5,000 (a real spin) on the first window: fails at once, without a retry
  clean             21: passes on the first attempt

  python3 tests/spinprobe_selftest.py [--probe PATH] [--port N] [--expect-pre]

--expect-pre checks the single-attempt behaviour (noisy-then-quiet fails) for a pre-change probe.
"""
import argparse
import os
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# Sampler thread 0 (io) and a quiet executor thread 1 (ex); per-window iteration deltas of tid 0.
SCENARIOS = {
    'noisy-then-quiet': [69, 25, 25],
    'persistent': [70, 70, 70],
    'gross': [5000, 21, 21],
    'clean': [21, 21, 21],
}


class Responder:
    def __init__(self, port, windows):
        self.windows = windows
        self.calls = 0
        self.iterations = {0: 1000, 1: 5000}
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind(('127.0.0.1', port))
        self.listener.listen(4)
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def lbsignals(self):
        window, after = divmod(self.calls, 2)
        self.calls += 1
        if after and window < len(self.windows):
            self.iterations[0] += self.windows[window]
            self.iterations[1] += 21
        rows = ['lbver 1 stamp_ns %d' % time.monotonic_ns()]
        for tid, role in ((0, 'io'), (1, 'ex')):
            # thread tid role x clients iterations f6..f12 wakes_sent wakes_recv spins
            fields = ['thread', str(tid), role, '0', '1', str(self.iterations[tid])]
            fields += ['0'] * 7 + ['0', '0', '0']
            rows.append(' '.join(fields))
        body = '\n'.join(rows).encode()
        return b'$%d\r\n%s\r\n' % (len(body), body)

    def serve(self):
        while True:
            try:
                conn, _ = self.listener.accept()
            except OSError:
                return
            with conn, conn.makefile('rb') as stream:
                while True:
                    header = stream.readline()
                    if not header:
                        break
                    count = int(header[1:])
                    args = []
                    for _ in range(count):
                        length = int(stream.readline()[1:])
                        args.append(stream.read(length + 2)[:-2].upper())
                    if args == [b'DEBUG', b'IO-THREAD']:
                        conn.sendall(b':0\r\n')
                    elif args == [b'DEBUG', b'LBSIGNALS']:
                        conn.sendall(self.lbsignals())
                    else:
                        conn.sendall(b'-ERR unexpected\r\n')

    def close(self):
        self.listener.close()


def run(probe, port, name):
    responder = Responder(port, SCENARIOS[name])
    try:
        proc = subprocess.run([sys.executable, '-I', str(probe), str(port), str(os.getpid()),
                               '--idle-only'], capture_output=True, text=True, timeout=60)
    finally:
        responder.close()
    lines = [line for line in proc.stdout.splitlines() if 'LBSIGNALS delta' in line]
    return proc.returncode, len(lines), proc.stdout + proc.stderr


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--probe', default=str(ROOT / 'tests/spinprobe.py'))
    p.add_argument('--port', type=int, default=31150)
    p.add_argument('--expect-pre', action='store_true')
    a = p.parse_args()
    assert 31100 <= a.port <= 31190, 'unit-test ports are 31100-31199'
    expected = {  # scenario: (exit status, attempts)
        'noisy-then-quiet': (1, 1) if a.expect_pre else (0, 2),
        'persistent': (1, 1) if a.expect_pre else (1, 3),
        'gross': (1, 1),
        'clean': (0, 1),
    }
    failed = 0
    for index, name in enumerate(SCENARIOS):
        rc, attempts, output = run(a.probe, a.port + index, name)
        ok = (rc, attempts) == expected[name]
        failed += not ok
        print('%s %s: exit %d after %d attempt(s), expected exit %d after %d'
              % ('PASS' if ok else 'FAIL', name, rc, attempts, *expected[name]))
        if not ok:
            print(output)
    print('%s spinprobe --idle-only self-test (%s probe): %d/%d scenarios'
          % ('PASS' if not failed else 'FAIL', 'pre' if a.expect_pre else 'retry',
             len(SCENARIOS) - failed, len(SCENARIOS)))
    return 1 if failed else 0


if __name__ == '__main__':
    raise SystemExit(main())
