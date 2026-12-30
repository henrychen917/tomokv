#!/usr/bin/env python3
"""Relink a private fixture from a release snapshot and test CONFIG on real workers."""
import argparse
from contextlib import closing
import gzip
import hashlib
import itertools
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import time
import tls
from _gate_process import info, number, require, server
from _lib import Conn, RespError

DOC = Path(__file__).resolve().parents[1] / 'tests/fixtures/link'
LOGS = dict(c1='c1.gz', fused='fused.gz',
            listeners='listeners.gz')
PORT = 31170
BASE = dict(bind='127.0.0.1', port=str(PORT), appendonly='no')
NEXT = dict(bind='127.0.0.2', port=str(PORT+1), appendonly='yes')
BOUND = 'ERR FLIP cannot bound retained descriptors'
LEGACY = 'ERR FLIP could not reserve listener and descriptor state'
CURRENT = 'ERR could not reserve listener state'
FAILURE = dict(bind='Failed to bind to specified addresses.',
               port='Unable to listen on this port. Check server logs.',
               appendonly='Unable to turn on AOF. Check server logs.')


def relink(arm, tree, root):
    src = Path(__file__).with_suffix('.cc').resolve()
    obj = root / 'fault.o'
    binary = root / 'private'
    subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-O2', '-c',
                    src, '-o', obj], check=True)
    names = re.findall(r'^WRAP_REBIND\(\w+, (\w+)\)', src.read_text(), re.M)
    require(len(set(names)) == 4, 'missing CONFIG caller')
    with gzip.open(DOC / LOGS[arm], 'rt') as archive:
        (line,) = [row.split('\t')[-1] for row in archive if ' -o build/tomokv ' in row]
    cmd = shlex.split(line)
    require(cmd[0] == 'g++' and cmd.count('-o') == 1, 'unexpected link recipe')
    cmd[cmd.index('-o')+1] = str(binary)
    cmd += [str(obj), '-Wl,--strip-debug']
    cmd += ['-Wl,--wrap='+name for name in names+['getrlimit', '_Znwm', '_Znam']]
    (root/'link.txt').write_text(shlex.join(cmd)+'\n')
    subprocess.run(cmd, cwd=tree, check=True)
    print(arm, 'private fixture sha256', hashlib.sha256(binary.read_bytes()).hexdigest(), flush=True)
    return binary


def settings(client, expected):
    for key, value in expected.items():
        got = client.must('CONFIG', 'GET', key)
        require(got == [key.encode(), value.encode()], f'{key} {got!r}, expected {value}')
    with closing(Conn(expected['bind'], int(expected['port']), timeout=4)) as peer:
        require(peer.must('GET', 'r0-probe') == b'alive', 'fresh accept or data loss')


def apply(client, values, keys):
    return client.cmd('CONFIG', 'SET', *(word for key in keys for word in (key, values[key])))


def case(binary, directory, arm, backend, db, strict, change, fault):
    removed = arm == 'listeners'
    keys = list(BASE) if change == 'all' else [change]
    parameter = keys[0]
    refusal = not removed or fault == 'state'
    detail = CURRENT if removed else BOUND if fault in ('limit', 'overflow') else LEGACY
    os.environ['TOMO_R0_FAULT'] = fault
    flags = ['--thread-mode', 'fused', '--strict-order', strict, '--shards', 16, '--net-io',
             backend, '--atomic', 1, '--key-lb', 0, '--client-lb', 0]
    collision = change == 'port' and fault == 'state'
    if collision:
        certs = directory.parent / 'certs'
        flags += ['--tls-port', PORT+2, '--tls-cert-file', certs/'server.crt',
                  '--tls-key-file', certs/'server.key', '--tls-ca-cert-file', certs/'ca.crt',
                  '--tls-auth-clients', 'no']
    with server(binary, '0-7', PORT, directory, flags, databases=db) as (client, _):
        row = info(client, 'SERVER', 'STATS', 'LB')
        require(row['thread_mode'] == '1s' and row['net_io'] == backend and row['shards'] == '16'
                and (row.get('tomokv_engine') == 'strict') == bool(strict), 'wrong engine')
        require(row['fused_threads'] == '8' and client.must('CONFIG', 'GET', 'databases') ==
                [b'databases', str(db).encode()], 'wrong worker or database count')
        client.must('SET', 'r0-probe', 'alive')
        require(apply(client, BASE, keys) == b'OK', 'no-op')
        settings(client, BASE)
        if collision:
            tls_error = "ERR CONFIG SET failed (possibly related to argument 'port') - "
            require(client.cmd('CONFIG', 'SET', 'port', PORT+2) ==
                    RespError(tls_error+FAILURE['port']), 'TLS collision')
            settings(client, BASE)
            with closing(tls.Conn(BASE['bind'], PORT+2, tls.context(str(certs)))) as probe:
                require(probe.command('PING') == b'PONG', 'TLS listener lost')
        result = apply(client, NEXT, keys)
        if refusal:
            wire = f"ERR CONFIG SET failed (possibly related to argument '{parameter}') - "
            require(result == RespError(wire+FAILURE[parameter]), f'unexpected response {result!r}')
            settings(client, BASE)
            result = apply(client, NEXT, keys)
        require(result == b'OK', f'commit {result!r}')
        settings(client, {**BASE, **{key: NEXT[key] for key in keys}})
        if 'appendonly' in keys:
            deadline = time.monotonic() + 10
            while True:
                row = info(client, 'PERSISTENCE')
                if not any(number(row, k) for k in ('aof_rewrite_in_progress', 'aof_rewrite_scheduled')):
                    break
                require(time.monotonic() < deadline, 'AOF enable timeout')
                time.sleep(.01)
            require(row['aof_last_bgrewrite_status'] == 'ok', 'bad AOF rewrite')
        require(apply(client, BASE, keys) == b'OK', 'restore')
        settings(client, BASE)
    lines = (directory/'server.log').read_text().splitlines()
    diagnostics = [s for s in lines if s.startswith('CONFIG ')]
    expected = ['CONFIG port: Address already in use'] if collision else []
    if refusal:
        expected.append(f'CONFIG {parameter}: {detail}')
    require(diagnostics == expected, str(diagnostics))
    image = 'tomo' + ('_strict' if strict else '') + ('_db0' if db == 1 else '')
    visits = [s.removeprefix(f'R0-visit {image} ') for s in lines if s.startswith('R0-visit ')]
    positive = '0 1 0 0' if removed else '1 1 1 0'
    fail = '0 1 0 1' if removed else {'limit': '1 0 0 1', 'overflow': '1 0 0 1',
                                      'state': '1 1 0 1', 'Pending': '1 1 1 1'}[fault]
    require(visits == ['0 0 0 0'] * (1+collision) + ([fail] if refusal else []) + [positive, '0 0 0 0'],
            f'unexpected visits {visits}')
    print('PASS', directory.name, 'reject/retry' if refusal else 'commit',
          '|'.join(visits), *diagnostics, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('arm', choices=LOGS)
    parser.add_argument('tree', type=Path)
    parser.add_argument('root', type=Path)
    args = parser.parse_args()
    root = args.root.resolve()
    root.mkdir(parents=True, exist_ok=False)
    binary = relink(args.arm, args.tree, root)
    tls.generate(str(root / 'certs'))
    for row in itertools.product(('epoll', 'uring'), (1, 16), (0, 1), (*BASE, 'all'),
                                 ('limit', 'overflow', 'state', 'Pending')):
        directory = root / '-'.join(map(str, row))
        case(binary, directory, args.arm, *row)


if __name__ == '__main__':
    sys.exit(main())
