#!/usr/bin/env python3
"""A save holds one instant, also right behind a refused or an out-of-order write (docs/design/versions.md).

The capture copies the tables. What a refused write installed stays in a table until cleanup takes
it back, and a version that was decided before an older one below it lies on top of what everybody
reads. While a read point is held, cleanup waits, and a save taken then used to write keys that
never existed, and half of an MSET. Each case builds one of the two, saves (snapshot or log
rewrite), starts a second server from the files and compares with what every client could read.
A third case saves while a FLUSHALL waits for the held read."""
import argparse
from pathlib import Path
import sys
import time
import traceback

from authfix import Run, Server
from versions_kept import frame, held_read, spread_keys, stat, wait


def rows(c):
    text = c.cmd('INFO').decode(errors='replace')
    return dict(line.split(':', 1) for line in text.split('\r\n') if ':' in line and not line.startswith('#'))


def hold_read_point(ctl, reader, keys, label):
    """A read that has taken its read point and waits; what later writes replace has to stay."""
    ctl.cmd('MSET', *sum(([k, 'old'] for k in keys), []))
    wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 5)
    ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 1500000)
    answer = held_read(reader, keys, label)
    time.sleep(.1)
    ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0)
    ctl.cmd('MSET', *sum(([k, 'new'] for k in keys), []))
    return answer


def save(run, label, ctl, rewrite):
    ctl.sock.settimeout(20)
    ctl.cmd('BGREWRITEAOF' if rewrite else 'BGSAVE')
    busy, status = (('aof_rewrite_in_progress', 'aof_last_bgrewrite_status') if rewrite else
                    ('rdb_bgsave_in_progress', 'rdb_last_bgsave_status'))
    time.sleep(.05)
    run.check(label + ': the save ends', wait(lambda: rows(ctl)[busy] == '0', 15), True)
    run.check(label + ': and succeeded', rows(ctl)[status], 'ok')


def refused(run, label, server, rewrite):
    with server.client() as ctl, server.client() as reader:
        reader.sock.settimeout(15)
        held = spread_keys(ctl, 'hold', 8)
        shard = {s: k for k, (s, _) in zip(held, ctl.cmd('DEBUG', 'SHARDS', *held))}
        keys, i = {}, 0
        while len(keys) < 8:           # one key on each of the same shards
            key = 'never:%d' % i
            i += 1
            s = ctl.cmd('DEBUG', 'SHARDS', key)[0][0]
            if s in shard:
                keys.setdefault(s, key)
        keys = list(keys.values())
        ctl.cmd('SET', keys[3], 'there')
        answer = hold_read_point(ctl, reader, held, label)
        run.check(label + ': MSETNX is refused', ctl.cmd('MSETNX', *sum(([k, 'x'] for k in keys), [])), 0)
        want = {k: ctl.cmd('GET', k) for k in keys + held}
        save(run, label, ctl, rewrite)
        run.check(label + ': the held read answered from before', answer(),
                  lambda v: v == [b'old'] * 8 or 'strict1' in label and v == [b'new'] * 8)
        return want


def out_of_order(run, label, server, rewrite):
    with server.client() as ctl, server.client() as reader, server.client() as group, server.client() as plain:
        reader.sock.settimeout(15)
        group.sock.settimeout(15)
        keys = spread_keys(ctl, 'order', 8)
        answer = hold_read_point(ctl, reader, keys, label)
        ctl.cmd('DEBUG', 'ATOMIC-COMMIT-HOLD', 1)
        group.sock.sendall(frame('MSET', *sum(([k, 'group'] for k in keys), [])))
        time.sleep(.2)
        run.check(label + ': a plain SET gets the lower ticket', plain.cmd('SET', keys[0], 'plain'), b'OK')
        ctl.cmd('DEBUG', 'ATOMIC-COMMIT-HOLD', 0)
        run.check(label + ': the MSET is decided after it', group.read(), b'OK')
        run.check(label + ': and everybody reads it whole', ctl.cmd('MGET', *keys), [b'group'] * 8)
        save(run, label, ctl, rewrite)
        answer()
        return {k: b'group' for k in keys}


def flushed(run, label, server, rewrite):
    with server.client() as ctl, server.client() as reader, server.client() as c:
        reader.sock.settimeout(15)
        c.sock.settimeout(15)
        keys = spread_keys(ctl, 'flush', 8)
        answer = hold_read_point(ctl, reader, keys, label)
        c.sock.sendall(frame('FLUSHALL') + frame('SET', keys[1], 'after'))
        time.sleep(.05)
        save(run, label, ctl, rewrite)
        run.check(label + ': FLUSHALL and SET are answered', [c.read() for _ in range(2)], [b'OK', b'OK'])
        answer()
        after = {k: (b'after' if k == keys[1] else None) for k in keys}
        # A snapshot alone may lie before the FLUSHALL, between the two or behind both.
        return after if rewrite else [{k: b'new' for k in keys}, {k: None for k in keys}, after]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default='uring-0-16-0,epoll-0-1-0,uring-1-16-0,uring-0-16-1',
                   help='engine-strict-databases-readlocal, comma separated')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    for leg in args.legs.split(','):
        engine, strict, databases, read_local = leg.split('-')
        args.databases = int(databases)
        extra = ['--net-io', engine, '--strict-order', strict, '--read-local', read_local, '--enable-debug-command', 'yes']
        for case in (refused, out_of_order, flushed):
            if strict == '1' and case is out_of_order:
                continue               # there a plain write waits for the undecided group
            for rewrite in (False, True):
                label = f'{engine}-strict{strict}-db{databases}-rl{read_local}-{case.__name__}-{"rewrite" if rewrite else "save"}'
                more = extra + (['--appendonly', 'yes'] if rewrite else [])
                try:
                    with Server(run, label, '1s', extra=more) as server:
                        want = case(run, label, server, rewrite)
                    with Server(run, label + '-again', '1s', extra=more, directory=server.directory) as server:
                        with server.client() as c:
                            states = want if isinstance(want, list) else [want]
                            got = {k: c.cmd('GET', k) for k in states[0]}
                            run.check(label + ': after a restart every key is as it was at one instant', got,
                                      lambda v: v in states)
                            run.check(label + ': and there are no others', c.cmd('DBSIZE', 'NOW'),
                                      sum(v is not None for v in got.values()))
                except Exception:
                    traceback.print_exc()
                    run.check(label + ': completed', False, True)
    failures = run.finish()
    print(f'save_settled: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
