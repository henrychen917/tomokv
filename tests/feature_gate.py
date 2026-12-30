#!/usr/bin/env python3
"""Fused feature witnesses and exact startup refusals for both obsolete option values.

gate.sh invokes --cell once per ledger row. --matrix runs just this tier for development.
No rates are scored. Independent connections carry pipelined work; R7 must show fresh cross-client permutations when armed.
"""
import argparse
from contextlib import ExitStack
import itertools
import json
import os
from pathlib import Path
import sys
import time

from _gate_process import (Conn, cpus, delta, encode, info, install_signals, lb_snapshot,
                           number, pin_driver, require, server, thread_readers)


MODES = ('fused',)
SWITCHES = ('read-local', 'client-lb', 'reorder')
MATRIX = [f'1s-{r}-{c}-{q}-{negative}'
          for r, c, q, negative in itertools.product((0, 1), repeat=4)]
TOPOLOGY = ('fused-home-max-nopin',)
CELLS = MATRIX + list(TOPOLOGY)
REFUSAL = ["unknown argument '--flip-auto' (see --help)",
           '\'flip-auto\' ended with TomoKV 1.2. Remove it, see "Upgrading to 1.3" in the configuration guide.']


def refuses_boot(cell):
    return cell in MATRIX and cell.endswith('-1')


