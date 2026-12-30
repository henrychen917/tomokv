#!/usr/bin/env python3
"""Compare complete COMMAND frames over TCP with the c1 freeze and its projection."""
import argparse
from contextlib import closing
import gzip
import hashlib
import itertools
import json
from pathlib import Path
from _gate_process import info, require, server
from _lib import Conn
from v13_r0_wire import DOC, project


def check(client, ref, port, backend, db, strict, armed):
    row = info(client, 'SERVER')
    require(row['thread_mode'] == '1s' and row['net_io'] == backend and row['shards'] == '16'
            and row['fused_threads'] == '8' and (row.get('tomokv_engine') == 'strict') == bool(strict),
            'wrong engine')
    for key, value in [('read-local', armed), ('databases', db)]:
        got = client.must('CONFIG', 'GET', key)
        require(got == [key.encode(), str(value).encode()], (key, value, got))
    seen = set()
    for protocol in (2, 3):
        with closing(Conn('127.0.0.1', port, timeout=5)) as wire:
            wire.must('HELLO', protocol)
            for suffix in ('', 'COUNT', 'DOCS', 'INFO', 'LIST'):
                name = f'resp{protocol}-COMMAND{suffix}'
                expected = ref[name]
                wire.send('COMMAND', *([suffix] if suffix else []))
                got = wire.file.read(len(expected))
                require(got == expected, (name, len(got), hashlib.sha256(got).hexdigest()))
                # Reject extra bytes after the expected frame, including the last one.
                wire.send('PING')
                require(wire.file.readline() == b'+PONG\r\n', f'{name} trailing data')
                seen.add(name)
    require(seen == ref.keys(), 'incomplete comparison')


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('image', type=Path)
    cli.add_argument('output', type=Path)
    cli.add_argument('--parent', action='store_true')
    args = cli.parse_args()
    args.output.mkdir(parents=True)
    with args.image.open('rb') as f:
        print('image', hashlib.file_digest(f, 'sha256').hexdigest(), flush=True)
    with gzip.open(DOC / 'command.json.gz') as f:
        frames = {k: v.encode() for k, v in json.load(f).items()}
    if not args.parent:
        frames = {k: project(k, raw) for k, raw in frames.items()}
    for key, raw in sorted(frames.items()):
        print(key, len(raw), hashlib.sha256(raw).hexdigest())
    for backend, db, strict, armed in itertools.product(('epoll', 'uring'), (1, 16), (0, 1), (0, 1)):
        directory = args.output / f'{backend}-db{db}-strict{strict}-rl{armed}'
        flags = ['--thread-mode', 'fused', '--shards', 16, '--net-io', backend,
                 '--strict-order', strict, '--read-local', armed, '--atomic', 1]
        with server(args.image, '0-7', 31175, directory, flags, databases=db) as (client, _):
            check(client, frames, 31175, backend, db, strict, armed)
        print('PASS', directory.name, len(frames), flush=True)


if __name__ == '__main__':
    main()
