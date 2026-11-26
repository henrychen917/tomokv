#!/usr/bin/env python3
"""stall11 S2 candidate (AUD-E E-02): a busy owner cannot hold SHUTDOWN forever.

Split mode, save points armed (--save 3600 1), default shutdown-timeout 0. Client A runs a script
that writes and never ends, so its owner never acknowledges a snapshot. Legs:
  plain   client C (another IO thread) sends SHUTDOWN.
  bgsave  client B starts BGSAVE first (it blocks B's IO thread while the owner is busy), then C
          (a third IO thread) sends SHUTDOWN, which must cancel that snapshot.
Pass: C's SHUTDOWN answers an error within 15 s (the wait made no progress for 10 s) and the
server keeps running; then SHUTDOWN NOSAVE from a fourth connection ends the process within 5 s.
Place every connection before starting the script: DEBUG is refused during a busy script.
With hang11's global BUSY candidate, BGSAVE and SHUTDOWN may answer BUSY immediately instead.
1.1 before the candidate: C never answers (the wait has no bound), SHUTDOWN NOSAVE answers
"Errors trying to SHUTDOWN" (shutdown is already in progress) and only SIGKILL ends the process.
v1.0: C failed after its fixed 10 s bound. Redis 7.4.10 answers SHUTDOWN with BUSY at once.
"""
import argparse
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import time

from _lib import Conn, RespError, wait_ready


def call(c, *args):
    c.send(*args)
    return c.read()


def conn_off(port, avoid, timeout=40):
    # Hold misses open until a hit: balanced accept (1.1.1 default) places each new connection on a least-loaded IO, which an immediately closed miss leaves unchanged.
    misses = []
    try:
        for _ in range(128):
            c = Conn('127.0.0.1', port, timeout=2)
            try:
                tid = call(c, 'DEBUG', 'IO-THREAD')
            except TimeoutError:  # landed on an IO thread that BGSAVE is blocking
                misses.append((c, True))
                continue
            assert isinstance(tid, int), ('DEBUG IO-THREAD placement failed', tid)
            if tid not in avoid:
                c.sock.settimeout(timeout)
                return c, tid
            misses.append((c, False))
    finally:
        for c, reset in misses:
            c.close(reset=reset)
    raise AssertionError('no connection off IO threads %r' % (avoid,))


def leg(args, name):
    data = args.output / ('data-' + name)
    shutil.rmtree(data, ignore_errors=True)
    data.mkdir(parents=True)
    with socket.socket() as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind(('127.0.0.1', args.port))
    cmd = ['taskset', '-c', args.cores, str(args.binary), '--port', str(args.port), '--bind', '127.0.0.1',
           '--dir', str(data), '--save', '3600 1', '--appendonly', 'no', '--enable-debug-command', 'yes',
           '--thread-mode', '2s', '--ratio', args.ratio, '--busy-reply-threshold', '1000']
    log = open(args.output / ('server-' + name + '.log'), 'w')
    server = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, env=dict(os.environ, LC_ALL='C'))
    try:
        wait_ready('127.0.0.1', args.port, timeout=30, process=server)
        c0 = Conn('127.0.0.1', args.port, timeout=10)
        assert call(c0, 'SET', 'k', 'v') == b'OK'
        a, tid_a = conn_off(args.port, set())
        avoid = {tid_a}
        if name == 'bgsave':
            b, tid_b = conn_off(args.port, avoid)
            avoid.add(tid_b)
        c, tid_c = conn_off(args.port, avoid)
        avoid.add(tid_c)
        d, _ = conn_off(args.port, avoid)
        a.send('EVAL', "redis.call('SET',KEYS[1],'x') while true do end", 1, 'k')
        time.sleep(1.5)
        if name == 'bgsave':
            b.send('BGSAVE')
            time.sleep(0.5)
        c.sock.settimeout(15)
        start = time.time()
        c.send('SHUTDOWN')
        try:
            reply = c.read()
        except TimeoutError:
            reply = None
        waited = time.time() - start
        print('%s: SHUTDOWN -> %r after %.2f s; server %s' % (
            name, reply, waited, 'running' if server.poll() is None else 'exited'), flush=True)
        assert isinstance(reply, RespError) and server.poll() is None, \
            '%s: SHUTDOWN did not answer within 15 s while an owner is busy (%r)' % (name, reply)
        d.sock.settimeout(5)
        d.send('SHUTDOWN', 'NOSAVE')
        try:
            nosave = d.read()
        except (EOFError, ConnectionError, OSError):
            nosave = 'connection closed'
        deadline = time.time() + 5
        while server.poll() is None and time.time() < deadline:
            time.sleep(0.05)
        print('%s: SHUTDOWN NOSAVE -> %r; process %s' % (
            name, nosave, 'exited rc=%s' % server.returncode if server.poll() is not None else 'ALIVE'), flush=True)
        assert server.poll() is not None, '%s: SHUTDOWN NOSAVE did not end the process' % name
    finally:
        if server.poll() is None:
            server.kill()
        server.wait(30)
        log.close()


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--ratio', default='6:2')
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    os.environ['LC_ALL'] = 'C'
    args.output.mkdir(parents=True, exist_ok=True)
    failed = []
    for name in ('plain', 'bgsave'):
        try:
            leg(args, name)
            print('PASS stall11 S2 %s' % name, flush=True)
        except BaseException as error:
            failed.append(name)
            print('FAIL stall11 S2 %s: %r' % (name, error), flush=True)
        time.sleep(0.5)
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