def config(cell, cpu_list, shards=256):
    if cell in MATRIX:
        r, c, q, _ = map(int, cell.split('-')[1:])
        knobs = {'thread-mode': 'fused', 'shards': 16, 'read-local': r, 'client-lb': c,
                 'reorder': q, 'atomic': r ^ c, 'key-lb': q}
    else:
        require(cell in TOPOLOGY and shards in (1, -1, 256), 'unknown topology')
        selected = list(reversed(cpus(cpu_list)))
        require(len(selected) >= 4, 'topology requires at least four workers')
        labels = ['ifid' if i < len(selected)//2 else 'ex' for i in range(len(selected))]
        knobs = {'thread-mode': 'fused', 'read-local': 1, 'reorder': 0, 'atomic': 1,
                 'key-lb': 0, 'client-lb': 0, 'shards': shards,
                 'place': ','.join(f'{role}@{cpu}' for role, cpu in zip(labels, selected))}
        if shards > 0:
            knobs['shard-home'] = ','.join(f'{sid}:{len(selected)-1-sid % len(selected)}'
                                          for sid in range(shards))
    args = [part for k, v in knobs.items() for part in (f'--{k}', str(v))]
    if cell in TOPOLOGY:
        args += ['--no-pin']
    return knobs, args



def inventory(cpu_list):
    require(len(MATRIX) == 16 and len(set(MATRIX)) == 16, 'feature pairs incomplete')
    values = {}
    for cell, shards in [*((cell, 16) for cell in MATRIX), *((TOPOLOGY[0], n) for n in (1, -1, 256))]:
        knobs, argv = config(cell, cpu_list, shards)
        for key, value in knobs.items():
            values.setdefault(key, set()).add(value)
        require(all(f'--{key}' in argv for key in ('thread-mode', *SWITCHES,
                                                  'atomic', 'key-lb', 'client-lb')),
                f'{cell}: inherited a feature default')
    for key in (*SWITCHES, 'atomic', 'key-lb', 'client-lb'):
        require(values[key] == {0, 1}, f'{key} no longer covers both values')
    require(values['thread-mode'] == set(MODES), 'thread-mode coverage')
    require(values['shards'] == {-1, 1, 16, 256}, 'shards grammar/boundary coverage')
    require(all(key in values for key in ('place', 'shard-home')), 'topology coverage')
    require('--no-pin' in config(TOPOLOGY[0], cpu_list)[1], 'no-pin coverage')


def check_config(row, knobs, cell, server_cpus):
    for key in ('thread-mode', *SWITCHES, 'atomic', 'key-lb', 'client-lb'):
        field = key.replace('-', '_')
        expected = '1s' if key == 'thread-mode' else knobs[key]
        require(row.get(field) == str(expected),
                f'{key} requested {knobs[key]} but effective {field}={row.get(field)!r}')
    nshards = knobs['shards']
    if nshards == -1:
        nshards = min(8 * len(cpus(server_cpus)), 256)
    require(number(row, 'shards') == nshards, '--shards was not applied')
    if 'shard-home' in knobs:
        require(row.get('shard_home') == knobs['shard-home'], '--shard-home was not applied')
        require(row.get('shard_owners') == knobs['shard-home'], 'live owners differ from explicit homes')
    if 'place' in knobs:
        expected = ','.join(f'{tid}:{entry.split("@")[1]}'
                            for tid, entry in enumerate(knobs['place'].split(',')))
        require(row.get('thread_cpus') == expected, '--place was not applied')
    require(number(row, 'pin_threads') == int(cell != 'fused-home-max-nopin'), '--no-pin effective state')
    observed = {int(pair.split(':')[1]) for pair in row['thread_cpus'].split(',')}
    require(observed == set(cpus(server_cpus)), 'worker placement differs from assigned CPUs')
    require(number(row, 'fused_threads') == len(observed), 'wrong fused worker count')
    require(not any('flip' in k.lower() for k in row), 'retired INFO field')
    readers = thread_readers(row)
    if knobs['read-local']:
        require(set(readers) == set(range(len(observed))) and
                number(row, 'read_local_active_threads') == len(observed) and
                all(t['role'] == 'unified' and t['active'] == '1' for t in readers.values()),
                f'incomplete fused reader inventory: {readers}')
    else:
        require(not readers and 'read_local_active_threads' not in row, 'inactive reader inventory')


def check_readers(before, after, enabled):
    b, a = thread_readers(before), thread_readers(after)
    require(set(a) == set(b), 'read-local thread inventory changed')
    if not enabled:
        require('read_local_active_threads' not in after and not a,
                'read-local off allocated/armed reader reporting state')
        for key in ('read_local_hits', 'read_local_mget_local_hits', 'read_local_arms',
                    'read_local_write_ring_sidecars', 'read_local_write_ring_records'):
            require(number(after, key) == 0, f'read-local off fired/allocated {key}')
        return
    active = number(after, 'read_local_active_threads')
    require(active > 0 and a, 'no active reader threads')
    require(active == sum(int(t['active']) for t in a.values()), 'active reader count disagrees')
    for tid, t in a.items():
        was = b[tid]
        require(was['role'] == t['role'] == 'unified' and was['active'] == t['active'] == '1',
                f'thread {tid}: role/reader mismatch {was} -> {t}')
        for key in ('hits_total', 'mget_hits_total'):
            require(int(t[key]) > int(was[key]), f'active reader {tid} did not accumulate {key}')


def check_reorder(before, after, enabled, nthreads):
    # Current boots must honor the request. Only ABBA reads archived builds
    # where a retirement marker could override it.
    for row in (before, after):
        require(row.get('reorder') == str(enabled), 'wrong effective reorder mode')
        require(row.get('schedule_stats_threads') == (str(nthreads) if enabled else None),
                'schedule counters disagree with active mechanisms')
        if not enabled:
            require(not any(key.startswith('reorder_') for key in row), 'disabled reorder exposed counters')
    if enabled:
        for field in ('reorder_batches', 'reorder_multi_client_runs', 'reorder_permuted_runs'):
            require(delta(before, after, field) > 0, f'R7 witness {field} did not advance')
        require(0 < number(after, 'reorder_max_batch') <= 128, 'reorder batch bound')


def check_activity(before, after, knobs, nthreads, cross_owner):
    check_readers(before, after, knobs['read-local'])
    require(all(name not in after for name in ('overlap', 'overlap_enabled', 'overlap_schedule',
                                               'overlap_passes', 'overlap_interleaved_passes')),
            'retired overlap INFO field is visible')
    check_reorder(before, after, knobs['reorder'], nthreads)
    if cross_owner:
        require((delta(before, after, 'atomic_groups') > 0) if knobs['atomic']
                else number(after, 'atomic_groups') == 0, 'atomic groups did not match knob')
    if knobs['key-lb'] or knobs['client-lb']:
        require(delta(before, after, 'tomokv_keylb_ticks') > 0, 'LB controller did not tick')
    else:
        require(number(after, 'tomokv_keylb_ticks') == 0, 'LB off still ticks')
    if not knobs['key-lb']:
        require(number(after, 'tomokv_keylb_bucket_moves') == 0, 'key-lb off moved a bucket')
    if not knobs['client-lb']:
        require(number(after, 'tomokv_clientlb_moves') == 0, 'client-lb off moved a client')


def check_info_fields(row):
    '''Retired counters must disappear even from rows with per-thread names.'''
    absent = {
        'strict_order_waits_unfinished', 'strict_order_waits_watermark',
        'strict_order_local_inline_hits', 'strict_order_local_inline_fallbacks',
        'reorder_retired', 'reorder_shadow', 'long_yield_rule', 'wb_rule',
        'long_yield_rule_0_slices', 'long_yield_rule_1_slices', 'wb_partial_byte_escape',
        'read_local_defer_quota', 'read_local_fallback_order_fence',
        'read_local_order_fence_opens', 'read_local_hash_fallback_order_fence',
        'sort_deref_refusals', 'sort_deref_escapes', 'script_wave_inline_runs',
        'io_threads_active', 'latest_fork_usec', 'script_onewave_arrival_parks', 'ex_weave_gate_skips',
        'lb_thread_mode', 'lb_foreign_op_frac', 'tomokv_keylb_transition_refused', 'tomokv_keylb_capacity_refused',
    }
    bad = absent.intersection(row)
    for key, value in row.items():
        if key.startswith(('net_io_recv_adaptive_', 'recv_adaptive_thread_')) or (
                key.startswith('wb_thread_') and key.endswith('_partial_byte_escape')):
            bad.add(key)
        for stem, retired in (('recv_ring_thread_', {'stalled', 'pinned_bytes'}),
                              ('idle_thread_', {'spin_passes', 'shortened'})):
            if key.startswith(stem):
                fields = {item.partition('=')[0] for item in value.split(',')}
                bad.update(key + '.' + name for name in fields.intersection(retired))
    require(not bad, f'retired INFO fields present {sorted(bad)}')


def smoke(conn, port, knobs):
    # Fresh connections/state on every bounded arming attempt. BITCOUNT supplies actual longer
    # execution among short INCRs; reads alone would bypass reorder on the armed local lane.
    before = info(conn, 'SERVER', 'STATS', 'LB')
    check_info_fields(before)
    baseline = lb_snapshot(conn)
    last_error = None
    for attempt in range(3):
        with ExitStack() as stack:
            clients = []
            for _ in range(64):
                c = Conn('127.0.0.1', port, timeout=8)
                stack.callback(c.close)
                clients.append(c)
            bitmap = f'feature-bits-{attempt}'
            require(conn.must('SET', bitmap, b'\xff' * 65536) == b'OK', 'bitmap seed failed')
            keys = [f'feature-{attempt}-{i}' for i in range(len(clients))]
            for c, key in zip(clients, keys):
                require(c.must('SET', key, '0') == b'OK', 'counter seed failed')
            read_frames = [encode('GET', key) + encode('MGET', key, key) for key in keys]
            end = time.monotonic() + 1.1
            rounds = 0
            while rounds < 4 or time.monotonic() < end:
                for c, key in zip(clients, keys):
                    c.raw(encode('BITCOUNT', bitmap) + encode('INCR', key) * 31)
                for c in clients:
                    require(c.read() == 65536 * 8, 'wrong BITCOUNT/reply order')
                    for n in range(31):
                        require(c.read() == rounds * 31 + n + 1, 'INCR reply reordered/lost')
                rounds += 1
                for c, frame in zip(clients, read_frames):
                    c.raw(frame * 8)
                value = str(rounds * 31).encode()
                for c in clients:
                    for _ in range(8):
                        require(c.read() == value, 'GET violated RYOW')
                        require(c.read() == [value, value], 'MGET violated RYOW')
            # Several actual cross-owner groups, discovered from the live directory.
            located = conn.must('DEBUG', 'SHARDS', *keys)
            pair = next(((keys[0], k) for k, loc in zip(keys, located)
                         if loc[1] != located[0][1]), None)
            if len(set(baseline['shards'].values())) > 1:
                require(pair is not None, 'failed to discover cross-owner keys')
            if pair:
                for _ in range(8):
                    require(conn.must('MSET', pair[0], '7', pair[1], '7') == b'OK', 'MSET failed')
                    require(conn.must('MGET', *pair) == [b'7', b'7'], 'MGET tore')
            after = info(conn, 'SERVER', 'STATS', 'LB')
            check_info_fields(after)
            try:
                check_activity(before, after, knobs, len(baseline['threads']), bool(pair))
                return dict(before=before, after=after, rounds=rounds, attempts=attempt + 1)
            except AssertionError as exc:
                last_error = exc
        # No skip or relaxed threshold: try a fresh connection distribution and fresh keys.
    raise AssertionError(f'feature did not fire after 3 fresh arming attempts: {last_error}')


def check_refusals(binary, server_cpus, port, directory, argv):
    # __wrap_main prints the version on stdout. Under file redirection it can
    # flush after the stderr diagnostic. Require exactly the same banner as
    # on this cell's working boot, the exact error and no other output.
    control = (directory / 'control' / 'server.log').read_text().splitlines()
    banner, = [line for line in control if line.startswith('TomoKV ')]
    for value in ('0', '1'):
        probe = directory / ('reject-' + value)
        try:
            with server(binary, server_cpus, port, probe, [*argv, '--flip-auto', value]):
                raise AssertionError('obsolete controller option reached readiness')
        except RuntimeError:
            log = (probe / 'server.log').read_text().splitlines()
            result = json.loads((probe / 'exit.json').read_text())
            require(sorted(log) == sorted([*REFUSAL, banner]) and
                    result['exited_before_cleanup'] == result['returncode'] == 1 and
                    not result['forced_kill'], f'wrong refusal for {value}: {log!r} {result!r}')


def run_cell(args, cell):
    knobs, argv = config(cell, args.server_cpus)
    engine = args.net_io
    knobs['net-io'] = engine
    argv += ['--net-io', args.net_io]
    directory = Path(args.output) / cell
    start = time.monotonic()
    evidence = dict(cell=cell, requested=knobs, net_io=engine)
    if refuses_boot(cell):
        evidence['contract'] = 'refusal'
        directory.mkdir(parents=True)
        try:
            # Recheck the positive sibling in this job, even when run on its own.
            with server(args.binary, args.server_cpus, args.port, directory/'control', argv) as (conn, _):
                check_config(info(conn, 'SERVER', 'STATS'), knobs, cell, args.server_cpus)
            check_refusals(args.binary, args.server_cpus, args.port, directory, argv)
            evidence.update(verdict='ok', reason=REFUSAL[0])
        except Exception as exc:
            evidence.update(verdict='FAIL', reason=str(exc))
        evidence['seconds'] = time.monotonic() - start
        directory.mkdir(parents=True, exist_ok=True)
        (directory / 'result.json').write_text(json.dumps(evidence, indent=2) + '\n')
        print(f'FEATURE {cell} {evidence["verdict"]} {evidence["seconds"]:.2f}s '
              f'{evidence["reason"]}', flush=True)
        return evidence['verdict'] == 'ok'
    try:
        if cell in TOPOLOGY:
            for shards in (1, -1):
                probe, opts = config(cell, args.server_cpus, shards)
                with server(args.binary, args.server_cpus, args.port, directory.with_name(cell+str(shards)),
                            [*opts, '--net-io', engine]) as (conn, _):
                    check_config(info(conn, 'SERVER', 'STATS'), probe, cell, args.server_cpus)
        with server(args.binary, args.server_cpus, args.port, directory, argv) as (conn, process):
            actual = info(conn, 'SERVER', 'STATS')
            require(actual.get('net_io') == args.net_io, 'network engine differs from request')
            check_config(actual, knobs, cell, args.server_cpus)
            masks = [sorted(os.sched_getaffinity(int(path.name)))
                     for path in Path(f'/proc/{process.pid}/task').iterdir()]
            allowed = set(cpus(args.server_cpus))
            require(all(set(mask) <= allowed for mask in masks), 'server task escaped assigned CPUs')
            if cell == 'fused-home-max-nopin':
                require(all(set(mask) == allowed for mask in masks), '--no-pin still pinned a task')
            else:
                selected = {int(pair.split(':')[1]) for pair in actual['thread_cpus'].split(',')}
                require(selected <= {mask[0] for mask in masks if len(mask) == 1},
                        'pin_threads=1 but worker CPU affinities are not installed')
            evidence['task_affinities'] = masks
            geometry = lb_snapshot(conn)
            require(len(geometry['threads']) == len(cpus(args.server_cpus)), 'worker inventory')
            evidence['evidence'] = smoke(conn, args.port, knobs)
        evidence['verdict'] = 'ok'
    except Exception as exc:
        evidence.update(verdict='FAIL', reason=str(exc))
    evidence['seconds'] = time.monotonic() - start
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'result.json').write_text(json.dumps(evidence, indent=2) + '\n')
    print(f'FEATURE {cell} {evidence["verdict"]} {evidence["seconds"]:.2f}s '
          f'{evidence.get("reason", "all effective states and firing witnesses checked")}', flush=True)
    return evidence['verdict'] == 'ok'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', default='./build/tomokv')
    parser.add_argument('--server-cpus', default='8-15')
    parser.add_argument('--load-cpus', default='96-127')
    parser.add_argument('--net-io', choices=('uring', 'epoll'), default=os.getenv('GATE_PROOF_NET_IO', os.getenv('GATE_NET_IO', 'uring')))
    parser.add_argument('--port', type=int, default=8620)
    parser.add_argument('--output', required=True, help='new artifact directory; never reuse a run')
    which = parser.add_mutually_exclusive_group(required=True)
    which.add_argument('--cell', choices=CELLS)
    which.add_argument('--matrix', action='store_true')
    args = parser.parse_args()
    install_signals()
    pin_driver(args.server_cpus, args.load_cpus, correctness_only=True)
    inventory(args.server_cpus)
    results = [run_cell(args, cell) for cell in (CELLS if args.matrix else [args.cell])]
    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
