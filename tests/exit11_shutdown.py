#!/usr/bin/env python3
"""Shutdown must not release a worker's thread-local storage while another worker can store into it.

Every worker publishes the address of its thread_local retry signal in its EXEC retry lane
(multi_bind_retry_lane) and keeps it published. Any worker that completes a unit of a connection
of that IO thread stores through it (multi_enqueue_node: an EXEC's PUBLISH phase or a retry). On
1.1 (a8d5b95df6) the single-database image (--databases 1) joined its workers in index order
without first waiting for all of them to stop, so a worker still running a long command at the
stop finished EXECs alone after the others had been joined; once glibc unmapped a joined stack
(its cache keeps 40 MiB: from the sixth joined 8 MiB stack on) the store killed the server by
SIGSEGV (lane exit11; first seen by lane onewave11, tests/shutdown_retry_lane.py).

Each cycle boots BINARY on CPUS (one worker per CPU in 1s), keeps EXECs that carry a PUBLISH
(MULTI INCR a INCR b PUBLISH EXEC; key a on the last owner) running from connections on one IO
thread, queues two long SORTs on the last owner from that IO thread and stops the server 30 ms
later (SIGTERM, or SHUTDOWN with --stop shutdown) while the load keeps arriving.

A cycle passes when the server exits with status 0. Its window opened when EXEC replies were
arriving before the stop, the SORT had not answered at the stop (its owner was busy) and the
process outlived the stop by at least 0.2 s (that owner kept running after the stop). The test
passes only if every cycle passed and every window opened. Exit 0 pass, 1 fail.

usage: exit11_shutdown.py BINARY --cpus LIST --port PORT [--mode 1s|2s] [--databases N]
       [--cycles 4] [--stop term|shutdown] [--ratio R] [--stack-kb 8192] [--prefix 'setarch ...']
"""
import argparse
import os
import random
import resource
import shlex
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

MIN_EXEC_REPLIES = 50
MIN_STOP_SECONDS = 0.2


def listening(port):
    with socket.socket() as s:
        return s.connect_ex(('127.0.0.1', port)) == 0


def place(port, tid, want, limit=800):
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


class Loader:
    """Open-loop MULTI INCR INCR PUBLISH EXEC writer with a parsing reader on one connection."""

    def __init__(self, conn, a_keys, b_keys, seed, stop):
        self.conn, self.a_keys, self.b_keys, self.stop = conn, a_keys, b_keys, stop
        self.rnd = random.Random(seed)
        self.exec_replies = 0
        self.window = threading.Semaphore(2000)
        self.writer_thread = threading.Thread(target=self.writer, daemon=True)
        self.reader_thread = threading.Thread(target=self.reader, daemon=True)

    def start(self):
        self.conn.sock.settimeout(None)
        self.writer_thread.start()
        self.reader_thread.start()

    def writer(self):
        while not self.stop.is_set():
            out = b''
            for _ in range(6):
                if not self.window.acquire(timeout=0.2):
                    break
                a, b = self.rnd.choice(self.a_keys), self.rnd.choice(self.b_keys)
                out += (encode('MULTI') + encode('INCR', a) + encode('INCR', b) +
                        encode('PUBLISH', 'exit11-shutdown', a) + encode('EXEC'))
            if not out:
                continue
            try:
                self.conn.sock.sendall(out)
            except OSError:
                return

    def reader(self):
        try:
            while True:
                for _ in range(4):          # +OK and three +QUEUED
                    self.conn.read()
                reply = self.conn.read()    # EXEC: [a, b, receivers]
                self.window.release()
                if isinstance(reply, list) and len(reply) == 3:
                    self.exec_replies += 1
        except Exception:  # noqa: BLE001  EOF or reset once the server stops
            return


def boot(args, data):
    argv = [args.binary, '--port', str(args.port), '--bind', '127.0.0.1', '--dir', str(data),
            '--save', '', '--appendonly', 'no', '--databases', str(args.databases),
            '--thread-mode', args.mode, '--atomic', str(args.atomic), '--key-lb', '0',
            '--client-lb', '0', '--flip-auto', '0', '--enable-debug-command', 'yes']
    if args.mode == '2s' and args.ratio:
        argv += ['--ratio', args.ratio]
    argv = ['taskset', '-c', args.cpus] + shlex.split(args.prefix) + argv
    stack = args.stack_kb * 1024

    def limits():
        resource.setrlimit(resource.RLIMIT_STACK, (stack, stack))
        os.setsid()
    log_path = data / 'server.log'
    with log_path.open('w') as log:
        proc = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT,
                                env=dict(os.environ, LC_ALL='C'), preexec_fn=limits)
    return proc, log_path


