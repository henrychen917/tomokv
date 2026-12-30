#!/usr/bin/env python3
"""Manual FIXREDIS.md regression for a fresh DEBUG-enabled fused server.

Use eight workers, --shards 16 --atomic 1 --read-local 0 --key-lb 0 --client-lb 0.
A foreign read can miss a guard above the safe watermark. MSETNX now tests
the latest value under key claims and must refuse either writer's guard.
Also prove success without the guard and invisibility after installation
and abandonment.

Run directly against an owned server; this script never starts or stops one.
Every window has a bounded fresh-state arming budget. A missing witness fails.
"""

import json
import select
import sys
import time
from contextlib import ExitStack
import _lib

if len(sys.argv) != 3:
    raise SystemExit("usage: redisgap_atomic.py <host> <port>")
host, port = sys.argv[1], int(sys.argv[2])
admin = _lib.Conn(host, port, timeout=15)

def worker(conn):
    return conn.must('DEBUG', 'IO-THREAD')

def client(clients, wanted):
    conn = _lib.landed(lambda: _lib.Conn(host, port, timeout=15), worker, wanted)
    clients.append(conn)
    return conn

def placement(prefix, block_guard):
    # COMMIT-DELAY stalls one whole worker. Keep INFO on a different one.
    # For a read cut leave both data owners free. For an abandonment block
    # only the guard owner so the other can install before the veto.
    control = worker(admin)
    topo = _lib.topology(admin)
    buckets = {}
    prefix = f'{prefix}:{time.time_ns()}'
    for key, shard, owner in _lib.probe_keys(admin, prefix, topo):
        if owner == control:
            continue
        buckets.setdefault(owner, {}).setdefault(shard, []).append(key)
        if len(buckets) < (2 if block_guard else 3) or len(buckets[owner]) < 2:
            continue
        keys = [k for group in buckets[owner].values() for k in group]
        if block_guard and len(keys) < 3:
            continue
        hold = [group[0] for group in buckets[owner].values()][:2]
        others = [next(iter(groups.values()))[0] for tid, groups in buckets.items() if tid != owner]
        guard = next(k for k in keys if k not in hold) if block_guard else others[1]
        geometry = _lib.shards_of(admin, [guard, others[0]] + hold)
        (_, a), (_, b), (s, h), (t, h2) = geometry
        assert a != b and s != t and h == h2 and h != b and (h == a) == block_guard, geometry
        assert control not in (a, b, h), geometry
        return [guard, others[0]], hold, geometry
    raise AssertionError('no independent workers for the guard, candidate and commit delay')

def release(clients, *commands):
    # Attempt every disarm and close even if one cleanup command fails.
    with ExitStack() as cleanup:
        for client in clients:
            cleanup.callback(client.close)
        for command in commands:
            cleanup.callback(admin.must, 'DEBUG', *command)

def stats():
    return {k: int(v) for k, v in _lib.info(admin, 'stats').items()
            if k.startswith('atomic_') or k == 'evicted_keys'}

def drain():
    deadline = time.monotonic() + 8
    while True:
        s = stats()
        if s['atomic_inflight'] == 0 and s['atomic_pending_entries'] == 0:
            return s
        assert time.monotonic() < deadline, ('did not drain', s)
        time.sleep(.01)

