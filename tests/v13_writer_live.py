#!/usr/bin/env python3
"""Writer card, live half: the process exit status and the log that is left behind (L.S02).

  python3 tests/v13_writer_live.py --binary build/tomokv --cores 0-7 --port 20000 --output DIR

Both orderings and both network engines (io_uring and syscall persistence). Owned processes, fresh
directories, no load. A write error is injected by lowering RLIMIT_FSIZE to the log's current size.
"""
import argparse
import json
import os
from pathlib import Path
import resource
import signal
import socket
import subprocess
import time

from _lib import Conn, info, wait_ready

BASE = b'b' * 300000  # keeps the lowered limit above anything the server prints
failures = []


def check(ok, what):
    print(('PASS ' if ok else 'FAIL ') + what, flush=True)
    if not ok:
        failures.append(what)


def armed(ok, what):
    if not ok:
        raise SystemExit('UNARMED ' + what)


class Server:
    def __init__(self, args, directory, label, strict, engine, extra):
        self.args = args
        with socket.socket() as probe:
            armed(probe.connect_ex(('127.0.0.1', args.port)) != 0, 'port in use')
        argv = ['taskset', '-c', args.cores, str(args.binary), '--bind', '127.0.0.1', '--port',
                str(args.port), '--dir', str(directory), '--shards', '16', '--databases', '1',
                '--save', '', '--net-io', engine, '--strict-order', str(strict),
                '--auto-aof-rewrite-percentage', '0'] + extra
        (directory / (label + '.argv.json')).write_text(json.dumps(argv) + '\n')

        def limits():
            resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)

        self.log = (directory / (label + '.log')).open('wb')
        self.process = subprocess.Popen(argv, stdout=self.log, stderr=subprocess.STDOUT,
                                        preexec_fn=limits, env=dict(os.environ, LC_ALL='C'))
        try:
            self.conn = wait_ready('127.0.0.1', args.port, timeout=30, process=self.process)
        except BaseException:
            self.process.kill()
            self.process.wait()
            raise

    def stop(self):
        """SHUTDOWN NOSAVE and the exit status. A server that stays up is killed and reported."""
        self.conn.send('SHUTDOWN', 'NOSAVE')
        try:
            reply = self.conn.read()
        except (EOFError, ConnectionResetError):
            reply = None
        self.conn.close()
        try:
            status = self.process.wait(timeout=20)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
            status = f'no exit (reply {reply!r})'
        self.log.close()
        return status


def increment(directory):
    files = sorted((directory / 'appendonlydir').glob('*.incr.*'))
    armed(len(files) == 1, f'one increment, got {files}')
    return files[0]


def settled(server, wanted, what):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        row = info(server.conn, 'persistence')
        if wanted(row):
            return
        time.sleep(.01)
    raise SystemExit('UNARMED ' + what)


def case(args, strict, engine):
    name = f'strict={strict} {engine}'
    log = ['--appendonly', 'yes', '--appendfsync', 'everysec']

    directory = args.output / f'clean-{strict}-{engine}'
    directory.mkdir(parents=True)
    server = Server(args, directory, 'write', strict, engine, log)
    armed(server.conn.must('SET', 'base', BASE) == b'OK', 'base write')
    # The log is emptied and reused in place twice while other workers keep reading its state.
    for value in ('no', 'yes', 'no', 'yes'):
        armed(server.conn.must('CONFIG', 'SET', 'appendonly', value) == b'OK', 'toggle')
        if value == 'yes':
            settled(server, lambda row: row['aof_rewrite_in_progress'] == '0' and
                    row['aof_rewrite_scheduled'] == '0', 'initial rewrite')
    for i in range(200):
        armed(server.conn.must('SET', f'k{i}', str(i)) == b'OK', 'acknowledged write')
    check(server.stop() == 0, f'{name}: adjacent control, a drained log exits 0')
    server = Server(args, directory, 'restart', strict, engine, log)
    got = server.conn.must('MGET', *[f'k{i}' for i in range(200)])
    check(got == [str(i).encode() for i in range(200)] and server.conn.must('GET', 'base') == BASE,
          f'{name}: adjacent control, every acknowledged write reloads')
    server.stop()

    directory = args.output / f'failed-{strict}-{engine}'
    directory.mkdir(parents=True)
    server = Server(args, directory, 'write', strict, engine, log)
    armed(server.conn.must('SET', 'base', BASE) == b'OK', 'base write')
    path = increment(directory)
    deadline = time.monotonic() + 10
    while path.stat().st_size < len(BASE) and time.monotonic() < deadline:
        time.sleep(.01)
    limit = path.stat().st_size
    armed(limit > len(BASE), 'base record on disk')
    resource.prlimit(server.process.pid, resource.RLIMIT_FSIZE, (limit + 100000, resource.RLIM_INFINITY))
    server.conn.send('SET', 'lost', b'x' * 200000)
    server.conn.read()
    settled(server, lambda row: row['aof_last_write_status'] == 'err', 'write error')
    check(path.stat().st_size == limit, f'{name}: E.A06 the partial record is cut from the log')
    status = server.stop()
    check(status not in (0,) and isinstance(status, int) and status > 0,
          f'{name}: L.S02 a failed log exits unsuccessfully (status {status})')
    server = Server(args, directory, 'restart', strict, engine, log)
    check(server.conn.must('GET', 'base') == BASE and server.conn.must('GET', 'lost') is None,
          f'{name}: the good prefix reloads')
    server.stop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--cores', default='0-7')
    parser.add_argument('--port', type=int, default=20000)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.binary = args.binary.resolve()
    args.output = args.output.resolve()
    for strict in (0, 1):
        for engine in ('uring', 'epoll'):
            case(args, strict, engine)
    raise SystemExit(1 if failures else 0)


if __name__ == '__main__':
    main()
