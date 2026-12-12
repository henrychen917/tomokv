#!/usr/bin/env python3
"""bugs9 bug 2: SHUTDOWN NOSAVE during a busy Lua script must exit cleanly (exit code 0).

Before the fix the strict engine aborted (SIGABRT) after its shutdown report: the post-join
plain-hold hook (IoLoop::shutdown_clients_after_join) released the empty hold of a connection
whose owed reply it retired, and PlainReadHolds::release aborted on the kNone slot. The default
engine calls that hook only for a live hold and never aborted. Redis allows SHUTDOWN NOSAVE
during a busy script (the BUSY error names it), so success is the process exiting 0.

Each iteration boots its own server (LC_ALL=C, CPU-pinned, stopped by its PID), loads the
busyrecv spin function, starts a busy EVAL or FCALL (alternating) on one connection, waits for
a BUSY reply on a witness on the same IO thread, has a third connection on that IO receive BUSY
for a 16 KiB ECHO, then sends SHUTDOWN NOSAVE from it. Gates per iteration: the busy window
opened (BUSY observed), the process exits within --exit-s seconds, exit code 0, and exactly one
shutdown_report line. Run the driver pinned to client CPUs, e.g.
  taskset -c 4-5 python3 tests/bugs9_shutbusy.py --binary build/x/tomokv --cores 2-3 --port 22050 \\
    --output build/x/shutbusy --engines default strict
"""
import argparse
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import time

SPIN = "for _, k in ipairs(KEYS) do redis.call('GET', k) end; while true do end"
LIBRARY = ("#!lua name=busyrecv\nredis.register_function('busyrecv_spin', "
           "function(KEYS, ARGV) " + SPIN + " end)")


def frame(*parts):
    parts = [p if isinstance(p, bytes) else str(p).encode() for p in parts]
    return b'*%d\r\n' % len(parts) + b''.join(b'$%d\r\n' % len(p) + p + b'\r\n' for p in parts)


class Conn:
    def __init__(self, port, timeout=5):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=timeout)
        self.file = self.sock.makefile('rb')

    def read(self):
        line = self.file.readline()
        if not line:
            raise EOFError('server closed')
        kind, value = line[:1], line[1:-2]
        if kind == b'-':
            return ('ERR', value.decode(errors='replace'))
        if kind in (b'+', b':'):
            return value
        if kind == b'$':
            n = int(value)
            return None if n < 0 else self.file.read(n + 2)[:-2]
        if kind == b'*':
            return [self.read() for _ in range(int(value))]
        raise AssertionError('unknown RESP type %r' % kind)

    def call(self, *args):
        self.sock.sendall(frame(*args))
        return self.read()

    def close(self):
        try:
            self.file.close()
            self.sock.close()
        except OSError:
            pass


def busy(reply):
    return isinstance(reply, tuple) and reply[1].startswith('BUSY ')


