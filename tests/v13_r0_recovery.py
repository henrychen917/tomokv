#!/usr/bin/env python3
"""Write a c1 snapshot or always-sync AOF and cold-recover independent copies."""
import argparse
from itertools import product
from pathlib import Path

from _gate_process import server, require
from v13_r0_identity import PIN, DIGEST, file_sha


def state(client, databases, initialize):
    for db in range(0, databases, max(1, databases-1)):
        if db:
            require(client.must('SELECT', db) == b'OK', 'SELECT')
        value = b'\x00fixture\r\n' + str(db).encode()
        if initialize:
            require(client.must('SET', 'bytes', value, 'PX', 600000) == b'OK', 'SET')
            require(client.must('HSET', 'h', 'field', value) == 1, 'HSET')
            require(client.must('RPUSH', 'list', 'a', value) == 2, 'RPUSH')
            require(client.must('MULTI') == b'OK', 'MULTI')
            require(client.must('SET', 'left', value) == b'QUEUED', 'left')
            require(client.must('SET', 'right', value) == b'QUEUED', 'right')
            require(client.must('EXEC') == [b'OK', b'OK'], 'EXEC')
        require(client.must('MGET', 'left', 'bytes', 'right') == [value] * 3, 'recovery MGET')
        require(client.must('HGET', 'h', 'field') == value, 'recovery hash')
        require(client.must('LRANGE', 'list', 0, -1) == [b'a', value], 'recovery list')
        require(0 < client.must('PTTL', 'bytes') <= 600000, 'recovery TTL')
    if databases > 1:
        client.must('SELECT', 0)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('out', type=Path)
    cli.add_argument('images', type=Path, nargs='+')
    args = cli.parse_args()
    require(file_sha(PIN) == DIGEST, 'parent digest')
    args.out.mkdir(parents=True)
    images = [(file_sha(p), p) for p in args.images]
    print('writer', DIGEST, flush=True)
    for i, (backend, strict, db, aof) in enumerate(product(('epoll', 'uring'), (0, 1), (1, 16), (0, 1))):
        port = 31148 + i
        case = f'{backend}-s{strict}-db{db}-' + ('aof' if aof else 'snapshot')
        home = args.out / case
        argv = ['--thread-mode', 'fused', '--net-io', backend, '--strict-order', strict, '--atomic', 1,
                '--key-lb', 0, '--client-lb', 0, '--shards', 16, '--appendonly', 'yes' if aof else 'no',
                '--appendfsync', 'always']
        with server(PIN, '0-7', port, home / 'writer', argv, databases=db) as (client, _):
            state(client, db, True)
            if not aof:
                require(client.must('SAVE') == b'OK', 'snapshot')
        seed = home / 'writer' / 'data'
        require((seed / ('appendonlydir' if aof else 'dump.tomo')).exists(), 'missing seed')
        for sha, binary in images:
            with server(binary, '0-7', port, home / sha[:8], argv, databases=db, seed=seed) as (client, _):
                state(client, db, False)
            print('PASS', case, sha, flush=True)


if __name__ == '__main__':
    main()
