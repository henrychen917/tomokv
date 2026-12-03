"""Run integration correctness groups with owned loopback listeners on CPUs 0-111.

Run from the repository root. This does not invoke gate.sh or a benchmark.
All servers use ports 25520-25583 and data directories under build/.
"""
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time
from types import SimpleNamespace

ROOT = Path.cwd()
sys.path.insert(0, str(ROOT / 'tests'))
from _iofix import Listener

p = argparse.ArgumentParser()
p.add_argument('group', choices=('units', 'live', 'placement', 'netio', 'flip', 'deferred', 'functional', 'features', 'admission'))
p.add_argument('--output', type=Path)
p.add_argument('--binary', type=Path, default=Path('build/integ/tomokv'))
p.add_argument('--client-cores', default='8-15', help='ordinary functional client CPU set')
functional_cases = tuple(f'{m}-{e}-{suffix}' for m in ('1s', '2s')
    for e in ('uring', 'epoll') for suffix in ('a0', 'a1', 'legacy0', 'legacy1'))
live_cases = ('1s-uring-r0', '2s-uring-r0', '1s-epoll-r0', '2s-epoll-r0', '1s-uring-r1')
p.add_argument('--only', choices=functional_cases + live_cases,
    help='one fresh-server functional/live leg; all assertions in that leg still run')
a = p.parse_args()
if a.only and a.only not in {'functional': functional_cases, 'live': live_cases}.get(a.group, ()):
    p.error('--only must name a leg in the selected functional/live group')
OUT = a.output or ROOT / 'build/integ' / a.group
OUT.mkdir(parents=True, exist_ok=True)
BIN = a.binary.resolve()
assert OUT.resolve().is_relative_to((ROOT / 'build').resolve())
assert os.sched_getaffinity(0) <= set(range(112)), 'runner must stay on CPUs 0-111'
rows = []


def run(label, command, timeout=240, cores=None):
    cores = a.client_cores if cores is None else cores
    log = OUT / (label + '.log')
    command = ['taskset', '-c', cores, *map(str, command)]
    started = time.monotonic()
    with log.open('w') as f:
        child = subprocess.Popen(command, stdout=f, stderr=subprocess.STDOUT)
        try:
            rc = child.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            child.send_signal(signal.SIGINT)
            try:
                child.wait(timeout=30)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
            rc = 'timeout'
    row = dict(label=label, command=command, exit=rc, log=str(log), seconds=time.monotonic()-started)
    rows.append(row)
    (OUT / 'results.json').write_text(json.dumps(rows, indent=2) + '\n')
    print(json.dumps(row), flush=True)
    if rc:
        print(log.read_text()[-4000:], flush=True)
    return rc == 0


def settings(name, mode, engine, port=25520):
    directory = OUT / name
    directory.mkdir(parents=True, exist_ok=True)
    return SimpleNamespace(binary=BIN, port=port, cores='0-7', ratio='6:2', mode=mode,
                           net_io=engine, output=directory)


def test(name, script, args=(), timeout=240, cores=None):
    return run(name, [sys.executable, 'tests/' + script + '.py', *args], timeout, cores)


if a.group == 'units':
    for script, groups in (('wb_rule_checks', ('policy', 'phase', 'stages', 'split-phase')),
                           ('wbland_checks', ('clauses', 'paths'))):
        for group in groups:
            test(script + '-' + group, script, ['check', group], cores='0-7')
    for ns in ('', 'db0-'):
        for case, extra in (('wblat-fused', []), ('wblat-split', []), ('wblat-fused', ['r7'])):
            run(ns + case + ''.join(extra), ['build/wb-rule-' + ns + 'phase-unit', case, *extra], cores='0-7')
    for unit in ('napi', 'config-parser-test', 'uringfallback', 'busyrecv', 'acceptbalance'):
        name = unit if unit == 'config-parser-test' else unit + '-unit'
        run(name, ['build/' + name], cores='0-7')
    for section in ('streams', 'zpop', 'notify-oom', 'notify-retry', 'flush', 'output', 'pubsub',
                    'receive', 'config', 'config-knobs', 'wb-small-pipe', 'wb-complete-visits',
                    'wb-complete-wait-us', 'hexpire-oom'):
        run('netcmd-' + section, ['build/netcmd-unit', section], cores='0-7')

elif a.group == 'live':
    for mode, engine, reorder in (('1s','uring',0), ('2s','uring',0), ('1s','epoll',0),
                                  ('2s','epoll',0), ('1s','uring',1)):
        name = f'{mode}-{engine}-r{reorder}'
        if a.only and name != a.only: continue
        cfg = settings(name, mode, engine)
        with Listener(cfg, 'server', extra=['--reorder', str(reorder)]) as server:
            test(name+'-wire', 'wb_policy', ['--port', cfg.port, '--policy', 2,
                 '--output', OUT/(name+'-wire.json')])
            test(name+'-groups', 'wblat_groups', ['--port', cfg.port])
            test(name+'-mixed', 'wb_mixed', ['--port', cfg.port, '--policy', 2, '--small', 64, '--visits', 3])
            for script in ('multi_exec', 'scriptsurf', 'pubsub'):
                test(name+'-'+script, script, ['127.0.0.1', cfg.port])

elif a.group == 'placement':
    test('matrix', 'napi', ['--binary', BIN, '--port', 25530, '--output', OUT/'matrix'], 900, '0-111')