def installed_abort():
    for trial in range(4):
        clients = []
        row = {'trial': trial, 'case': 'installed-aborted'}
        try:
            before = drain()
            (guard, candidate), hold, geometry = placement('audit-abort', block_guard=True)
            row['geometry'] = geometry
            holder = client(clients, geometry[2][1])
            writer = client(clients, geometry[1][1])
            foreign = client(clients, geometry[1][1])
            assert writer.must('SET', guard, 'guard') == b'OK'
            admin.must('DEBUG', 'ATOMIC-COMMIT-DELAY', 1000000)
            holder.send('MSET', hold[0], 'holder', hold[1], 'holder')
            time.sleep(.03)
            held = stats()
            if held['atomic_pending_entries'] != 2:
                row.update(outcome='clean-miss', reason='holder did not install')
                print('ATOMIC_ABORT ' + json.dumps(row), flush=True)
                continue
            value = b'abandoned:' + b'x' * 512
            writer.raw(_lib.encode('MSETNX', candidate, value, guard, value) +
                       _lib.encode('MGET', guard, candidate))
            deadline = time.monotonic() + .5
            while True:
                installed = stats()
                if installed['atomic_pending_entries'] >= 3:
                    break
                if time.monotonic() >= deadline:
                    break
                time.sleep(.001)
            row['pending_before'] = held['atomic_pending_entries']
            row['pending_installed'] = installed['atomic_pending_entries']
            if installed['atomic_pending_entries'] < 3:
                row['outcome'] = 'clean-miss'
                print('ATOMIC_ABORT ' + json.dumps(row), flush=True)
                continue
            assert not select.select([writer.sock], [], [], 0)[0], 'writer finished before candidate witness'
            assert foreign.must('GET', candidate) is None, 'foreign read exposed undecided candidate'
            excluded = stats()
            row['foreign_excluded_delta'] = (excluded['atomic_tripwire_excluded_conn_mismatch'] -
                                             installed['atomic_tripwire_excluded_conn_mismatch'])
            assert row['foreign_excluded_delta'] > 0, ('foreign read did not skip installed candidate', row)
            admin.must('DEBUG', 'ATOMIC-COMMIT-DELAY', 0)
            assert holder.read() == b'OK'
            verdict, values = writer.read(), writer.read()
            final = foreign.must('MGET', guard, candidate)
            row.update(reply=verdict,
                       values=[None if v is None else v[:32].decode() for v in values],
                       final=[None if v is None else v[:32].decode() for v in final],
                       outcome='witnessed')
            print('ATOMIC_ABORT ' + json.dumps(row), flush=True)
            assert verdict == 0 and values == [b'guard', None] and final == values, row
            return row
        finally:
            release(clients, ('ATOMIC-COMMIT-DELAY', 0))
    raise AssertionError('installed-aborted candidate window never witnessed')

