#!/usr/bin/env python3
"""Shutdown write into an exited worker's TLS through its EXEC retry lane (found by lane onewave11).

Every worker publishes the address of its thread-local multi_retry_signal.pending in its retry lane
once (multi_bind_retry_lane) and never withdraws it. In the single-database image
(--databases 1) DatabaseMap::join_workers joins the workers in index order without first waiting
for all of them to stop, so a worker that is still busy when SIGTERM arrives can finish a task
after worker 0 has exited and been joined; if that task enqueues onto lane 0 (multi_enqueue_node:
an EXEC publication or retry, a script retry handoff), it stores one byte into worker 0's dead TLS.
That faults once glibc has unmapped the joined stack (its stack cache keeps at most 40 MB: with
8 MB stacks from the sixth joined worker on).

Each cycle boots WORKERS fused workers, keeps EXECs that carry a PUBLISH (MULTI INCR a INCR b
PUBLISH EXEC; key a on the last worker) running from connections on IO thread 0, queues two long
SORTs on the last worker from IO thread 0 and sends SIGTERM 30 ms later while the load continues.
Exit status 1 when any cycle's server dies by a signal other than SIGTERM (the defect), 0 if none.

usage: shutdown_retry_lane.py BINARY --cpus 0-7 --port PORT [--cycles 20] [--stack-kb 8192]
"""
import argparse
import os
import random
import resource
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _lib  # noqa: E402
from _lib import Conn, encode  # noqa: E402


def listening(port):
    with socket.socket() as s:
        return s.connect_ex(('127.0.0.1', port)) == 0


def place(port, tid, want, limit=600):
    placed, spare = [], []
    for _ in range(limit):
        c = Conn('127.0.0.1', port, timeout=10)
        (placed if c.cmd('DEBUG', 'IO-THREAD') == tid and len(placed) < want else spare).append(c)
        if len(placed) == want:
            break
    for c in spare:
        c.close()
    if len(placed) < want:
        raise AssertionError('could not place %d connections on IO thread %d' % (want, tid))
    return placed


def load(sock, a_keys, b_keys, stop, seed):
    rnd = random.Random(seed)
    sock.settimeout(0.2)
    while not stop.is_set():
        out = b''
        for _ in range(6):
            a, b = rnd.choice(a_keys), rnd.choice(b_keys)
            out += (encode('MULTI') + encode('INCR', a) + encode('INCR', b) +
                    encode('PUBLISH', 'onewave11-shutdown', a) + encode('EXEC'))
        try:
            sock.sendall(out)
            try:
                for _ in range(4):
                    if not sock.recv(1 << 16):
                        return
            except socket.timeout:
                pass
        except OSError:
            return


def cycle(args, index, root):
    if listening(args.port):
        raise SystemExit('port %d already has a listener' % args.port)
    data = Path(tempfile.mkdtemp(prefix='cycle%d-' % index, dir=root))
    argv = ['taskset', '-c', args.cpus, args.binary, '--port', str(args.port), '--bind', '127.0.0.1',
            '--dir', str(data), '--save', '', '--appendonly', 'no', '--databases', '1',
            '--thread-mode', '1s', '--atomic', str(args.atomic), '--key-lb', '0', '--client-lb', '0',
            '--enable-debug-command', 'yes']
    stack = args.stack_kb * 1024

    def limits():
        resource.setrlimit(resource.RLIMIT_STACK, (stack, stack))
        os.setsid()
    log_path = data / 'server.log'
    with log_path.open('w') as log:
        proc = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT,
                                env=dict(os.environ, LC_ALL='C'), preexec_fn=limits)
    conns, stop, threads = [], threading.Event(), []
    try:
        ctl = _lib.wait_ready('127.0.0.1', args.port, timeout=60, process=proc)
        pid = int(_lib.info(ctl, 'server')['process_id'])
        assert pid == proc.pid, (pid, proc.pid)
        names = ['srl%d:%d' % (index, i) for i in range(2000)]
        rows = []
        for first in range(0, len(names), 256):
            rows.extend(_lib.shards_of(ctl, names[first:first + 256]))
        owner = {k: o for k, (s, o) in zip(names, rows)}
        owners = sorted(set(owner.values()))
        last = owners[-1]
        mine = [k for k in names if owner[k] == last]
        busy_key, a_keys = mine[0], mine[1:9]
        b_keys = [k for k in names if owner[k] not in (last, owners[0])][:16]
        rnd = random.Random(index)
        for _ in range(0, args.big, 4000):
            ctl.cmd('RPUSH', busy_key, *[rnd.randrange(10 ** 9) for _ in range(4000)])
        conns = place(args.port, owners[0], args.conns + 1)
        busy = conns.pop()
        threads = [threading.Thread(target=load, args=(c.sock, a_keys, b_keys, stop, index * 100 + j),
                                    daemon=True) for j, c in enumerate(conns)]
        for t in threads:
            t.start()
        time.sleep(args.seconds)
        busy.sock.sendall(encode('SORT', busy_key, 'LIMIT', '0', '1') * 2)
        time.sleep(0.03)
        os.kill(pid, signal.SIGTERM)  # the load keeps arriving through the shutdown
        try:
            rc = proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            proc.kill()
            rc = proc.wait()
            return index, 'shutdown did not finish in 60 s', False, log_path
    finally:
        stop.set()
        for t in threads:
            t.join(timeout=5)
        for c in conns:
            try:
                c.close()
            except Exception:  # noqa: BLE001
                pass
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    crashed = rc < 0 and rc != -signal.SIGTERM
    how = ('killed by %s' % signal.Signals(-rc).name) if rc < 0 else 'exit %d' % rc
    return index, how, crashed, log_path


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument('binary')
    ap.add_argument('--cpus', required=True, help='CPU list for the server; its size = workers')
    ap.add_argument('--port', type=int, required=True)
    ap.add_argument('--cycles', type=int, default=20)
    ap.add_argument('--stack-kb', type=int, default=8192)
    ap.add_argument('--atomic', type=int, default=1)
    ap.add_argument('--conns', type=int, default=8)
    ap.add_argument('--seconds', type=float, default=2.0)
    ap.add_argument('--big', type=int, default=2000000)
    ap.add_argument('--keep', action='store_true', help='keep the per-cycle data/log directories')
    args = ap.parse_args()
    root = Path(tempfile.mkdtemp(prefix='shutdown-retry-lane-'))
    crashes = 0
    for index in range(args.cycles):
        index, how, crashed, log_path = cycle(args, index, root)
        crashes += crashed
        print('cycle %d: %s%s' % (index, how, '  <- defect' if crashed else ''), flush=True)
    print('SHUTDOWN-RETRY-LANE %s: %d of %d shutdowns crashed (stack %d KB, cpus %s)' % (
        'FAIL' if crashes else 'PASS', crashes, args.cycles, args.stack_kb, args.cpus), flush=True)
    if args.keep or crashes:
        print('logs: %s' % root, flush=True)
    else:
        shutil.rmtree(root, ignore_errors=True)
    return 1 if crashes else 0


if __name__ == '__main__':
    sys.exit(main())
