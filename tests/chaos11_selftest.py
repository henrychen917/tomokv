#!/usr/bin/env python3
"""Acceptance against a fresh, owned Redis 7.4.10 oracle. No server builds."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import time

from _chaos11_runner import ORACLE, RUNS, Server, cpu_list, port_free, run_tool
from _chaos11_core import StringModel, Wire
from chaos11 import FAULTS, INJECTIONS, SCENARIOS


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--seconds', type=float, default=4)
    parser.add_argument('--ports', required=True)
    parser.add_argument('--cpus', required=True)
    parser.add_argument('--without-faults', action='store_true', help='first-stage development only; not full acceptance')
    args = parser.parse_args()
    cpus = cpu_list(args.cpus)
    lo, hi = map(int, args.ports.split('-'))
    if args.seconds <= 0 or not 1 <= lo <= hi <= 65535:
        parser.error('positive seconds and a valid assigned port range required')
    version = subprocess.check_output(['taskset', '-c', ','.join(map(str, cpus[:8])), ORACLE, '--version'], text=True)
    if 'v=7.4.10 ' not in version:
        raise RuntimeError('wrong oracle: ' + version)
    root = RUNS / ('selftest-' + time.strftime('%Y%m%d-%H%M%S') + '-%d' % os.getpid())
    root.mkdir(parents=True)
    # Fixed semantic boundaries complement the random traffic. This caught/covers
    # reversed negative ranges and distinguishes parsing errors from INCR overflow.
    preflight_port = next((p for p in range(lo, hi + 1) if port_free(p)), None)
    if preflight_port is None:
        raise RuntimeError('no free authorized port')
    with Server(ORACLE, preflight_port, root / 'model-preflight-server', cpus):
        wire = Wire('127.0.0.1', preflight_port, 3, 'model-preflight')
        model = StringModel([b'chaos11:pre:a', b'chaos11:pre:b'])
        a, b = model.values
        commands = [('SET', a, '9223372036854775807'), ('INCR', a), ('GET', a),
                    ('SET', a, '-9223372036854775808'), ('INCR', a), ('GET', a),
                    ('SET', a, '9223372036854775808'), ('INCR', a), ('SET', a, b'abc')]
        commands += [('GETRANGE', a, start, end) for start in range(-8, 9) for end in range(-8, 9)]
        commands += [('SETRANGE', b, 9, b''), ('GET', b), ('SET', a, b'-0'), ('INCR', a)]
        try:
            wire.call(commands, expected=[model.apply(c) for c in commands],
                      allowed=(b'ERR value is not an integer or out of range', b'ERR increment or decrement would overflow'))
        finally:
            wire.close()
    preflight_count = len(commands)
    records = []
    cases = [(s, None, False) for s in SCENARIOS]
    if not args.without_faults:
        cases += [(s, None, True) for s in SCENARIOS]
    cases += [('all', None, False)]
    if not args.without_faults:
        cases += [('all', None, True)]
    cases += [(s, name, False) for name, (s, _) in INJECTIONS.items()]
    try:
        for number, (scenario, injection, faults) in enumerate(cases):
            port = next((p for p in range(lo, hi + 1) if port_free(p)), None)
            if port is None:
                raise RuntimeError('no free authorized port')
            label = injection or scenario + ('-faults' if faults else '-plain')
            with Server(ORACLE, port, root / (label + '-server'), cpus):
                opts = ['--scenario', scenario, '--seconds', str(args.seconds), '--seed', '11011',
                        '--workers', '2', '--conns-per-worker', '2', '--keys', '256', '--reply-timeout', '3']
                if injection:
                    opts += ['--inject', injection]
                if faults:
                    opts += ['--faults', 'all']
                if scenario == 'all':
                    opts += ['--databases', '16']
                command, result = run_tool(port, root / label, cpus, opts, args.seconds + 90)
                path = root / label / 'summary.json'
                summary = json.loads(path.read_text()) if path.exists() else {}
                expected = INJECTIONS[injection][1] if injection else None
                ok = (result.returncode == 1 and summary.get('violations_by_class', {}).get(expected, 0) > 0
                      if injection else result.returncode == 0 and summary.get('completed') and
                      all(summary['scenarios'][s]['operations'] > 0 and summary['scenarios'][s]['audits'] > 0
                          for s in (SCENARIOS if scenario == 'all' else (scenario,))))
                ok = bool(ok and not summary.get('tool_errors'))
                if faults:
                    for kind in FAULTS:
                        refused = kind in summary.get('faults_skipped', {}) or (
                            kind == 'persist' and all('persist:' + k in summary.get('faults_skipped', {})
                                                     for k in ('BGSAVE', 'BGREWRITEAOF', 'SAVE')))
                        ok = ok and (summary.get('faults_done', {}).get(kind, 0) > 0 or refused)
                record = {'label': label, 'ok': ok, 'command': command, 'returncode': result.returncode,
                          'expected_class': expected, 'scenarios': summary.get('scenarios'),
                          'violations': summary.get('violations_by_class'), 'faults_done': summary.get('faults_done'),
                          'faults_skipped': summary.get('faults_skipped'), 'output': result.stdout[-4000:]}
                records.append(record)
                print(json.dumps(record), flush=True)
                (root / 'results.json').write_text(json.dumps({'oracle': version.strip(),
                    'model_preflight_commands': preflight_count, 'cases': records}, indent=2) + '\n')
    finally:
        print('selftest artifacts: ' + str(root), flush=True)
    return 0 if records and all(r['ok'] for r in records) else 1


if __name__ == '__main__':
    sys.exit(main())
