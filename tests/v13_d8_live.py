#!/usr/bin/env python3
"""D8 card, live half: what a cross-owner DEL or UNLINK answers beside other writers of its keys.

  python3 tests/v13_d8_live.py --binary build/tomokv --cores 0-7 --port 21200 --output DIR

Every pair has its two keys on different workers. Replies are compared with what the round created:
  deletes  both keys exist, then four connections delete them in opposite orders with repeated keys.
           Exactly one of the four removes the pair.
  mixed    two MSETNX beside two deletes. Keys created = keys reported removed + keys still there.
  plain    the same beside a SETNX of each key, a plain write that must wait for the claimed ones.
  reads    strict engine, reads on their owner: single GETs until the scheduler's cost sample has
           run about ten times inside one (once in 32,768 on average).
Both orderings, with read-local and reorder off and on. Owned processes, closed loop, no load.
"""
import argparse
import atexit
from pathlib import Path

from _lib import Conn, encode, info, owner_buckets, topology
from v13_writer_live import Server, armed, check, failures

PAIRS, ROUNDS, READERS, READS = 16, 300, 16, 320000
DELETES = [lambda a, b: ('DEL', a, b), lambda a, b: ('DEL', b, a, b),
           lambda a, b: ('UNLINK', a, b, a), lambda a, b: ('UNLINK', b, a)]


def ask(conns, commands):
    """Send one pipeline per connection before reading any reply. Returns replies[conn][pair]."""
    for conn, row in zip(conns, commands):
        conn.raw(b''.join(encode(*command) for command in row))
    return [[conn.read() for _ in row] for conn, row in zip(conns, commands)]


def deletes(conns, pairs):
    wrong = []
    for _ in range(ROUNDS):
        ask(conns[:1], [[('MSET', a, '1', b, '1') for a, b in pairs]])
        replies = ask(conns, [[verb(a, b) for a, b in pairs] for verb in DELETES])
        wrong += [one for one in zip(*replies) if sorted(one) != [0, 0, 0, 2]]
    return wrong


def mixed(conns, pairs, single=()):
    wrong = []
    for _ in range(ROUNDS):
        nx = [('MSETNX', a, '1', b, '1') for a, b in pairs]
        gone = [[verb(a, b) for a, b in pairs] for verb in DELETES[1:3]]
        first, one, second, two, *alone = ask(conns, [nx, gone[0], nx, gone[1], *single])
        left = ask(conns[:1], [[('EXISTS', a, b) for a, b in pairs]])[0]
        ask(conns[:1], [[('DEL', a, b) for a, b in pairs]])
        added = [sum(alone[0][2 * i:2 * i + 2]) if alone else 0 for i in range(len(pairs))]
        rows = zip(first, second, added, one, two, left)
        wrong += [row for row in rows if 2 * (row[0] + row[1]) + row[2] != sum(row[3:])]
    return wrong


def plain(conns, pairs):
    return mixed(conns, pairs, [[('SETNX', key, '2') for pair in pairs for key in pair]])


def case(args, strict, armed_reads):
    name = f'strict={strict} read-local+reorder={armed_reads}'
    directory = args.output / f'strict{strict}-{armed_reads}'
    directory.mkdir(parents=True)
    server = Server(args, directory, 'server', strict, 'epoll' if armed_reads else 'uring',
                    ['--atomic', '1', '--read-local', str(armed_reads), '--reorder',
                     str(armed_reads), '--key-lb', '0', '--client-lb', '0',
                     '--enable-debug-command', 'yes'])
    atexit.register(lambda: server.process.poll() is None and server.process.kill())
    try:
        buckets = owner_buckets(server.conn, 'd8', want_owners=2, per_owner=PAIRS,
                                topo=topology(server.conn))
        left, right = [keys for keys in buckets.values() if len(keys) >= PAIRS][:2]
        pairs = list(zip(left, right))[:PAIRS]
        conns = [Conn('127.0.0.1', args.port, timeout=30) for _ in range(5)]
        for row in (deletes, mixed, plain):
            wrong = row(conns, pairs)
            check(not wrong, f'{name}: {row.__name__}, {ROUNDS * PAIRS} contests, '
                             f'{len(wrong)} wrong {wrong[:3]}')
        stats = info(server.conn, 'stats')
        check(stats['atomic_txn_order_violations'] == '0', f'{name}: no order violation')
        print('  ' + ' '.join(f'{field}={stats[field]}' for field in (
            'atomic_txn_place_waits', 'atomic_group_wounds', 'atomic_group_retries',
            'atomic_txn_writer_waits')), flush=True)
        if strict and not armed_reads:
            readers = [Conn('127.0.0.1', args.port, timeout=30) for _ in range(READERS)]
            for _ in range(READS // READERS):
                ask(readers, [[('GET', pairs[0][0])]] * READERS)
            check(True, f'{name}: {READS} single reads')
        check(server.stop() == 0, f'{name}: clean stop')
    except (EOFError, ConnectionError) as error:
        tail = (directory / 'server.log').read_text(errors='replace').strip().splitlines()[-1:]
        check(False, f'{name}: the server died, {type(error).__name__}, {tail}')


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--cores', default='0-7')
    parser.add_argument('--port', type=int, default=21200)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.binary = args.binary.resolve()
    args.output = args.output.resolve()
    armed(not args.output.exists(), f'{args.output} exists')
    for strict in (0, 1):
        for armed_reads in (0, 1):
            case(args, strict, armed_reads)
    raise SystemExit(1 if failures else 0)


if __name__ == '__main__':
    main()
