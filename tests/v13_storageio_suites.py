"""Run the two client-only StorageIO batteries with the repository's test process fixtures."""
import argparse
from pathlib import Path
import subprocess
import sys

from _gate_process import server
from aof13_order import Server as LogServer


def client(name, *args):
    subprocess.run([sys.executable, 'tests/' + name + '.py', *map(str, args)], check=True, timeout=180)


def typed(a, root, net):
    flags = ['--shards', 16, '--net-io', net, '--protected-mode', 'no', '--dbfilename']
    data = root / 'capture' / 'data'
    with server(a.binary, a.cores, a.port, root / 'capture',
                [*flags, 'race.tomo', '--atomic', 0]):
        client('snap_typed_race', a.port, 'race', data / 'race.tomo')
    with server(a.binary, a.cores, a.port, root / 'reload',
                [*flags, 'race.tomo.cut'], seed=data):
        client('snap_typed_race', a.port, 'verify', data / 'race.tomo.oracle.json')


def fsync(a, root, net, policy):
    state = root / 'state.json'
    address = ('127.0.0.1', a.port)
    if policy == 'no':
        with server(a.binary, a.cores, a.port, root,
                    ['--shards', 16, '--net-io', net, '--atomic', a.strict, '--strict-order', a.strict,
                     '--protected-mode', 'no', '--appendonly', 'yes', '--appendfsync', 'no']):
            client('aof_fsync', *address, 'populate', state, policy, 128)
        return
    for mode in ('populate', 'verify'):
        srv = LogServer(a.binary, a.port, a.cores, root, mode + '.log', policy, net, a.strict, False)
        try:
            client('aof_fsync', *address, mode, state, policy, 512)
            if mode == 'populate':
                srv.proc.kill()  # this test's quiescent crash image
        finally:
            result = srv.stop()
        if result != (-9 if mode == 'populate' else 0):
            raise AssertionError((mode, result))
        if policy == 'everysec' and mode == 'populate':
            segment = root / 'appendonlydir/appendonly.aof.1.incr.tomo'
            size = segment.stat().st_size
            if size <= 7:
                raise AssertionError('no complete durability-window tail')
            with segment.open('r+b') as image:
                image.truncate(size - 7)  # the inherited recovery battery's final frame


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case', choices=['typed', 'always', 'everysec', 'no'])
    parser.add_argument('--binary', required=True, type=Path)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--port', required=True, type=int)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--net', required=True, choices=['epoll', 'uring'])
    parser.add_argument('--strict', type=int, choices=[0, 1], default=0)
    args = parser.parse_args()
    args.binary = args.binary.resolve(strict=True)
    base = args.output.resolve()
    if base.exists():
        parser.error('use a fresh case directory')
    if args.case == 'typed':
        if args.strict:
            parser.error('the typed ticket oracle requires atomic 0 and strict order requires atomic 1')
        typed(args, base, args.net)
    else:
        fsync(args, base, args.net, args.case)
