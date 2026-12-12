#!/usr/bin/env python3
"""Busy Lua must keep receiving after a multishot terminal (TomoKV 1.1.3 regression).

Owns one loopback server at a time; requires an explicit binary, CPU set, port and
output directory under build/. Run the caller on the desired client CPUs. Example:
  taskset -c 124-127 python3 tests/busyrecv.py --binary build/busyrecv/tomokv \
    --cores 120 --mode 1s --port 23010 --output build/busyrecv/live-1s
For 2s use at least three cores and --ratio 2:2 (four cores). Both executor-run
and IO-front EVAL/FCALL are checked; front cases place the killer on the script's
IO thread and declare keys on distinct executors. A BUSY reply, receive counters
and the busy-pass counter are mandatory witnesses, never reasons to skip a case.
No gate rows are registered here. Rates are not performance measurements.
"""

import argparse
import contextlib
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import time


ROOT = Path(__file__).resolve().parents[1]
SPIN = "for _, k in ipairs(KEYS) do redis.call('GET', k) end; while true do end"
LIBRARY = ("#!lua name=busyrecv\nredis.register_function('busyrecv_spin', "
           "function(KEYS, ARGV) " + SPIN + " end)")


def require(ok, message):
    if not ok:
        raise AssertionError(message)


def frame(*parts):
    parts = [p if isinstance(p, bytes) else str(p).encode() for p in parts]
    return b'*%d\r\n' % len(parts) + b''.join(
        b'$%d\r\n' % len(p) + p + b'\r\n' for p in parts)


class RespError(Exception):
    pass


class Conn:
    def __init__(self, port, timeout=5):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=timeout)
        self.file = self.sock.makefile('rb')

    def read(self):
        line = self.file.readline()
        if not line:
            raise EOFError('server closed')
        require(line.endswith(b'\r\n'), f'invalid RESP line: {line!r}')
        kind, value = line[:1], line[1:-2]
        if kind == b'-':
            raise RespError(value.decode())
        if kind == b'+':
            return value
        if kind == b':':
            return int(value)
        if kind == b'$':
            size = int(value)
            if size < 0:
                return None
            data = self.file.read(size)
            require(len(data) == size and self.file.read(2) == b'\r\n', 'truncated bulk')
            return data
        if kind == b'*':
            return [self.read() for _ in range(int(value))]
        raise AssertionError(f'unknown RESP type: {kind!r}')

    def send(self, *args):
        self.sock.sendall(frame(*args))

    def call(self, *args):
        self.send(*args)
        return self.read()

    def close(self):
        self.file.close()
        self.sock.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()


def info(port):
    with Conn(port) as c:
        text = c.call('INFO', 'ALL').decode()
    return dict(line.split(':', 1) for line in text.splitlines()
                if line and not line.startswith('#') and ':' in line)


def count(snapshot, suffix):
    return int(snapshot['net_io_recv_' + suffix])


def free_port(port):
    with socket.socket() as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind(('127.0.0.1', port))


class Server:
    def __init__(self, args, label):
        self.args = args
        self.directory = args.output / label
        self.directory.mkdir(parents=True, exist_ok=False)
        data_dir = args.data_dir / label if args.data_dir else self.directory
        data_dir.mkdir(parents=True, exist_ok=True)
        free_port(args.port)
        argv = ['taskset', '-c', args.cores, str(args.binary), '--bind', '127.0.0.1',
                '--port', str(args.port), '--dir', str(data_dir), '--save', '',
                '--appendonly', 'no', '--protected-mode', 'no', '--net-io', 'uring',
                '--thread-mode', args.mode, '--shards', '16', '--databases', str(args.databases),
                '--key-lb', '0', '--client-lb', '0', '--flip-auto', '0',
                '--enable-debug-command', 'yes']
        argv += ['--uring-recv-ring', str(args.uring_recv_ring), '--pass-requests', str(args.pass_requests)]
        if args.mode == '2s':
            argv += ['--ratio', args.ratio]
        argv += args.extra  # recvstall: engine flags such as --strict-order 1
        (self.directory / 'argv.json').write_text(json.dumps(argv) + '\n')
        self.log = (self.directory / 'server.log').open('w')
        self.process = subprocess.Popen(argv, stdout=self.log, stderr=subprocess.STDOUT,
                                        env={**os.environ, 'LC_ALL': 'C'})
        (self.directory / 'server.pid').write_text(str(self.process.pid) + '\n')

    def ready(self):
        deadline = time.monotonic() + 30
        while True:
            require(self.process.poll() is None, 'server exited during boot')
            try:
                with Conn(self.args.port, 0.5) as c:
                    require(c.call('PING') == b'PONG', 'boot PING')
                break
            except (OSError, EOFError):
                require(time.monotonic() < deadline, 'server did not boot')
                time.sleep(0.05)
        snapshot = info(self.args.port)
        require(snapshot['net_io'] == 'uring', 'unexpected engine fallback')
        require(count(snapshot, 'multishot_threads') > 0, 'multishot receive is unavailable')
        with Conn(self.args.port) as c:
            require(c.call('CONFIG', 'SET', 'lua-time-limit', 10) == b'OK', 'set Lua limit')
            require(c.call('FUNCTION', 'LOAD', 'REPLACE', LIBRARY) == b'busyrecv', 'load function')

    def stop(self):
        forced = False
        if self.process.poll() is None:
            try:
                with Conn(self.args.port, 2) as c:
                    c.call('SHUTDOWN', 'NOSAVE')
            except (OSError, EOFError):
                pass
            try:
                self.process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                forced = True
                self.process.terminate()  # only the PID created above
                try:
                    self.process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait(timeout=5)
        self.log.close()
        free_port(self.args.port)
        require(not forced and self.process.returncode == 0,
                f'unclean server exit: {self.process.returncode}, forced={forced}')


