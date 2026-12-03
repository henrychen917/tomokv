#!/usr/bin/env python3
"""Owned loopback placement, TLS, CONFIG/FLIP and NAPI registration checks.

No load/rate measurement. Normal server CPUs 0-7 and client CPUs 0-15; split 48:16 uses 0-63.
Ports 25500-25999.
Each accepted TCP connection must increment exactly one placement bucket. The
on arm must select the client's SYN CPU, a same-L3 fallback, or kernel hash if
that L3 has no IO. A missing/failed selector or NAPI registration is a failure.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import socket
import subprocess
import time
from types import SimpleNamespace

from _iofix import Listener, emit, info
from _lib import Conn, RespError
from tls import generate, context


@contextlib.contextmanager
def pinned(cpu):
    old = os.sched_getaffinity(0)
    os.sched_setaffinity(0, {cpu})
    try:
        yield
    finally:
        os.sched_setaffinity(0, old)


def snapshot(admin):
    fields = info(admin, 'napi')
    rows = {}
    for key, value in fields.items():
        if key.startswith(b'net_napi_thread_'):
            rows[int(key.rsplit(b'_', 1)[1])] = {
                k: int(v) for k, v in (pair.split('=') for pair in value.decode().split(','))}
    assert rows, ('missing NAPI telemetry', fields)
    return fields, rows


def l3(cpu):
    root = Path(f'/sys/devices/system/cpu/cpu{cpu}/cache')
    for cache in root.glob('index*'):
        if (cache / 'level').read_text().strip() == '3':
            return (cache / 'shared_cpu_list').read_text().strip()
    return None


def connect(port, cpu, tls_context=None):
    with pinned(cpu):
        if tls_context is None:
            return Conn('127.0.0.1', port, timeout=10)
        raw = socket.create_connection(('127.0.0.1', port), timeout=10)
        try:
            sock = tls_context.wrap_socket(raw, server_hostname='localhost')
        except BaseException:
            raw.close()
            raise
        conn = Conn.__new__(Conn)
        conn.sock, conn.file = sock, sock.makefile('rb', buffering=4096)
        conn._read_deadline = None
        return conn


def placement(admin, port, cpu, enabled, tls_context=None):
    _, before = snapshot(admin)
    with pinned(cpu), contextlib.closing(connect(port, cpu, tls_context)) as conn:
        owner = conn.cmd('DEBUG', 'IO-THREAD')
        assert isinstance(owner, int), owner
        assert conn.cmd('PING') == b'PONG'
        _, after = snapshot(admin)
        active = {tid: row['cpu'] for tid, row in after.items() if row['active']}
        assert owner in active, (owner, active)
        owner_cpu = active[owner]
        if enabled:
            if cpu in active.values():
                assert cpu == owner_cpu, ('wrong exact CPU', cpu, owner, active)
            elif any(l3(peer) == l3(cpu) for peer in active.values()) and l3(cpu) is not None:
                assert l3(owner_cpu) == l3(cpu), ('wrong L3 fallback', cpu, owner, active)
        category = ('placed_same_cpu' if cpu == owner_cpu else
                    'placed_same_l3' if l3(cpu) is not None and l3(cpu) == l3(owner_cpu)
                    else 'placed_other')
        differences = {key: sum(row[key] - before[tid][key] for tid, row in after.items())
                       for key in ('placed_same_cpu', 'placed_same_l3', 'placed_other')}
        assert differences[category] == 1 and sum(differences.values()) == 1, (
            'accept accounting mismatch', category, differences, cpu, owner)
        assert after[owner]['last_incoming_cpu'] == cpu, ('loopback SYN CPU mismatch', cpu, after[owner])
        assert after[owner]['incoming_cpu_errors'] == 0 and after[owner]['incoming_napi_errors'] == 0
        return dict(client_cpu=cpu, owner=owner, owner_cpu=owner_cpu, category=category,
                    tls=bool(tls_context), napi_id=after[owner]['last_napi_id'])


def cohort(admin, port, enabled, tls_port, tls_context):
    results = []
    for cpu in (0, 1, 3, 5, 6, 7, 8, 15):
        results.append(placement(admin, port, cpu, enabled))
    for cpu in (0, 3, 6, 8):
        results.append(placement(admin, tls_port, cpu, enabled, tls_context))
    return results


def leg(args, engine, mode, incoming, usecs, prefer, reorder=0, databases=16):
    name = f'{mode}-{engine}-cpu{incoming}-us{usecs}-prefer{prefer}-r{reorder}-db{databases}'
    output = args.output / name
    output.mkdir(parents=True, exist_ok=False)
    settings = SimpleNamespace(binary=args.binary, port=args.port, cores='0-7', ratio='6:2',
                               mode=mode, net_io=engine, output=output)
    certs = args.output / 'certs'
    extra = ['--net-incoming-cpu', str(incoming), '--net-busy-poll-us', str(usecs),
             '--net-prefer-busy-poll', str(prefer), '--reorder', str(reorder),
             '--databases', str(databases), '--tls-port', str(args.port + 1),
             '--tls-cert-file', str(certs / 'server.crt'),
             '--tls-key-file', str(certs / 'server.key'), '--tls-ca-cert-file', str(certs / 'ca.crt')]
    result = dict(leg=name, phases={})
    with Listener(settings, 'server', extra=extra) as server, pinned(0):
        admin = server.connect()
        tls_context = context(str(certs), client='good')
        fields, rows = snapshot(admin)
        for tid, row in rows.items():
            assert row['busy_poll_us'] == usecs and row['prefer_busy_poll'] == prefer
            assert row['registered'] == int(usecs != 0), ('registration failed', tid, row)
            assert row['errno'] == 0, ('registration errno', tid, row)
        assert int(fields[b'net_incoming_cpu_selector_failures']) == 0, fields
        assert (int(fields[b'net_incoming_cpu_selector_updates']) > 0) == bool(incoming), fields
        for key, value in [('net-incoming-cpu', incoming), ('net-busy-poll-us', usecs),
                           ('net-prefer-busy-poll', prefer)]:
            assert admin.cmd('CONFIG', 'GET', key) == [key.encode(), str(value).encode()]
            assert isinstance(admin.cmd('CONFIG', 'SET', key, value), RespError)
        result['phases']['boot'] = cohort(admin, args.port, incoming, args.port + 1, tls_context)
        port = args.port
        if incoming:
            if mode == '2s':
                # 7 creates a listener on former executor CPU 6; later
                # contractions retain that descriptor under a different owner.
                for count in (4, 7, 6, 2, 6):
                    reply = admin.cmd('FLIP', count, 8 - count)
                    assert reply == b'OK', (count, reply, info(admin, 'stats'))
                    _, changed = snapshot(admin)
                    assert sum(row['active'] for row in changed.values()) == count
                    result['phases'][f'flip-{len(result["phases"])}-{count}'] = cohort(
                        admin, port, True, args.port + 1, tls_context)
            # Port change also replaces TLS listeners on the SAME endpoint:
            # exercise kernel last-socket swaps with old + new sockets present.
            for target in (args.port + 2, args.port):
                assert admin.cmd('CONFIG', 'SET', 'port', target) == b'OK'
                port = target
                result['phases'][f'rebind-{target}'] = cohort(admin, port, True, args.port + 1, tls_context)
            with socket.socket() as blocker:
                blocker.bind(('127.0.0.1', args.port + 3))
                blocker.listen(1)
                reply = admin.cmd('CONFIG', 'SET', 'port', args.port + 3)
                assert isinstance(reply, RespError), reply
            result['phases']['rebind-refused'] = cohort(admin, port, True, args.port + 1, tls_context)
            assert admin.cmd('CONFIG', 'SET', 'port', 0) == b'OK'
            assert admin.cmd('CONFIG', 'SET', 'port', args.port) == b'OK'
            result['phases']['port-reenabled'] = cohort(admin, port, True, args.port + 1, tls_context)
        final_fields, final_rows = snapshot(admin)
        assert int(final_fields[b'net_incoming_cpu_selector_failures']) == 0, final_fields
        result['final_threads'] = final_rows
        result['selector_updates'] = int(final_fields[b'net_incoming_cpu_selector_updates'])
        result['passed'] = True
    (output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    emit(result='PASS napi', leg=name, phases=len(result['phases']),
         checked_connections=sum(map(len, result['phases'].values())))


def split48(args, engine):
    """Every executor SYN CPU in 48:16 must land on an IO in its L3."""
    assert set(range(64)).issubset(os.sched_getaffinity(0)), '48:16 requires CPUs 0-63'
    name = f'2s-{engine}-48io-16ex-defaults'
    output = args.output / name
    output.mkdir(parents=True, exist_ok=False)
    settings = SimpleNamespace(binary=args.binary, port=args.port, cores='0-63', ratio='48:16',
                               mode='2s', net_io=engine, output=output, boot_defaults=True)
    with Listener(settings, 'server') as server, pinned(0):
        admin = server.connect()
        for key, value in (('wb-policy', 2), ('client-lb', 0), ('net-incoming-cpu', 1),
                           ('net-busy-poll-us', 0), ('net-prefer-busy-poll', 0)):
            assert admin.cmd('CONFIG', 'GET', key) == [key.encode(), str(value).encode()]
        fields, rows = snapshot(admin)
        active = [row['cpu'] for row in rows.values() if row['active']]
        executors = [row['cpu'] for row in rows.values() if not row['active']]
        assert len(active) == 48 and len(executors) == 16, rows
        assert set(active + executors) == set(range(64)), rows
        for cpu in executors:
            assert l3(cpu) is not None and any(l3(peer) == l3(cpu) for peer in active), (
                'fixture must provide a same-L3 IO for every executor', cpu, active)
        checked = [placement(admin, args.port, cpu, True) for cpu in range(64)]
        fallback = [row for row in checked if row['client_cpu'] in executors]
        assert len(fallback) == 16 and all(row['category'] == 'placed_same_l3' for row in fallback), fallback
        assert all(row['category'] == 'placed_same_cpu' for row in checked if row not in fallback)
        final, _ = snapshot(admin)
        assert int(final[b'net_incoming_cpu_selector_failures']) == 0, final
        assert int(final[b'net_incoming_cpu_selector_updates']) > 0, final
        result = dict(leg=name, passed=True, io_cpus=active, executor_cpus=executors,
                      checked_connections=checked, fallback_connections=len(fallback))
    (output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    emit(result='PASS napi split 48:16', leg=name, checked_connections=64, same_l3_fallbacks=16)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', required=True, type=Path)
    parser.add_argument('--port', required=True, type=int)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--split48-only', action='store_true', help='run only the 64-core split fallback check')
    parser.add_argument('--engine', choices=('uring', 'epoll', 'all'), default='all')
    parser.add_argument('--mode', choices=('1s', '2s', 'all'), default='all')
    args = parser.parse_args()
    assert 25500 <= args.port <= 25996
    assert set(range(16)).issubset(os.sched_getaffinity(0))
    args.output = args.output.resolve()
    assert args.output.is_relative_to(Path('build').resolve()), 'data must be under build/'
    args.output.mkdir(parents=True, exist_ok=True)
    if args.split48_only:
        for engine in ('uring', 'epoll') if args.engine == 'all' else (args.engine,):
            split48(args, engine)
        return
    generate(str(args.output / 'certs'))
    for engine in ('uring', 'epoll') if args.engine == 'all' else (args.engine,):
        for mode in ('1s', '2s') if args.mode == 'all' else (args.mode,):
            for incoming, usecs, prefer in ((0, 0, 0), (1, 50, 0), (1, 50, 1), (0, 50, 1), (1, 0, 1)):
                leg(args, engine, mode, incoming, usecs, prefer)
            # The second compiled database runtime and armed R7 dispatch must
            # reach the same accept instrumentation and selector lifecycle.
            leg(args, engine, mode, 1, 50, 1, reorder=int(mode == '1s'), databases=1)
        if args.mode in ('2s', 'all'):
            split48(args, engine)


if __name__ == '__main__':
    main()
