"""Bounded functional boots. Check actual descriptors, INFO identities and DB continuity."""
import argparse
import errno
import itertools
import json
import os
from pathlib import Path
from unittest.mock import patch

from _gate_process import info, number, require, server


def inventory(pid, directory):
    links = {}
    for fd in Path(f'/proc/{pid}/fd').iterdir():
        try:
            name = os.readlink(fd)
        except FileNotFoundError:
            continue
        if 'io_uring' in name or 'eventpoll' in name:
            links[fd.name] = name
            (directory / f'fd-{fd.name}').write_text((fd.parent.parent / 'fdinfo' / fd.name).read_text())
    return links


def check(row, directory, pid, kind, db, strict, nopin, shards):
    native = kind in ('native', 'reduce')
    backend = 'uring' if native else 'epoll'
    require(row['process_id'] == str(pid) and row['net_io'] == backend and
            number(row, 'shards') == shards and row['thread_mode'] == '1s' and
            (row.get('tomokv_engine') == 'strict') == bool(strict), 'wrong process, engine or geometry')
    workers = number(row, 'fused_threads')
    require(workers == number(row, 'client_threads') == 8 and
            number(row, 'owner_threads') == min(shards, workers), 'worker count')
    require(number(row, 'uring_boot_fallback') == (kind == 'exhaust') and
            number(row, 'uring_boot_errno') == (errno.ENOMEM if kind == 'exhaust' else 0) and
            number(row, 'uring_boot_reduced_rings') == (kind == 'reduce'), 'fallback')
    links = inventory(pid, directory)
    rings = {int(k) for k, v in links.items() if 'io_uring' in v}
    epolls = {int(k) for k, v in links.items() if 'eventpoll' in v}
    require(len(rings) == (2 * workers if native else 0), f'live ring count {links}')
    require(len(epolls) == (0 if native else workers), f'epoll count {links}')
    # Each ring has one shutdown poll, plus a distinct database poll in DB16.
    # Kernel fdinfo reports the io_uring opcode (IORING_OP_POLL_ADD = 6).
    for fd in rings:
        raw = (directory / f'fd-{fd}').read_text()
        require(raw.count('  op=6,') == 1 + (db == 16), ('wake subscriptions', fd, raw))
    print('descriptors', directory.name, 'uring', len(rings), 'epoll', len(epolls),
          'db-polls', len(rings) if db == 16 else 0, flush=True)
    expected = {f'uring_ring_{w}_{issuer}' for w in range(workers) for issuer in ('ex', 'io')}
    found = {k for k in row if k.startswith('uring_ring_')}
    require(found == expected, f'INFO ring records {len(found)}/{len(expected)}')
    for worker, issuer in itertools.product(range(workers), ('ex', 'io')):
        f = dict(item.split('=') for item in row[f'uring_ring_{worker}_{issuer}'].split(','))
        owner = issuer == 'ex'
        require(int(f['worker']) == worker and f['issuer'] == issuer and
                int(f['track']) == owner, f)
        require(all(int(f[k]) == native for k in ('reserved', 'consumed', 'enabled')), f)
        if native:
            # worker_ring_entries and owner_ring_entries: from the workers, and from maxclients for the connections
            request = 1 << (workers + 3 - 1).bit_length() if owner else 1024
            actual = request // 2 if kind == 'reduce' and worker == 0 and owner else request
            require(int(f['requested_entries']) == request and int(f['allocated_entries']) == actual, f)
            require(int(f['sq_entries']) == actual and int(f['cq_entries']) == 2 * actual, f)
            require(int(f['taskrun']) == int(f['deferred']) == 1 and
                    f['requested_flags'] == f['effective_flags'], f)
            require(int(f['cpu']) == (-1 if nopin else worker) and
                    (nopin or int(f['owner_cpu']) == worker == int(f['allocation_cpu'])), f)
            require(f['fallback'] == 'none' and int(f['fd']) in rings, f)
            fd = int(f['fd'])
            masks = (directory / f'fd-{fd}').read_text().splitlines()
            for name, expected_size in [('SqMask', actual), ('CqMask', 2 * actual)]:
                mask, = (int(v.split()[1], 16) for v in masks if v.startswith(name + ':'))
                require(mask + 1 == expected_size, (name, mask, expected_size))
            rings.remove(fd)
        else:
            require(f['fallback'] == ('epoll' if kind == 'exhaust' else 'explicit'), f)
    require(not rings, 'unaccounted ring')


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('image', type=Path)
    cli.add_argument('output', type=Path)
    cli.add_argument('--isolate', action='store_true', help='also check with both LB controllers disabled')
    cli.add_argument('--reorder', action='store_true', help='check the regenerated R7 boot path')
    args = cli.parse_args()
    print('controller isolation', args.isolate, 'reorder', args.reorder, flush=True)
    failures = 0
    cases = [('native', False, 16), ('native', True, 1), ('reduce', False, 16),
             ('exhaust', True, 16), ('epoll', False, 16)]
    for (kind, nopin, shards), db, strict in itertools.product(cases, (1, 16), (0, 1)):
        directory = args.output / f'{kind}-s{shards}-db{db}-strict{strict}'
        flags = ['--thread-mode', 'fused', '--shards', shards, '--atomic', 1, '--strict-order', strict,
                 '--net-io', 'epoll' if kind == 'epoll' else 'uring']
        if args.isolate:
            flags.extend(['--key-lb', 0, '--client-lb', 0])
        if args.reorder:
            flags.extend(['--reorder', 1])
        if nopin:
            flags.append('--no-pin')
        fail = dict(reduce='1', exhaust='-1').get(kind, '0')
        if fail != '0': flags.extend(['--enable-debug-command', 'yes'])  # the hook needs it
        try:
            with patch.dict(os.environ, TOMO_TEST_URING_FAIL=fail), \
                    server(args.image, '0-7', 31116, directory, flags, databases=db) as (c, p):
                for knob, expected in [('key-lb', not args.isolate), ('client-lb', not args.isolate),
                                       ('reorder', args.reorder)]:
                    require(c.must('CONFIG', 'GET', knob) == [knob.encode(), str(int(expected)).encode()],
                            ('effective setting', knob))
                require(c.must('SET', 't0', 'value') == b'OK', 'SET')
                if db == 16:
                    require(c.must('SWAPDB', 0, 1) == b'OK' and c.must('GET', 't0') is None, 'swap')
                    require(c.must('SWAPDB', 1, 0) == b'OK', 'swap back')
                require(c.must('GET', 't0') == b'value', 'GET')
                row = info(c, 'SERVER')
                (directory / 'rings.json').write_text(json.dumps(
                    {k: v for k, v in row.items() if k.startswith('uring_')}, indent=2))
                check(row, directory, p.pid, kind, db, strict, nopin, shards)
            print('PASS', directory.name, flush=True)
        except Exception as exc:
            failures += 1
            print('FAIL', directory.name, type(exc).__name__, str(exc)[:600], flush=True)
    print('cases', len(cases) * 4, 'failures', failures)
    return failures != 0


if __name__ == '__main__':
    raise SystemExit(main())
