#!/usr/bin/env python3
"""Fused cold-interface regression suite. Only local, bounded functional cases."""
import argparse
from contextlib import closing
import itertools
from pathlib import Path
import socket
import time
import sys
from _gate_process import server, info, number, require
from _lib import Conn, RespError

HOST = '127.0.0.1'


def error(reply, what):
    require(isinstance(reply, RespError), f'{what}: expected rejection, got {reply!r}')


def accepts(port):
    with closing(Conn(HOST, port, timeout=4)) as client:
        require(client.must('PING') == b'PONG', 'listener did not admit client')


def check(conn, port, data, config, backend, strict, databases):
    row = info(conn, 'SERVER', 'STATS', 'LB')
    for key, expected in dict(thread_mode='1s', shards='16', net_io=backend,
                              fused_threads='8', client_threads='8', owner_threads='8').items():
        require(row.get(key) == expected, f'{key}: {row.get(key)} expected {expected}')
    require((row.get('tomokv_engine') == 'strict') == bool(strict), 'wrong ordering image')
    require(number(row, 'tomokv_keylb_stage') == 0, 'LB is not idle')
    require(not any('flip' in k or 'ex_chain' in k for k in row), 'obsolete INFO fields')
    answer = conn.cmd('FLIP')
    error(answer, 'FLIP')
    require('unknown command' in str(answer).lower(), str(answer))
    require(conn.must('COMMAND', 'COUNT') == 244, 'command count')
    require(conn.must('COMMAND', 'INFO', 'FLIP') == [None], 'retired dispatch')
    for name, value in (('ratio', '6:2'), ('flip-auto', '0'), ('flip-auto', '1')):
        require(conn.must('CONFIG', 'GET', name) == [], name)
        error(conn.cmd('CONFIG', 'SET', name, value), name)
    for mode in ('split', '2s'):
        error(conn.cmd('CONFIG', 'SET', 'thread-mode', mode), mode)
    error(conn.cmd('ACL', 'SETUSER', 'r0', '+flip'), 'retired ACL rule')
    conn.must('CONFIG', 'REWRITE')
    rewritten = config.read_text().lower()
    require('flip-auto' not in rewritten and '\nratio ' not in rewritten, 'obsolete rewrite')
    conn.must('SET', 'fixture', 'old', 'PX', '60000')
    conn.must('WATCH', 'fixture')
    with closing(Conn(HOST, port)) as peer:
        peer.must('SET', 'fixture', 'new', 'KEEPTTL')
    conn.must('MULTI')
    conn.must('SET', 'fixture', 'lost')
    require(conn.must('EXEC') is None, 'WATCH did not abort')
    require(conn.must('PTTL', 'fixture') > 0, 'TTL lost')
    if databases == 16:
        for _ in range(2):
            conn.must('SWAPDB', 0, 1)
        require(conn.must('GET', 'fixture') == b'new', 'DB drain lost write')
    for field, value in (('bind', HOST), ('port', port), ('appendonly', 'no')):
        conn.must('CONFIG', 'SET', field, value)
    with closing(socket.socket()) as taken:
        taken.bind((HOST, port+2))
        taken.listen()
        error(conn.cmd('CONFIG', 'SET', 'port', port+2), 'occupied listener')
    accepts(port)
    blocker = data / 'appendonlydir'
    blocker.write_text('directory blocked\n')
    error(conn.cmd('CONFIG', 'SET', 'appendonly', 'yes', 'port', port+1), 'AOF rollback')
    require(conn.must('CONFIG', 'GET', 'appendonly') == [b'appendonly', b'no'], 'AOF rollback')
    accepts(port)
    blocker.unlink()
    conn.must('CONFIG', 'SET', 'bind', '127.0.0.2')
    with closing(Conn('127.0.0.2', port, timeout=4)) as peer:
        require(peer.must('PING') == b'PONG', 'new bind')
    conn.must('CONFIG', 'SET', 'bind', HOST)
    conn.must('CONFIG', 'SET', 'port', port+1, 'appendonly', 'yes')
    accepts(port+1)
    conn.must('SET', 'aof-key', 'value')
    deadline = time.monotonic() + 10
    while True:
        persistence = info(conn, 'PERSISTENCE')
        if not any(number(persistence, k) for k in ('aof_rewrite_in_progress', 'aof_rewrite_scheduled')):
            break
        require(time.monotonic() < deadline, 'AOF enable rewrite never finished')
        time.sleep(.01)
    require(persistence.get('aof_last_bgrewrite_status') == 'ok', 'AOF rewrite failed')
    conn.must('CONFIG', 'SET', 'port', port, 'appendonly', 'no')
    accepts(port)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('image', type=Path)
    cli.add_argument('artifacts', type=Path)
    cli.add_argument('--port', type=int, default=31120)
    args = cli.parse_args()
    require(31100 <= args.port <= 31172, 'port outside lane')
    args.artifacts.mkdir(parents=True)
    failures = 0
    for n, (backend, strict, db) in enumerate(itertools.product(('epoll','uring'), (0,1), (1,16))):
        directory = args.artifacts / f'{backend}-{strict}-db{db}'
        port = args.port + 3*n
        config = directory.with_suffix('.conf')
        config.write_text('thread-mode fused\n')
        argv = ['--databases', db, '--shards', 16, '--net-io', backend, '--strict-order',
                strict, '--atomic', 1, '--key-lb', 0, '--client-lb', 0]
        try:
            with server(args.image, '0-7', port, directory, argv, config=config) as (conn, proc):
                check(conn, port, directory/'data', config, backend, strict, db)
            log = (directory/'server.log').read_text()
            for err in ('AddressSanitizer', 'ThreadSanitizer', 'runtime error:', 'LeakSanitizer'):
                require(err not in log, err)
            print('PASS', directory.name, 'CONFIG WATCH TTL DB listener rollback AOF shutdown', flush=True)
        except Exception as e:
            failures += 1
            print('FAIL', directory.name, str(e)[:300], flush=True)
    return int(bool(failures))


if __name__ == '__main__':
    sys.exit(main())
