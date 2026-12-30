"""Run R0's boot and c1 recovery assertions on a leased CPU set and port."""
import argparse
import os
from itertools import product
from pathlib import Path

from _gate_process import cpu_spec, info, require, server
from feature_gate import MATRIX, TOPOLOGY, check_config, check_refusals, config, inventory, refuses_boot
from v13_r0_identity import PIN, DIGEST, file_sha
from v13_r0_recovery import state


def boot(args, cpus, engine, cell, shards):
    mask = cpu_spec(cpus)
    knobs, argv = config(cell, mask, shards)
    argv += ['--net-io', engine]
    folder = args.output / engine / f'{cell}-s{shards}'
    with server(args.image, mask, args.port, folder/'control', argv) as (client, proc):
        row = info(client, 'SERVER', 'STATS')
        require(row['net_io'] == engine, 'network fallback')
        check_config(row, knobs, cell, mask)
        masks = [os.sched_getaffinity(int(p.name)) for p in Path(f'/proc/{proc.pid}/task').iterdir()]
        require(all(m <= set(cpus) for m in masks), 'unexpected CPU placement')
        if cell in TOPOLOGY:
            require(all(m == set(cpus) for m in masks), 'unexpected pinning')
        else:
            require(all({cpu} in masks for cpu in cpus), 'absent pin')
        require(client.must('SET', 'r0', 'boot') == b'OK' and
                client.must('GET', 'r0') == b'boot', 'unusable configuration')
    if refuses_boot(cell):
        check_refusals(args.image, mask, args.port, folder, argv)
    print('PASS boot', engine, cell, shards, flush=True)


def recover(args, cpus, engine, strict, db, kind):
    path = args.output / f'c1-{engine}-{strict}-{db}-{kind}'
    argv = ['--thread-mode', 'fused', '--net-io', engine, '--strict-order', strict, '--atomic', 1,
            '--key-lb', 0, '--client-lb', 0, '--appendfsync', 'always']
    aof = ['--appendonly', 'yes']
    with server(PIN, cpu_spec(cpus), args.port, path/'writer',
                argv + ['--shards', 16] + (aof if kind == 'flat' else []), databases=db) as (c, _):
        state(c, db, True)
        if kind != 'flat':
            require(c.must('SAVE') == b'OK', 'snapshot')
    seed = path/'writer'/'data'
    if kind != 'snapshot':
        argv += aof
    if kind == 'multi':
        with server(PIN, cpu_spec(cpus), args.port, path/'import', argv + ['--shards', 16],
                    databases=db, seed=seed) as (c, _):
            state(c, db, False)
            c.must('SET', 'later', 'v')
        seed = path/'import'/'data'
        require(any(seed.rglob('*.manifest')), 'no multipart seed')
    # Deliberately omit --shards. Only the writer was given an explicit count.
    with server(args.image, cpu_spec(cpus), args.port, path/'reader', argv,
                databases=db, seed=seed) as (c, _):
        require(int(info(c, 'SERVER')['shards']) == 16, 'wrong persisted count')
        state(c, db, False)
        if kind == 'multi':
            require(c.must('GET', 'later') == b'v', 'lost increment')
    print('PASS c1', engine, strict, db, kind, flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--only', choices=('boot', 'c1'))
    args = parser.parse_args()
    cpus = sorted(os.sched_getaffinity(0))[:8]
    require(len(cpus) == 8, 'eight leased CPUs required')
    engines = ('epoll', 'uring')
    if args.only != 'c1':
        inventory(cpu_spec(cpus))
        for engine in engines:
            for cell in MATRIX:
                boot(args, cpus, engine, cell, 16)
            for shards in (1, -1, 256):
                boot(args, cpus, engine, TOPOLOGY[0], shards)
    if args.only != 'boot':
        require(file_sha(PIN) == DIGEST, 'c1 writer digest')
        for case in product(engines, (0, 1), (1, 16), ('snapshot', 'flat', 'multi')):
            recover(args, cpus, *case)
