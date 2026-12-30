#!/usr/bin/env python3
"""A save starts although commands of its own worker have ended early and are not answered yet.

  python3 tests/save_beside_ends.py --binary build/tomokv --cores 0-3 --port 20000 [--seconds 6] [-- server options]

Without server options it goes through the modes.

BGSAVE waits until every table is settled, that is until the read points from before it have ended,
and it waits on the worker that has read it. A command over several keys can end in its first phase
(LMPOP of empty lists, RENAME of nothing, a wrong type): its read point must end there and then, for the
reply is retired by the worker that waits. The connection of such a command and the one that asks for the
save are on one worker, and both send at once. Writes over several keys go on beside them, and transactions
that read several keys and publish to channels of every worker: their read point ends with their last read,
for the worker that waits delivers no message.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time

from _lib import Conn, RespError, encode, landed, wait_until

ENDS = [
    ('LMPOP', '2', 'none0', 'none1', 'LEFT'), ('ZMPOP', '2', 'none0', 'none1', 'MIN'),
    ('RENAME', 'none0', 'none1'), ('RENAMENX', 'none0', 'none1'), ('COPY', 'none0', 'none1'),
    ('LMOVE', 'none0', 'none1', 'LEFT', 'RIGHT'), ('RPOPLPUSH', 'none0', 'none1'), ('SMOVE', 'none0', 'none1', 'm'),
    ('SINTERSTORE', 'none0', 'none1', 'none2'), ('SUNIONSTORE', 'none0', 'text1', 'none2'),
    ('ZUNIONSTORE', 'none0', '2', 'none1', 'text1'), ('ZRANGESTORE', 'none0', 'none1', '0', '-1'),
    ('BITOP', 'AND', 'none0', 'none1', 'list1'), ('PFMERGE', 'none0', 'none1', 'list1'), ('PFCOUNT', 'none0', 'list1'),
    ('MSETNX', 'text1', 'x', 'none0', 'x'), ('LCS', 'none0', 'list1'), ('SINTERCARD', '2', 'none0', 'text1'),
    ('SORT', 'list1', 'STORE', 'none0'), ('GEOSEARCHSTORE', 'none0', 'none1', 'FROMLONLAT', '0', '0', 'BYRADIUS', '1', 'm'),
    ('MGET', 'none0', 'none1', 'text1'), ('EXISTS', 'none0', 'none1'), ('DEL', 'none0', 'none1'),
    ('EVAL', "return redis.call('GET', KEYS[1])", '2', 'none0', 'none1'),
    ('EVAL', "return redis.call('LPUSH', KEYS[1], 'x')", '2', 'text1', 'none1'),
]


MODES = [[], ['--strict-order', '1'], ['--read-local', '1'], ['--reorder', '1'], ['--net-io', 'epoll'], ['--databases', '1']]


def run(a, options, port):
    directory = tempfile.mkdtemp(prefix='save-ends-')
    log = open(os.path.join(directory, 'log'), 'w')
    server = subprocess.Popen(['taskset', '-c', a.cores, os.path.abspath(a.binary), '--port', str(port), '--bind', '127.0.0.1',
                               '--save', '', '--dir', directory, '--enable-debug-command', 'yes', *options], stdout=log, stderr=log)
    connect = lambda: Conn('127.0.0.1', port, timeout=20)

    def up():
        try:
            return connect()
        except OSError:
            return None
    wait_until(up, 20)
    stop, failed = threading.Event(), []

    def writes(number):
        conn = connect()
        batch = b''.join(encode('MSET', *(x for k in range(4) for x in (f'w{(number + i * 3 + k * 5) % 24}', 'v'))) for i in range(8))
        try:
            while not stop.is_set():
                conn.raw(batch)
                for _ in range(8):
                    conn.read()
        except OSError as error:
            failed.append(f'a writer: {error}')

    def publishes(number):
        conn = connect()
        unit = [('MULTI',), *(('GET', f'w{(number + k * 5) % 24}') for k in range(4)),
                *(('PUBLISH', f'channel{c}', 'x') for c in range(16)), ('EXEC',)]
        batch = b''.join(encode(*command) for command in unit) * 4
        try:
            while not stop.is_set():
                conn.raw(batch)
                for _ in range(4 * len(unit)):
                    conn.read()
                published[number] += 4
        except OSError as error:
            failed.append(f'a transaction that publishes: {error}')

    published = [0] * 4
    threads = [threading.Thread(target=t, args=(n,), daemon=True) for t in (writes, publishes) for n in range(4)]
    try:
        control = connect()
        control.must('SET', 'text1', 'x'), control.must('RPUSH', 'list1', 'x', 'y')
        thread = lambda conn: conn.must('DEBUG', 'IO-THREAD')
        saver = connect()
        ends = landed(connect, thread, thread(saver), count=4)
        for t in threads:
            t.start()
        until, saves, turn = time.monotonic() + a.seconds, 0, 0
        while time.monotonic() < until and not failed:
            command = ENDS[turn % len(ENDS)]
            turn += 1
            for conn in ends:
                conn.send(*command)
            saver.send('BGSAVE')
            try:
                reply = saver.read()
                for conn in ends:
                    conn.read()
            except OSError as error:
                failed.append(f'{" ".join(command)}, then BGSAVE: no answer for 20 s ({error})')
                break
            saves += not isinstance(reply, RespError)
            if not wait_until(lambda: b'rdb_bgsave_in_progress:0' in control.must('INFO', 'persistence'), 20):
                failed.append(f'{" ".join(command)}: the save does not end')
        if not saves:
            failed.append('no save ran')
        if not all(published):
            failed.append('a connection published nothing')
        print(f'{saves} saves beside {turn} commands that end early and {sum(published)} transactions that publish {options}')
    finally:
        stop.set()
        for t in threads:
            if t.is_alive():
                t.join(20)
        server.kill()
        server.wait()
        shutil.rmtree(directory, ignore_errors=True)
    for text in failed:
        print('FAIL', text)
    return bool(failed)


def main():
    argv = sys.argv[1:]
    own = argv[argv.index('--') + 1:] if '--' in argv else None
    p = argparse.ArgumentParser()
    p.add_argument('--binary', required=True)
    p.add_argument('--cores', default='0-3')
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--seconds', type=float, default=6)
    a = p.parse_args(argv[:argv.index('--')] if '--' in argv else argv)
    return sum([run(a, options, a.port + i)  # a killed server can hold its port for some milliseconds
                for i, options in enumerate(MODES if own is None else [own])])


if __name__ == '__main__':
    sys.exit(main())