def same_io(port, tid, stack):
    # Fresh connections on every attempt; no accepted placement is silently skipped.
    # Keep other placements alive: otherwise accept balancing can repeatedly choose
    # the less populated thread instead of the script's thread.
    for _ in range(128):
        c = stack.enter_context(Conn(port))
        if c.call('DEBUG', 'IO-THREAD') == tid:
            return c
    raise AssertionError(f'could not place a killer on IO thread {tid}')


def distinct_owners(port):
    with Conn(port) as c:
        keys = [f'busyrecv:route:{i}' for i in range(64)]
        rows = c.call('DEBUG', 'SHARDS', *keys)
    owners = {}
    for key, row in zip(keys, rows):
        owners.setdefault(row[1], key)
    require(len(owners) >= 2, 'front case requires two shard owners')
    return list(owners.values())[:2]


def busy_reply(c, *args):
    try:
        c.call(*args)
    except RespError as error:
        require(str(error).startswith('BUSY '), str(error))
        return True
    return False


def exercise(args, kind, receive, front=False, shutdown=False, half_close=False):
    label = f'{kind}-{receive}-' + ('front' if front else 'owner')
    label += '-shutdown' if shutdown else '-eof' if half_close else '-kill'
    server = Server(args, label)
    result = dict(case=label, mode=args.mode, databases=args.databases)
    try:
        server.ready()
        keys = distinct_owners(args.port) if front else []
        with contextlib.ExitStack() as stack:
            script = stack.enter_context(Conn(args.port))
            tid = script.call('DEBUG', 'IO-THREAD')
            killer = same_io(args.port, tid, stack)
            witness = same_io(args.port, tid, stack)
            before_prime = info(args.port)
            if receive == 'primed':
                value = b'p' * 65536
                for _ in range(2):
                    require(killer.call('ECHO', value) == value, 'single-shot priming echo')
            before = info(args.port)
            if receive == 'primed':
                require(count(before, 'adaptive_single_recvs') >
                        count(before_prime, 'adaptive_single_recvs'), 'single-shot never primed')
            body = ('EVAL', SPIN, len(keys), *keys) if kind == 'eval' else (
                'FCALL', 'busyrecv_spin', len(keys), *keys)
            script.send(*body)
            deadline = time.monotonic() + 3
            while not busy_reply(witness, 'PING'):
                require(time.monotonic() < deadline, 'Lua busy window never opened')
                time.sleep(0.005)
            # This exact connection receives the large command only AFTER the BUSY witness.
            require(busy_reply(killer, 'ECHO', b'x' * (16384 if receive in ('adapt', 'multishot') else 1)),
                    'killer did not receive BUSY')
            control = ('SHUTDOWN', 'NOSAVE') if shutdown else (
                'SCRIPT' if kind == 'eval' else 'FUNCTION', 'KILL')
            started = time.monotonic()
            killer.send(*control)
            if half_close:
                killer.sock.shutdown(socket.SHUT_WR)
            if shutdown:
                # Success is the process exiting on this connection's NOSAVE, before cleanup.
                server.process.wait(timeout=5)
                require(server.process.returncode == 0, 'busy shutdown did not exit cleanly')
                reports = [line for line in (server.directory / 'server.log').read_text().splitlines()
                           if line.startswith('shutdown_report ')]
                require(len(reports) == 1, 'missing shutdown receive witnesses')
                threads = json.loads(reports[0].split(' ', 1)[1])['threads']
                deltas = {}
                for group, field, suffix in (
                        ('recv_adaptive', 'to_single', 'adaptive_to_single'),
                        ('recv_adaptive', 'single_recvs', 'adaptive_single_recvs'),
                        ('recv_multishot', 'cancels', 'multishot_cancels'),
                        ('recv_multishot', 'completions', 'multishot_completions')):
                    deltas[suffix] = sum(t[group][field] for t in threads if group in t) - count(before, suffix)
                result['counters'] = deltas
                if receive == 'adapt':
                    require(deltas['adaptive_to_single'] > 0 and deltas['multishot_cancels'] > 0,
                            'shutdown never exercised adaptive cancellation')
                elif receive == 'primed':
                    require(deltas['adaptive_single_recvs'] >= 2,
                            'BUSY and SHUTDOWN did not both use single-shot')
                else:
                    require(deltas['multishot_completions'] > 0 and deltas['adaptive_to_single'] == 0,
                            'busy shutdown did not use always-multishot')
            else:
                require(killer.read() == b'OK', 'KILL reply')
                try:
                    script.read()
                except RespError as error:
                    require('Script killed by user' in str(error), str(error))
                else:
                    raise AssertionError('runaway was not killed')
                if half_close:
                    try:
                        killer.read()
                    except EOFError:
                        pass
                    else:
                        raise AssertionError('half-closed killer never drained to EOF')
                else:
                    require(killer.call('PING') == b'PONG', 'killer connection lost alignment')
                after = info(args.port)
                result['counters'] = {k: int(after[k]) - int(before[k]) for k in before
                                      if k.startswith('net_io_recv_') or k == 'script_busy_passes'}
                if receive == 'adapt':
                    require(count(after, 'adaptive_to_single') > count(before, 'adaptive_to_single'),
                            'adaptive switch never happened')
                    require(count(after, 'multishot_cancels') > count(before, 'multishot_cancels'),
                            'multishot cancellation never happened')
                if receive == 'multishot':
                    require(count(after, 'multishot_completions') > count(before, 'multishot_completions'),
                            'no multishot input during busy service')
                    require(count(after, 'adaptive_to_single') == 0, 'always-multishot switched')
                else:
                    require(count(after, 'adaptive_single_recvs') > count(before, 'adaptive_single_recvs'),
                            'no single-shot receive after switching')
                if args.mode == '1s' or front:
                    require(int(after['script_busy_passes']) > int(before['script_busy_passes']),
                            'script did not enter the restricted IO service')
            result.update(status='PASS', control_seconds=time.monotonic() - started,
                          busy_observed=True, io_thread=tid)
    except BaseException as error:
        result.update(status='FAIL', error=repr(error))
        raise
    finally:
        try:
            server.stop()
        except BaseException as error:
            result.update(status='FAIL', cleanup_error=repr(error))
            raise
        finally:
            result['server_exit'] = server.process.returncode
            (server.directory / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print('PASS ' + label, flush=True)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--data-dir', '--scratch', dest='data_dir', type=Path,
                        help='optional server data directory inside this worktree (default: output directory)')
    # This regression's adaptive/primed witnesses exercise the explicit legacy arm.
    # The product defaults are -1; select both -1 with --receive multishot to cover them.
    parser.add_argument('--uring-recv-ring', type=int, default=0,
                        help='explicit receive policy (default: 0, legacy regression arm)')
    parser.add_argument('--pass-requests', type=int, default=0,
                        help='explicit pass policy (default: 0, legacy regression arm)')
    parser.add_argument('--mode', choices=('1s', '2s'), required=True)
    parser.add_argument('--ratio', default='2:2')
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--databases', type=int, choices=(1, 16), default=1)
    parser.add_argument('--receive', nargs='+', choices=('adapt', 'primed', 'multishot'), default=['adapt', 'primed'])
    parser.add_argument('--kinds', nargs='+', choices=('eval', 'fcall'), default=['eval', 'fcall'])
    parser.add_argument('--kill-only', action='store_true', help='omit shutdown and half-close cases')
    parser.add_argument('--skip-shutdown', action='store_true',
                        help='omit only the SHUTDOWN NOSAVE cases (kill and half-close still run)')
    parser.add_argument('--extra', nargs=argparse.REMAINDER, default=[], help='extra server flags (last option)')
    args = parser.parse_args()
    if args.data_dir:
        args.data_dir = args.data_dir.resolve()
        require(args.data_dir.is_relative_to(ROOT), 'server data must be inside this worktree')
    require(not args.uring_recv_ring or args.receive == ['multishot'],
            'always-multishot needs --receive multishot; adaptive witnesses are inapplicable')
    args.binary = args.binary.resolve()
    args.output = args.output.resolve()
    require(args.binary.is_file(), 'missing binary')
    require(args.binary.is_relative_to(ROOT), 'binary must be inside this worktree')
    require(args.output.is_relative_to(ROOT / 'build'), 'output must be under this worktree build/')
    require(1024 <= args.port < 65536, 'invalid port')
    args.output.mkdir(parents=True, exist_ok=True)
    def interrupted(*_):
        raise KeyboardInterrupt('termination requested')
    signal.signal(signal.SIGTERM, interrupted)
    results = []
    for front in ([False, True] if args.mode == '2s' else [False]):
        for kind in args.kinds:
            for receive in args.receive:
                cases = [(False, False)] if args.kill_only else [(False, False), (False, True), (True, False)]
                if args.skip_shutdown:
                    cases = [case for case in cases if not case[0]]
                for shutdown, half_close in cases:
                    results.append(exercise(args, kind, receive, front, shutdown, half_close))
                    (args.output / 'summary.json').write_text(json.dumps(results, indent=2) + '\n')
    print(f'PASS busyrecv: {len(results)} cases; every owned server stopped', flush=True)


if __name__ == '__main__':
    main()
