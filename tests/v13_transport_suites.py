"""Run a client-only transport row against an owned fused server and check shutdown."""
import argparse
from pathlib import Path
import subprocess
import sys
from types import SimpleNamespace

from _gate_process import server
from _netfix import server as reference


def run(args):
    flags = ['--thread-mode', '1s', '--shards', 16, '--net-io', args.net,
             '--strict-order', args.strict, '--atomic', 1]
    if args.case != 'netio':
        flags += ['--read-local', 1, '--reorder', 1, '--client-lb', 0, '--key-lb', 0]
    if args.case == 'neighbour':
        flags += ['--accept-balance', 0]
    address = ['127.0.0.1', str(args.port)]
    with server(args.binary, args.cores, args.port, args.output / 'candidate', flags,
                databases=args.databases) as (_, process):
        if args.case == 'netio':
            subprocess.run([sys.executable, '-B', 'tests/netio.py', *address, args.net,
                            '--coalesced-eof'], check=True, timeout=180)
            return
        resume = [sys.executable, '-B', 'tests/respresume.py', args.case, *address]
        if args.case == 'fragment':
            oracle = SimpleNamespace(port=args.port + 1, oracle=str(args.oracle.resolve(strict=True)),
                                     output=args.output, cores=args.cores)
            with reference(oracle, 'oracle', oracle=True):
                subprocess.run([*resume, '--oracle-port', str(oracle.port)], check=True)
        else:
            subprocess.run([*resume, '--pid', str(process.pid)], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case', choices=['netio', 'fragment', 'cpu', 'neighbour'])
    parser.add_argument('--net', required=True, choices=['epoll', 'uring'])
    parser.add_argument('--binary', required=True, type=Path)
    parser.add_argument('--oracle', type=Path)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--port', required=True, type=int)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--strict', type=int, choices=[0, 1], default=0)
    parser.add_argument('--databases', type=int, choices=[1, 16], default=1)
    a = parser.parse_args()
    if a.case == 'fragment' and not a.oracle:
        parser.error('fragment requires --oracle')
    if a.output.exists():
        parser.error('use a fresh case directory')
    run(a)
