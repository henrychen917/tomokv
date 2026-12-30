"""C1p: existing correctness suites during forced handoffs, each against a fresh server.

  taskset -c 134-139 python3 tests/v13_c1p_suites.py --binary build/tomokv --port 23320 \
      --cores 128-133 --output build/v13-c1p-suites

Every suite runs twice, first with every shard at home and then with a mover. Only a suite that
passes at home says anything about the moves. Some rows look two keys up by owner, hold one owner
and need it to stay: they cannot be set up while shards move. A row that gives that as its reason is
counted apart ("placed"), and every other failing row fails the suite. txniso gives no reason, so
only its cases without such a lookup run here; tests/txniso.py:63 is the lookup.
"""
import argparse
import copy
from pathlib import Path
import subprocess
import sys

from persistfix2 import boot
import v13_live
from v13_c1p_live import Mover, rows

HERE = Path(__file__).resolve().parent
# name, server options, arguments after host and port
SUITES = [
    ('blocking.py', [], []),
    ('tracking.py', [], []),
    ('notify.py', ['--notify-keyspace-events', 'KEAmn'], ['1']),
    ('multi_exec.py', [], []),
    ('lua_scripting.py', [], []),
    ('pubsub.py', [], []),
    ('ryow.py', [], []),
    ('torture.py', [], []),
    ('torn_mset.py', [], ['6']),
    ('atomic_torn.py', [], ['--release-build']),
    ('atomic_ryow.py', [], ['--no-rate-assertions']),
    ('atomic_hazards.py', [], []),
    ('txniso.py', [], ['--mode', '1s', '--only', 'S1,S2,S3,S4,W1,Z1']),
    ('expireindex.py', ['--shards', '1'], ['--release-build']),
    ('borrow_registry.py', ['--shards', '1', '--zc-min', '128'], ['--release-build']),
    # The planner drains and moves shards at the same time, and the suite insists that it does.
    ('rlcache_churn.py', ['--shards', '64', '--read-local', '1', '--key-lb', '1'], ['20', '48']),
    ('ryow.py', ['--read-local', '1'], []),
    ('atomic_ryow.py', ['--read-local', '1'], ['--no-rate-assertions']),
    ('blocking.py', ['--strict-order', '1'], []),
    ('ryow.py', ['--strict-order', '1'], []),
    ('atomic_torn.py', ['--strict-order', '1'], ['--release-build']),
    ('multi_exec.py', ['--reorder', '1'], []),
]
PLACED = ('placement-moved', 'hold not witnessed', 'lost their cross-owner geometry')


def failing_rows(log):
    rows = [line for line in log.read_text(errors='replace').splitlines() if line.startswith('  FAIL')]
    placed = [line for line in rows if any(word in line for word in PLACED)]
    return len(placed), [line.strip()[:200] for line in rows if line not in placed]


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--engine', choices=['uring', 'epoll'], default='uring')
    p.add_argument('--only', help='run the suites with one of these names, comma separated')
    p.add_argument('--timeout', type=int, default=150)
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    broken = 0
    for number, (suite, extra, words) in enumerate(SUITES):
        if args.only and not any(name in suite for name in args.only.split(',')):
            continue
        results = {}
        for arm in ('home', 'moves'):
            leg = copy.copy(args)
            leg.mode, leg.oracle = '1s', None
            name = f'{number:02}-{suite[:-3]}-{arm}'
            with boot(leg, name, extra) as (process, admin, data):
                log = args.output / f'{name}.txt'
                shards = int(extra[extra.index('--shards') + 1]) if '--shards' in extra else 16
                pause = .01 if '--key-lb' in extra else 0  # leaves the planner a gap between two moves
                mover = Mover(v13_live.Server(leg, process, admin, data), number, shards, pause) \
                    if arm == 'moves' else None
                if mover:
                    mover.thread.start()
                with log.open('wb') as out:
                    try:
                        code = subprocess.run([sys.executable, '-B', str(HERE / suite), '127.0.0.1',
                                               str(args.port), *words], stdout=out,
                                              stderr=subprocess.STDOUT, timeout=args.timeout).returncode
                    except subprocess.TimeoutExpired:
                        code = 'timeout'
                stuck = ''
                if mover:
                    mover.stop = True
                    mover.thread.join(25)
                    stuck = f' MOVER {mover.error}' if mover.error or mover.thread.is_alive() else ''
                dead = process.poll() is not None
                moved = 0 if dead else int(rows(admin).get('handoff_moved', 0))
                results[arm] = (code, moved, dead or bool(stuck), stuck)
        home, moves = results['home'], results['moves']
        placed, others = failing_rows(args.output / f'{number:02}-{suite[:-3]}-moves.txt')
        refused = moves[0] != 0 and not (placed and not others)
        bad = home[0] == 0 and (refused or moves[2] or not moves[1])
        broken += bad
        verdict = 'FAIL' if bad else 'PASS' if home[0] == 0 else 'NOT AT HOME EITHER'
        print(f'{verdict:18} {suite:20} {" ".join(extra):49} home={home[0]} moves={moves[0]} placed={placed} '
              f'moved={moves[1]}{" SERVER GONE" if moves[2] and not moves[3] else ""}{moves[3]}', flush=True)
        for line in others:
            print('    ', line, flush=True)
    print(f'v13_c1p_suites: {"FAIL " + str(broken) if broken else "PASS"}')
    return bool(broken)


if __name__ == '__main__':
    sys.exit(main())
