#!/usr/bin/env python3
"""Owned smoke matrix and black-box cross-version repetition for this lane."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

from _chaos11_runner import ORACLE, ROOT, RUNS, V10, V11, Server, cpu_list, port_free, run_tool

SHAPES = (
    ('split-a1-db16', ['--ratio', '6:2'], 1, 16),
    ('split-a0-db1', ['--ratio', '6:2'], 0, 1),
    ('fused-a1-db16', ['--thread-mode', 'fused'], 1, 16),
    ('local-a1-db1', ['--thread-mode', 'fused', '--read-local', '1'], 1, 1),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--seconds', type=float, default=90)
    parser.add_argument('--scenario', default='all')
    parser.add_argument('--cpus', required=True)
    parser.add_argument('--ports', required=True)
    parser.add_argument('--reply-timeout', type=float, default=20)
    parser.add_argument('--label', default='smoke')
    args = parser.parse_args()
    cpus = cpu_list(args.cpus)
    lo, hi = map(int, args.ports.split('-'))
    if not 1 <= lo <= hi <= 65535 or args.seconds <= 0:
        parser.error('invalid ports or duration')
    free = subprocess.check_output(['df', '-BG', '--output=avail', '/'], text=True)
    avail = int(free.splitlines()[-1].strip().removesuffix('G'))
    if avail < 25:
        RUNS.mkdir(parents=True, exist_ok=True)
        with (RUNS / 'smoke-notes.md').open('a') as f:
            f.write('\nSmoke stopped by disk rule: `' + free.strip().replace('\n', '; ') + '`.\n')
        return 2
    root = RUNS / (args.label + '-' + time.strftime('%Y%m%d-%H%M%S') + '-%d' % os.getpid())
    root.mkdir(parents=True)
    records = []

    def save():
        (root / 'results.json').write_text(json.dumps({'disk_check': free, 'cases': records}, indent=2) + '\n')

    def run(label, binary, flags, opts):
        port = next((p for p in range(lo, hi + 1) if port_free(p)), None)
        if port is None:
            raise RuntimeError('no free authorized port')
        print('RUN ' + label, flush=True)
        record = {'label': label, 'binary': binary, 'port': port, 'options': opts, 'server_flags': flags}
        try:
            with Server(binary, port, root / (label + '-server'), cpus, flags) as server:
                record['server_command'] = server.command
                command, completed = run_tool(port, root / label, cpus, opts, args.seconds + args.reply_timeout * 5 + 60)
                record['command'], record['returncode'] = command, completed.returncode
                record['output'] = completed.stdout[-4000:]
                path = root / label / 'summary.json'
                record['summary'] = json.loads(path.read_text()) if path.exists() else {}
        except Exception as exc:
            record['tool_error'] = str(exc)
        print(json.dumps({'label': label, 'returncode': record.get('returncode'),
                          'violations': record.get('summary', {}).get('violations_by_class'),
                          'tool_error': record.get('tool_error')}), flush=True)
        return record

    for shape, mode, atomic, databases in SHAPES:
        flags = mode + ['--shards', '16', '--atomic', str(atomic), '--databases', str(databases),
                        '--enable-debug-command', 'yes']
        for faults in (False, True):
            number = len(records)
            label = shape + ('-faults' if faults else '-plain')
            opts = ['--scenario', args.scenario, '--seconds', str(args.seconds), '--seed', str(110110 + number),
                    '--workers', '4', '--conns-per-worker', '4', '--keys', '256', '--databases', str(databases),
                    '--reply-timeout', str(args.reply_timeout)]
            if faults:
                opts += ['--faults', 'all']
            record = run(label, V11, flags, opts)
            record['shape'], record['faults'] = shape, faults
            records.append(record)
            save()
            if record.get('returncode') == 1:
                oracle = run(label + '-oracle', ORACLE, ['--databases', str(databases)], opts)
                record['oracle'] = oracle
                save()
                if oracle.get('returncode') != 0:
                    raise RuntimeError('oracle was not clean; fix the tool before continuing: ' + label)
                record['v10'] = run(label + '-v10', V10, flags, opts)
                record['repeats'] = [run(label + '-repeat%d' % i, V11, flags, opts) for i in range(1, 4)]
                witness = RUNS / ('witness-' + args.label + '-' + str(number + 1))
                witness.mkdir(exist_ok=False)
                members = [record, oracle, record['v10'], *record['repeats']]
                total = 0
                for member in members:
                    for filename in ('summary.json', 'violations.jsonl'):
                        source = root / member['label'] / filename
                        if source.exists():
                            total += source.stat().st_size
                            if total > 1000000:
                                raise RuntimeError('witness would exceed 1 MB; select a bounded witness manually')
                            shutil.copyfile(source, witness / (member['label'] + '-' + filename))
                record['witness'] = str(witness.relative_to(ROOT))
                save()
            with (RUNS / 'progress.log').open('a') as f:
                f.write(time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()) + ' smoke cell ' + label +
                        ' done; next remaining cells / pubsub and blocking.\n')
    save()
    print('smoke artifacts: ' + str(root), flush=True)
    return 2 if any(r.get('returncode') not in (0, 1) for r in records) else 0


if __name__ == '__main__':
    sys.exit(main())
