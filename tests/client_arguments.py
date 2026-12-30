#!/usr/bin/env python3
"""The arguments of commands in progress in CLIENT LIST, against Redis: `argv-mem` names them, and
`tot-mem` holds them."""
import argparse
import os
from pathlib import Path
import sys
import time

from authfix import Resp, Run, Server
from reply_memory import MB, client, frame

BIG = b'x' * MB


def wait_for(port, name, good, seconds=10):
    deadline = time.monotonic() + seconds
    while True:
        row = client(port, name)
        if row and good(row): return row
        if time.monotonic() > deadline: return row
        time.sleep(.02)


def blocked(server, name, *command):
    c = Resp(server.port)
    c.cmd('CLIENT', 'SETNAME', name)
    c.sock.sendall(frame(*command))
    return c, wait_for(server.port, name, lambda row: b'b' in row[b'flags'])


def cases(server):
    port, seen = server.port, {}
    for name, key, more in (('small', 'nokey', ()), ('large', BIG * 10, ('nokey',))):
        c, row = blocked(server, name, 'BLPOP', key, *more, 0)
        seen[f'BLPOP with a {name} key: argv-mem'] = int(row[b'argv-mem'])
        seen[f'BLPOP with a {name} key: tot-mem holds it'] = int(row[b'tot-mem']) >= len(key)
        with Resp(port) as other:
            other.cmd('RPUSH', 'nokey', 1)
        c.read()
        row = client(port, name)
        seen[f'BLPOP with a {name} key, answered: argv-mem'] = int(row[b'argv-mem'])
        c.__exit__()
    with Resp(port) as c:
        info = dict(f.split(b'=', 1) for f in c.cmd('CLIENT', 'INFO').split() if b'=' in f)
        seen['CLIENT INFO about itself: argv-mem'] = int(info[b'argv-mem'])
    return seen


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    oracle, run = Run(args, args.oracle, True), Run(args, args.binary, False)
    with Server(oracle, 'redis', '1s') as server:
        reference = cases(server)
    failures = oracle.finish()
    for label, extra in (('default', []), ('strict', ['--strict-order', '1']), ('epoll', ['--net-io', 'epoll']),
                         ('read-local', ['--read-local', '1'])):
        args.databases = 1 if label == 'read-local' else 16
        with Server(run, label, '1s', extra=extra) as server:
            for name, value in cases(server).items():
                run.check(f'{label}: {name}', value, reference[name])
    failures += run.finish()
    print(f'client_arguments: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