def iteration(a, engine, kind, index):
    out = a.output / ('%s-%s-%02d' % (engine, kind, index))
    out.mkdir(parents=True, exist_ok=False)
    (out / 'data').mkdir()
    argv = ['taskset', '-c', a.cores, str(a.binary), '--bind', '127.0.0.1', '--port', str(a.port),
            '--dir', str(out / 'data'), '--save', '', '--appendonly', 'no', '--protected-mode', 'no',
            '--net-io', a.net_io, '--thread-mode', '1s', '--shards', '16', '--databases', '1',
            '--key-lb', '0', '--client-lb', '0', '--flip-auto', '0', '--enable-debug-command', 'yes',
            '--strict-order', '1' if engine == 'strict' else '0']
    (out / 'argv.json').write_text(json.dumps(argv) + '\n')
    log = (out / 'server.log').open('w')
    proc = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT, env={**os.environ, 'LC_ALL': 'C'})
    (out / 'server.pid').write_text(str(proc.pid) + '\n')
    result = dict(engine=engine, kind=kind, iteration=index, net_io=a.net_io)
    conns = []
    try:
        deadline = time.monotonic() + 30
        while True:
            if proc.poll() is not None:
                raise AssertionError('server exited during boot')
            try:
                c = Conn(a.port, 0.5)
                if c.call('PING') == b'PONG':
                    conns.append(c)
                    break
                c.close()
            except (OSError, EOFError):
                pass
            if time.monotonic() > deadline:
                raise AssertionError('boot timeout')
            time.sleep(0.05)
        admin = conns[0]
        if admin.call('CONFIG', 'SET', 'lua-time-limit', 10) != b'OK':
            raise AssertionError('CONFIG SET lua-time-limit')
        if admin.call('FUNCTION', 'LOAD', 'REPLACE', LIBRARY) != b'busyrecv':
            raise AssertionError('FUNCTION LOAD')
        script = Conn(a.port)
        conns.append(script)
        tid = script.call('DEBUG', 'IO-THREAD')

        def same_io():
            for _ in range(128):
                c = Conn(a.port)
                conns.append(c)
                if c.call('DEBUG', 'IO-THREAD') == tid:
                    return c
            raise AssertionError('could not place a connection on IO thread %r' % tid)
        killer, witness = same_io(), same_io()
        body = ('EVAL', SPIN, 0) if kind == 'eval' else ('FCALL', 'busyrecv_spin', 0)
        script.sock.sendall(frame(*body))
        deadline = time.monotonic() + 3
        while not busy(witness.call('PING')):
            if time.monotonic() > deadline:
                raise AssertionError('Lua busy window never opened')
            time.sleep(0.005)
        if not busy(killer.call('ECHO', b'x' * 16384)):
            raise AssertionError('killer did not receive BUSY')
        result['busy_observed'] = True
        killer.sock.sendall(frame('SHUTDOWN', 'NOSAVE'))
        started = time.monotonic()
        try:
            proc.wait(timeout=a.exit_s)
        except subprocess.TimeoutExpired:
            raise AssertionError('busy shutdown did not exit within %s s' % a.exit_s)
        result['exit_seconds'] = round(time.monotonic() - started, 3)
        result['exit_code'] = proc.returncode
        if proc.returncode != 0:
            raise AssertionError('busy shutdown exit code %s' % proc.returncode)
        log.flush()
        text = (out / 'server.log').read_text(errors='replace')
        reports = [line for line in text.splitlines() if line.startswith('shutdown_report ')]
        if len(reports) != 1:
            raise AssertionError('%d shutdown_report lines' % len(reports))
        stuck = [line for line in text.splitlines() if line.startswith('stuck:')]
        result['stuck'] = stuck[-1] if stuck else None
        result['status'] = 'PASS'
    except BaseException as error:
        result.update(status='FAIL', error=repr(error))
    finally:
        for c in conns:
            c.close()
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            result.setdefault('exit_code', proc.returncode)
            result['forced_stop'] = True
        log.close()
        result.setdefault('exit_code', proc.returncode)
    (out / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='2-3', help='server CPUs (two IO threads)')
    p.add_argument('--port', type=int, default=22050)
    p.add_argument('--iterations', type=int, default=10, help='per engine (EVAL and FCALL alternate)')
    p.add_argument('--engines', nargs='+', choices=('default', 'strict'), default=['default', 'strict'])
    p.add_argument('--net-io', choices=('uring', 'epoll'), default='uring')
    p.add_argument('--exit-s', type=float, default=10.0)
    a = p.parse_args()
    a.binary = a.binary.resolve()
    a.output = a.output.resolve()
    a.output.mkdir(parents=True, exist_ok=True)
    results = []
    for engine in a.engines:
        for i in range(a.iterations):
            r = iteration(a, engine, 'eval' if i % 2 == 0 else 'fcall', i)
            results.append(r)
            print('%-7s %-5s %02d %s exit=%s %s' % (engine, r['kind'], i, r['status'], r.get('exit_code'),
                                                 r.get('error', '')), flush=True)
    summary = {engine: {'pass': sum(1 for r in results if r['engine'] == engine and r['status'] == 'PASS'),
                        'runs': sum(1 for r in results if r['engine'] == engine),
                        'exit_codes': sorted({r.get('exit_code') for r in results if r['engine'] == engine},
                                             key=str)} for engine in a.engines}
    (a.output / 'summary.json').write_text(json.dumps({'binary': str(a.binary), 'net_io': a.net_io,
                                                       'engines': summary, 'runs': results}, indent=1) + '\n')
    print(json.dumps(summary), flush=True)
    sys.exit(0 if all(r['status'] == 'PASS' for r in results) else 1)


if __name__ == '__main__':
    main()