def cycle(args, index, root):
    if listening(args.port):
        raise SystemExit('port %d already has a listener' % args.port)
    data = Path(tempfile.mkdtemp(prefix='cycle%d-' % index, dir=root))
    proc, log_path = boot(args, data)
    stop, loaders, conns = threading.Event(), [], []
    witness = {'exec_replies': 0, 'sort_pending_at_stop': False, 'stop_seconds': 0.0}
    try:
        ctl = _lib.wait_ready('127.0.0.1', args.port, timeout=120, process=proc)
        pid = int(_lib.info(ctl, 'server')['process_id'])
        if pid != proc.pid:
            raise AssertionError('INFO process_id %d is not the booted pid %d' % (pid, proc.pid))
        topo = _lib.topology(ctl)
        names = ['ex11:%d:%d' % (index, i) for i in range(3000)]
        rows = []
        for first in range(0, len(names), 256):
            rows.extend(_lib.shards_of(ctl, names[first:first + 256]))
        owner = {k: o for k, (s, o) in zip(names, rows)}
        owners = sorted(set(owner.values()))
        last = owners[-1]
        if args.mode == '1s':
            io_tid = owners[0]
        else:
            io_tid = min(t for t, r in topo.roles.items() if r == 'io')
        mine = [k for k in names if owner[k] == last]
        busy_key, a_keys = mine[0], mine[1:9]
        b_keys = [k for k in names if owner[k] not in (last, owners[0])][:16] or \
            [k for k in names if owner[k] != last][:16]
        rnd = random.Random(index)
        for _ in range(0, args.big, 4000):
            ctl.cmd('RPUSH', busy_key, *[rnd.randrange(10 ** 9) for _ in range(4000)])
        conns = place(args.port, io_tid, args.conns + 1)
        busy = conns.pop()
        for j, c in enumerate(conns):
            loaders.append(Loader(c, a_keys, b_keys, index * 100 + j, stop))
        for ld in loaders:
            ld.start()
        time.sleep(args.seconds)
        busy.sock.sendall(encode('SORT', busy_key, 'LIMIT', '0', '1') * 2)
        time.sleep(0.03)
        witness['exec_replies'] = sum(ld.exec_replies for ld in loaders)
        busy.sock.setblocking(False)
        try:
            witness['sort_pending_at_stop'] = not busy.sock.recv(1, socket.MSG_PEEK)
        except BlockingIOError:
            witness['sort_pending_at_stop'] = True
        stopped = time.monotonic()
        if args.stop == 'term':
            os.kill(pid, signal.SIGTERM)      # the load keeps arriving through the shutdown
        else:
            shut = Conn('127.0.0.1', args.port, timeout=60)
            conns.append(shut)
            shut.send('SHUTDOWN')
        try:
            rc = proc.wait(timeout=args.wait)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            return False, False, 'shutdown did not finish in %d s' % args.wait, data, witness
        witness['stop_seconds'] = round(time.monotonic() - stopped, 3)
    finally:
        stop.set()
        for ld in loaders:
            ld.writer_thread.join(timeout=5)
            ld.reader_thread.join(timeout=5)
        for c in conns:
            try:
                c.close()
            except Exception:  # noqa: BLE001
                pass
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    clean = rc == 0
    how = ('killed by %s' % signal.Signals(-rc).name) if rc < 0 else 'exit %d' % rc
    window = (witness['exec_replies'] >= MIN_EXEC_REPLIES and witness['sort_pending_at_stop'] and
              witness['stop_seconds'] >= MIN_STOP_SECONDS)
    return clean, window, how, data, witness


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument('binary')
    ap.add_argument('--cpus', required=True, help='CPU list for the server')
    ap.add_argument('--port', type=int, required=True)
    ap.add_argument('--mode', choices=['1s', '2s'], default='1s')
    ap.add_argument('--databases', type=int, default=1)
    ap.add_argument('--cycles', type=int, default=4)
    ap.add_argument('--stop', choices=['term', 'shutdown'], default='term')
    ap.add_argument('--ratio', default='', help='split ratio passed in 2s mode')
    ap.add_argument('--atomic', type=int, default=1)
    ap.add_argument('--conns', type=int, default=8)
    ap.add_argument('--seconds', type=float, default=1.5)
    ap.add_argument('--big', type=int, default=2000000)
    ap.add_argument('--stack-kb', type=int, default=8192)
    ap.add_argument('--prefix', default='', help='wrapper before the binary, e.g. setarch x86_64 -R')
    ap.add_argument('--wait', type=int, default=120)
    ap.add_argument('--keep', action='store_true')
    args = ap.parse_args()
    root = Path(tempfile.mkdtemp(prefix='exit11-shutdown-'))
    failures, windows = 0, 0
    for index in range(args.cycles):
        clean, window, how, data, witness = cycle(args, index, root)
        failures += not clean
        windows += window
        print('cycle %d: %s window=%s exec_replies=%d sort_pending_at_stop=%s stop_s=%.3f%s' % (
            index, how, 'opened' if window else 'NOT OPENED', witness['exec_replies'],
            witness['sort_pending_at_stop'], witness['stop_seconds'],
            '' if clean else '  <- defect'), flush=True)
        if clean and window and not args.keep:
            shutil.rmtree(data, ignore_errors=True)
    passed = not failures and windows == args.cycles
    print('EXIT11-SHUTDOWN %s: %d of %d shutdowns failed, %d of %d windows opened '
          '(mode %s, databases %d, stop %s, stack %d KB, cpus %s)' % (
              'PASS' if passed else 'FAIL', failures, args.cycles, windows, args.cycles,
              args.mode, args.databases, args.stop, args.stack_kb, args.cpus), flush=True)
    if passed and not args.keep:
        shutil.rmtree(root, ignore_errors=True)
    else:
        print('logs: %s' % root, flush=True)
    return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
