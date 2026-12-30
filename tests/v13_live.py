"""Runner shared by the v13w1wait live suites (v13_{close,boundary,waiters}_live.py).

A group is one fresh server and a list of cases. Every group runs under both IO engines. Each failure
becomes one row, and a case that never answers fails after a minute instead of hanging the run.
"""
import argparse
import copy
from pathlib import Path
import threading
import time

from _lib import Conn
from persistfix2 import boot


class Server:
    def __init__(self, args, process, admin, directory):
        self.args, self.process, self.admin, self.directory = args, process, admin, directory

    def conn(self, timeout=20):
        return Conn('127.0.0.1', self.args.port, timeout=timeout)


def stops_server(case):
    """Marks a case that ends its server. It has to be the last one of its group."""
    case.stops_server = True
    return case


def turns(srv, script, seconds):
    """Loop turns of `script` (KEYS[1], ARGV[1] turns, ARGV[2]) for about this long. A script's own
    clock stands still, so the loop is measured from here."""
    begun = time.monotonic()
    assert srv.conn().must('EVAL', script, 1, 'turns', 20_000_000, 'x') == b'x'
    return int(20_000_000 * seconds / (time.monotonic() - begun))


def run_group(args, engine, group, cases, extra, setup, failures):
    leg = copy.copy(args)
    leg.engine, leg.mode, leg.oracle = engine, '1s', None
    name = f'{engine}-{group}'
    # A Unix socket path has to stay short: pass an --output below the worktree.
    extra = extra + ['--unixsocket', str((args.output / name / 'data' / 'sock').resolve())]
    with boot(leg, name, extra) as (process, admin, _):
        server = Server(leg, process, admin, args.output / name)
        if setup:
            setup(server)
        for case in cases:
            begun = time.monotonic()
            result = []

            def body():
                try:
                    case(server)
                    result.append(None)
                except Exception as error:  # noqa: BLE001 - every failure becomes one row
                    result.append(f'{type(error).__name__}: {error}')

            worker = threading.Thread(target=body, daemon=True)
            worker.start()
            worker.join(60)
            error = result[0] if result else 'no answer within 60 s'
            print(f'{"FAIL" if error else "PASS"} {engine:5} {group:6} {case.__name__:24} '
                  f'{time.monotonic() - begun:5.1f} s' + (f'  {error}' if error else ''), flush=True)
            if error:
                failures.append((engine, case.__name__))
            if process.poll() is not None and not getattr(case, 'stops_server', False):
                failures.append((engine, group))
                print(f'FAIL {engine:5} server exited {process.returncode} during {case.__name__}',
                      flush=True)
                return


def main(name, doc, groups):
    """`groups(args)` returns (group, cases, server options, setup or None) rows."""
    p = argparse.ArgumentParser(description=doc, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--engine', choices=['uring', 'epoll'])
    p.add_argument('--only', help='run the cases whose name contains this')
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    failures = []
    rows = groups(args)
    for engine in [args.engine] if args.engine else ['uring', 'epoll']:
        for group, cases, extra, setup in rows:
            chosen = [c for c in cases if not args.only or args.only in c.__name__]
            if chosen:
                run_group(args, engine, group, chosen, extra, setup, failures)
    print(f'{name}: {"FAIL " + str(len(failures)) if failures else "PASS"}')
    return bool(failures)