try:
    server = _lib.info(admin, 'server')
    assert server['thread_mode'] == '1s' and server['shards'] == '16', server
    for field in ('fused_threads', 'client_threads', 'owner_threads'):
        assert server[field] == '8', (field, server[field])
    assert admin.must('CONFIG', 'GET', 'maxmemory') == [b'maxmemory', b'0']
    assert admin.must('CONFIG', 'GET', 'maxmemory-policy') == [b'maxmemory-policy', b'noeviction']
    admin.must('CONFIG', 'SET', 'atomic', 1)
    admin.must('DEBUG', 'TRIPWIRE', 'ARM')
    rows = []
    for own_guard in (False, True):
        witnessed = False
        for trial in range(4):
            clients = []
            started = time.monotonic()
            row = {'own_guard': own_guard, 'trial': trial}
            try:
                before = drain()
                keys, hold, geometry = placement('audit-cut', block_guard=False)
                row['geometry'] = geometry
                reader = client(clients, worker(admin))
                holder = client(clients, geometry[2][1])
                writer = client(clients, geometry[0][1])
                busy = {worker(admin), *(owner for _, owner in geometry)}
                witness = client(clients, lambda tid: tid not in busy)
                # The first fan-out on a fresh connection records all writes
                # already drawn. Start that history before the delayed ticket.
                for conn in (writer, witness):
                    assert conn.must('MGET', *keys) == [None, None]
                admin.must('DEBUG', 'ATOMIC-FANOUT-DEFER', 4000000)
                reader.raw(_lib.encode('MGET', *keys) + _lib.encode('PING'))
                time.sleep(.03)
                if select.select([reader.sock], [], [], 0)[0]:
                    row.update(outcome='clean-miss', reason='head read did not hold')
                    print('ATOMIC_CUT ' + json.dumps(row), flush=True)
                    continue
                assert admin.must('DEL', *keys) == 0
                # GET explicitly attempts owner-side promotion. Both tombstones must survive it,
                # witnessed while the delayed snapshot still has no reply.
                assert admin.must('GET', keys[0]) is None
                assert admin.must('GET', keys[1]) is None
                pinned = stats()
                if (pinned['atomic_pending_entries'] < 2 or
                        select.select([reader.sock], [], [], 0)[0]):
                    row.update(outcome='clean-miss', reason='old cut did not retain DEL')
                    print('ATOMIC_CUT ' + json.dumps(row), flush=True)
                    continue
                # The first snapshot retains its captured deadline.
                admin.must('DEBUG', 'ATOMIC-FANOUT-DEFER', 0)
                admin.must('DEBUG', 'ATOMIC-COMMIT-DELAY', 1000000)
                windows = pinned['atomic_commit_windows']
                holder.send('MSET', hold[0], 'holder', hold[1], 'holder')
                time.sleep(.03)
                target = writer if own_guard else admin
                t = time.monotonic()
                assert target.must('SET', keys[0], 'guard') == b'OK'
                row['guard_set_seconds'] = time.monotonic() - t
                # Only the read takes a finite cut. The write checks the
                # guard under claims even when that cut cannot see it yet.
                cut = witness.must('MGET', *keys)
                guarded = stats()
                row['windows_delta'] = guarded['atomic_commit_windows'] - windows
                row['commit_holds_delta'] = guarded['atomic_commit_holds'] - pinned['atomic_commit_holds']
                row['pinned_before_holder'] = pinned['atomic_pending_entries']
                row['guarded_pending'] = guarded['atomic_pending_entries']
                if not row['windows_delta'] or not row['commit_holds_delta']:
                    row['outcome'] = 'clean-miss'
                    print('ATOMIC_CUT ' + json.dumps(row), flush=True)
                    continue
                assert cut == [None, None], (row, cut)
                value = b'candidate:' + b'x' * 512
                writer.raw(_lib.encode('MSETNX', keys[0], value, keys[1], value) +
                           _lib.encode('MGET', *keys))
                verdict, values = writer.read(), writer.read()
                assert target.must('GET', keys[0]) == b'guard'
                assert holder.read() == b'OK'
                assert reader.read() == [None, None]
                assert reader.read() == b'PONG'
                final = admin.must('MGET', *keys)
                after = stats()
                row.update(reply=verdict, values=[None if v is None else v[:32].decode() for v in values],
                           final=[None if v is None else v[:32].decode() for v in final],
                           evicted_delta=after['evicted_keys']-before['evicted_keys'])
                assert row['evicted_delta'] == 0, row
                assert verdict == 0 and values == [b'guard', None] and final == values, row
                # Refusing every MSETNX would also pass the two guarded cases.
                admin.must('DEBUG', 'ATOMIC-COMMIT-DELAY', 0)
                assert writer.must('DEL', keys[0]) == 1
                assert writer.must('MSETNX', keys[0], value, keys[1], value) == 1
                assert writer.must('MGET', *keys) == [value, value] == admin.must('MGET', *keys)
                row['outcome'] = 'witnessed'
                row['seconds'] = time.monotonic() - started
                rows.append(row)
                print('ATOMIC_CUT ' + json.dumps(row), flush=True)
                print('ATOMIC_TRIPWIRE ' + admin.must('DEBUG', 'TRIPWIRE').decode(), flush=True)
                witnessed = True
                break
            finally:
                release(clients, ('ATOMIC-COMMIT-DELAY', 0), ('ATOMIC-FANOUT-DEFER', 0))
        assert witnessed, ('cut window never witnessed', own_guard)
    installed_abort()
    print('ATOMIC_CUT PASS foreign cut, both guard rejections, unguarded commit, installed-aborted invisibility', flush=True)
finally:
    release([admin], ('TRIPWIRE', 'DISARM'))