elif a.group == 'netio':
    for mode in ('1s', '2s'):
        for engine in ('uring', 'epoll'):
            for on in (0, 1):
                name = f'{mode}-{engine}-on{on}'
                cfg = settings(name, mode, engine)
                extra = ['--net-incoming-cpu', str(on), '--net-busy-poll-us', str(50*on),
                         '--net-prefer-busy-poll', str(on)]
                with Listener(cfg, 'server', extra=extra) as server:
                    test(name+'-netio', 'netio', ['127.0.0.1', cfg.port, engine, '--coalesced-eof'])
                    test(name+'-netcmd', 'netcmd', ['127.0.0.1', cfg.port])
                    c=server.connect()
                    (cfg.output/'napi.txt').write_bytes(c.cmd('INFO', 'NAPI'))

elif a.group == 'flip':
    for direction in ('io-ex', 'ex-io'):
        for outcome in ('complete', 'rollback'):
            name = direction+'-'+outcome
            test(name, 'fliplisten', ['--binary', BIN, '--port', 25550, '--cores', '0-7',
                 '--output', OUT/name, '--direction', direction, '--outcome', outcome,
                 '--net-incoming-cpu', 1, '--net-busy-poll-us', 50, '--net-prefer-busy-poll', 1], 300,
                 a.client_cores.split(',')[0].split('-')[0])

elif a.group == 'deferred':
    for on in (0, 1):
        for mode in ('1s', '2s'):
            for engine in ('uring', 'epoll'):
                name = f'{mode}-{engine}-poll{on}'
                test(name, 'iofix_deferred', ['--binary', BIN, '--port', 25560, '--cores', '0-7',
                     '--ratio', '6:2', '--mode', mode, '--net-io', engine, '--output', OUT/name,
                     '--net-busy-poll-us', 50*on, '--net-prefer-busy-poll', on], 240)

elif a.group == 'functional':
    # Standard release command/protocol batteries, plus both atomic settings in both runtimes.
    for mode in ('1s', '2s'):
        for engine in ('uring', 'epoll'):
            for atomic in (0, 1):
                name = f'{mode}-{engine}-a{atomic}'
                if a.only and name != a.only: continue
                cfg = settings(name, mode, engine)
                cfg.boot_defaults = True
                extra = ['--atomic', str(atomic)]
                with Listener(cfg, 'server', extra=extra) as server:
                    test(name+'-knobs', 'knobs', ['127.0.0.1', cfg.port, engine, atomic, mode])
                    for script in ('torture', 'ryow', 'acl_categories'):
                        test(name+'-'+script, script, ['127.0.0.1', cfg.port], 300)
                    test(name+'-acl', 'acl', ['127.0.0.1', cfg.port, '-'])
                    test(name+'-idle', 'spinprobe', [cfg.port, server.process.pid, '--idle-only'])
                    for script in ('s6', 'multi_exec', 'edgeproto', 'atomfix'):
                        test(name+'-'+script, script, ['127.0.0.1', cfg.port], 300)
                test(name+'-shutdown', 'lbsignals', ['--shutdown', cfg.output/'server.log'])
    for mode in ('1s', '2s'):
        for engine in ('uring', 'epoll'):
            for policy in (0, 1):
                name = f'{mode}-{engine}-legacy{policy}'
                if a.only and name != a.only: continue
                cfg = settings(name, mode, engine)
                with Listener(cfg, 'server', extra=['--wb-policy', str(policy)]) as server:
                    test(name, 'wb_policy', ['--port', cfg.port, '--policy', policy,
                         '--output', OUT/(name+'.json')])

elif a.group == 'admission':
    for engine in ('uring', 'epoll'):
        for mode in ('1s', '2s'):
            name = f'{mode}-{engine}-accept-balance'
            test(name, 'acceptbalance', ['--binary', BIN, '--port', 25580, '--cores', '0-7',
                 '--mode', mode, '--net-io', engine, '--output', OUT/name,
                 '--suite', 'placement', '--only', 'sequential'], cores='8-15')
        cfg = settings('96-owner-'+engine, '1s', engine, 25580)
        cfg.cores = '0-95'
        cfg.boot_defaults = True
        with Listener(cfg, 'server'):
            # Foreign L3 clients exercise hash fallback across both owner-mask words.
            test('96-owner-'+engine, 'climon_128', ['127.0.0.1', cfg.port], cores='96-111')

elif a.group == 'features':
    # Add the explicitly authorized protection setting at the existing helper boundary.
    import feature_gate
    feature_gate.pin_driver('0-7', '8-15', correctness_only=True)
    original = feature_gate.server
    def protected_off(binary, cores, port, directory, args, **kwargs):
        return original(binary, cores, port, directory, [*args, '--protected-mode', 'no'], **kwargs)
    feature_gate.server = protected_off
    for engine in ('uring', 'epoll'):
        for cell in feature_gate.CELLS:
            cfg = SimpleNamespace(binary=str(BIN), server_cpus='0-7', load_cpus='8-15', ratio='6:2',
                                  net_io=engine, port=25580, output=str(OUT/engine))
            ok = feature_gate.run_cell(cfg, cell)
            rows.append(dict(label=engine+'-'+cell, exit=int(not ok)))
            (OUT/'results.json').write_text(json.dumps(rows, indent=2)+'\n')

raise SystemExit(any(row['exit'] != 0 for row in rows))
