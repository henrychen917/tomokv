#!/usr/bin/env python3
"""A saved file has every key that commands only read while the save was under way.

  python3 tests/save_beside_sources.py --binary build/tomokv --cores 0-3 --port 20000 [-- server options]

COPY and the STORE commands read some of their keys and write another one. When all lie on one shard and one
of them has versions (a transaction or a MGET is open on it), such a command once put a copy of every key it
touches into the table. The save under way is only asked about the keys that are written. So a source that the
save had not reached yet was taken out of the table that it was reading, and the file did not have it.
Without server options it goes through the modes.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time

from _lib import Conn, encode, wait_until

EACH = 250  # sources of every kind
KINDS = {  # name: (how a source is made, the command that reads it, how it is asked for afterwards)
    'copy': (lambda s: ('SET', s, 'v' + s), lambda s, o, d: ('COPY', s, d, 'REPLACE'), 'GET'),
    'sunion': (lambda s: ('SADD', s, 'a' + s, 'b'), lambda s, o, d: ('SUNIONSTORE', d, s, o), 'SCARD'),
    'sinter': (lambda s: ('SADD', s, 'a' + s, 'b'), lambda s, o, d: ('SINTERSTORE', d, s, o), 'SCARD'),
    'zunion': (lambda s: ('ZADD', s, '1', 'a' + s), lambda s, o, d: ('ZUNIONSTORE', d, '2', s, o), 'ZCARD'),
    'zrange': (lambda s: ('ZADD', s, '1', 'a', '2', 'b'), lambda s, o, d: ('ZRANGESTORE', d, s, '0', '-1'), 'ZCARD'),
    'bitop': (lambda s: ('SET', s, 'v' + s), lambda s, o, d: ('BITOP', 'OR', d, s, o), 'GET'),
    'pfmerge': (lambda s: ('PFADD', s, 'a', 'b'), lambda s, o, d: ('PFMERGE', d, s, o), 'PFCOUNT'),
    'sort': (lambda s: ('RPUSH', s, '3', '1', '2'), lambda s, o, d: ('SORT', s, 'STORE', d), 'LLEN'),
}
MODES = [[], ['--strict-order', '1'], ['--databases', '1'], ['--read-local', '1']]


def source(kind, i):
    return f'{{{kind}{i}}}s'


def run(a, options, port):
    directory = tempfile.mkdtemp(prefix='save-sources-')

    def boot(at):
        server = subprocess.Popen(['taskset', '-c', a.cores, os.path.abspath(a.binary), '--port', str(at), '--bind', '127.0.0.1',
                                   '--save', '', '--dir', directory, '--shards', '8', *options], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        def up():
            try:
                conn = Conn('127.0.0.1', at, timeout=30)
                return conn if conn.cmd('PING') == b'PONG' else None
            except OSError:
                return None
        return server, wait_until(up, 30) and up()

    def pipeline(conn, commands):
        out = []
        for at in range(0, len(commands), 500):
            conn.raw(b''.join(encode(*c) for c in commands[at:at + 500]))
            out += [conn.read() for _ in commands[at:at + 500]]
        return out

    every = [(kind, i) for kind in KINDS for i in range(EACH)]
    ask = [(KINDS[kind][2], source(kind, i)) for kind, i in every]
    server, control = boot(port)
    try:
        pipeline(control, [('SET', f'big{i}', 'v' * 2000) for i in range(60000)])  # something to save first
        pipeline(control, [KINDS[kind][0](source(kind, i)) for kind, i in every])
        before = pipeline(control, ask)
        control.must('BGSAVE')

        def commands(number):
            conn = Conn('127.0.0.1', port, timeout=30)
            mine = every[number::4]
            for at in range(0, len(mine), 20):
                batch = []
                for kind, i in mine[at:at + 20]:
                    s, d, o = source(kind, i), f'{{{kind}{i}}}d', f'{{{kind}{i}}}o'
                    batch += [('MSET', d, 'q', f'x{i}', 'q', f'y{i}', 'q', f'z{i}', 'q'), KINDS[kind][1](s, o, d), ('MGET', d, f'x{i}', f'y{i}')]
                pipeline(conn, batch)
        threads = [threading.Thread(target=commands, args=(n,)) for n in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        during = b'rdb_bgsave_in_progress:1' in control.must('INFO', 'persistence')
        wait_until(lambda: b'rdb_bgsave_in_progress:0' in control.must('INFO', 'persistence'), 60)
        live = pipeline(control, ask)
    finally:
        server.kill()
        server.wait()
    server, control = boot(port + 1)
    try:
        after = pipeline(control, ask)
    finally:
        server.kill()
        server.wait()
        shutil.rmtree(directory, ignore_errors=True)
    lost = [name for (_, name), x, y in zip(ask, before, after) if x != y]
    changed = [name for (_, name), x, y in zip(ask, before, live) if x != y]
    print(f'{len(every)} sources, the save outlasted the commands: {during}, not in the file as they were: {len(lost)} {lost[:4]} {options}')
    if changed:
        print('FAIL changed by a command that only reads them:', changed[:4])
    if lost:
        print('FAIL lost from the file:', lost[:4])
    return bool(lost or changed)


def main():
    argv = sys.argv[1:]
    own = argv[argv.index('--') + 1:] if '--' in argv else None
    p = argparse.ArgumentParser()
    p.add_argument('--binary', required=True)
    p.add_argument('--cores', default='0-3')
    p.add_argument('--port', type=int, required=True)
    a = p.parse_args(argv[:argv.index('--')] if '--' in argv else argv)
    return sum([run(a, options, a.port + 2 * i) for i, options in enumerate(MODES if own is None else [own])])


if __name__ == '__main__':
    sys.exit(main())
