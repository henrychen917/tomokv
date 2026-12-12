#!/usr/bin/env python3
"""Build isolated, consistently compiled negative-control images; never edit the worktree's sources."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
PARSERS = ('io_loop.h', 'reorder.cc', 'strict_order_r7.inc')
RELEASE = '    if (!local.pending) client->barrier_release(BarrierOwner::Publish);'
CONTROLS = {
    'serial': [('src/net/conn.h',
                'return (barrier_owners_ & ~static_cast<uint16_t>(BarrierOwner::Publish)) != 0;',
                'return barrier_owners_ != 0;'),
               ('src/core/pubsub.inc', RELEASE, '    // negative-control: wait for retirement')],
    'prefix': [('src/core/' + name, 'if (!broad_all_finished<true>(rob)) break;',
                'if (false) break; // negative-control: publish skips older non-publishes') for name in PARSERS],
    'suffix': [('src/core/' + name,
                'if (__builtin_expect(c->barrier_held_by(BarrierOwner::Publish), false) &&',
                'if (false &&') for name in PARSERS],
    'retirement': [('src/core/pubsub.inc', RELEASE,
                    '    // negative-control: wait for retirement')],
    'fifo': [('src/core/pubsub.inc', '        pubsub_local_events_.push_back(event);',
             '        if (event->kind == PubSubEventKind::PublishRequest) pubsub_local_events_.push_front(event);\n'
             '        else pubsub_local_events_.push_back(event);')],
    'strict-tail': [('src/core/' + name, 'barrier_arm(c, BarrierOwner::BusyEscape);',
                     '(void)c; // negative-control: lose the strict exceptional prefix')
                    for name in ('script_busy.inc', 'strict_order_r7.inc')],
    'kill': [('src/core/broad_order.h', 'inline bool command_is_busy_escape(const Op& op) {',
              'inline bool command_is_busy_escape(const Op& op) {\n    return false; // negative-control: restore prefix wait')],
}
WITNESSES = {
    'serial': ('pub-pipeline', 'consecutive publications reach different homes in one parse pass'),
    'prefix': ('pub-prefix', 'publication waits for older non-publish effects'),
    'suffix': ('pub-pipeline', 'consecutive publications reach different homes in one parse pass'),
    'retirement': ('pub-pipeline', 'last home result releases and wakes buffered input without retirement'),
    'fifo': ('pub-pipeline', 'same-home delivery keeps mixed publication order across channels'),
    'strict-tail': ('pub-busy-script-strict', 'strict ordinary parser cannot trust the completed escape tail'),
    'kill': ('pub-busy-script', 'busy escape executes behind the unfinishable prefix'),
}


def recipes(flavor):
    target = 'build/strictorder-unit' if flavor == 'release' else 'build/core-concurrency-mdbqsbr-asan'
    # Negative witnesses retain their split parser leg. These commands run in
    # each isolated source copy, never against the main build's objects.
    text = subprocess.check_output(['make', '-C', str(ROOT), 'TOMO_SPLIT_BUILD=1',
                                    'TOMO_SPLIT_TREE=1', 'BUILD_ROOT=build', '-Bn', target], text=True)
    commands = [shlex.split(line) for line in text.splitlines()
                if line.startswith(('g++ ', 'cc ', 'gcc ')) and ' -o ' in line]
    # Keep full debug information without multiplying its uncompressed disk
    # footprint across seven whole-source mutants. This flag changes debug only.
    for command in commands:
        command.insert(1, '-gz=zlib')
    assert commands and commands[-1][commands[-1].index('-o') + 1] == target
    return commands, target


def build(kind, cores='0-111', jobs=32, flavor='release', cached_only=False):
    out = ROOT/'build/rl12pub'/('negative-control-' + kind + '-' + flavor)
    source = out/'source'; out.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256(Path(__file__).read_bytes() + (ROOT/'Makefile').read_bytes())
    for directory in ('src', 'tests', 'third_party'):
        for path in sorted((ROOT/directory).rglob('*')):
            if path.is_file() and path.suffix in ('.cc', '.c', '.h', '.inc'):
                digest.update(str(path.relative_to(ROOT)).encode()); digest.update(path.read_bytes())
    source_sha256 = digest.hexdigest()
    if (out/'build.json').exists():
        cached = json.loads((out/'build.json').read_text())
        binary = Path(cached['binary'])
        if cached.get('source_sha256') == source_sha256 and binary.exists() and \
                hashlib.sha256(binary.read_bytes()).hexdigest() == cached['sha256']:
            return binary
    if cached_only:
        raise RuntimeError('fresh negative-control build required: ' + kind)
    if shutil.disk_usage('/').free < 45 * 1024**3:
        raise RuntimeError('build refused: keep root above 40 GB free')
    # Freeze every definition, including fixture copies and generated R7 bodies.
    # The same source snapshot supplies every object; no mixed-inline-definition link.
    for directory in ('src', 'tests'):
        shutil.copytree(ROOT/directory, source/directory, dirs_exist_ok=True,
                        ignore=shutil.ignore_patterns('__pycache__', '*.log', '*.jsonl', '*.gz'))
    third_party = source/'third_party'
    if not third_party.exists(): third_party.symlink_to(ROOT/'third_party', target_is_directory=True)
    changes = []
    for filename, before, after in CONTROLS[kind]:
        path = source/filename; content = path.read_text()
        assert content.count(before) == 1, (kind, filename, content.count(before))
        path.write_text(content.replace(before, after))
        changes.append(dict(file=filename, before=before, after=after))
    commands, target = recipes(flavor)
    def compile_one(index_command):
        index, command = index_command
        output = source/command[command.index('-o') + 1]; output.parent.mkdir(parents=True, exist_ok=True)
        with (out/('compile-%03d.log' % index)).open('w') as log:
            proc = subprocess.run(['taskset', '-c', cores, *command], cwd=source,
                                  env={**os.environ, 'LC_ALL':'C'}, stdout=log, stderr=subprocess.STDOUT)
        if proc.returncode: raise RuntimeError((kind, index, proc.returncode, str(out/('compile-%03d.log' % index))))
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        list(pool.map(compile_one, enumerate(commands[:-1])))
    compile_one((len(commands)-1, commands[-1]))
    binary = source/target
    result = dict(kind='negative-control', defect=kind, flavor=flavor, binary=str(binary),
                  source_sha256=source_sha256,
                  sha256=hashlib.sha256(binary.read_bytes()).hexdigest(), source_changes=changes,
                  commands=commands)
    (out/'build.json').write_text(json.dumps(result, indent=2)+'\n')
    return binary


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--case', choices=CONTROLS, action='append');p.add_argument('--cores', default='0-111')
    p.add_argument('--jobs', type=int, default=24);p.add_argument('--test-cores', default='0-7')
    mode=p.add_mutually_exclusive_group()
    mode.add_argument('--build-only', action='store_true')
    mode.add_argument('--no-build', action='store_true', help='require source and binary digest freshness')
    p.add_argument('--output', required=True)
    a=p.parse_args()
    out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True);rows=[]
    if a.build_only:
        # Disjoint source/object trees; compile two controls at a time. The gate
        # does this before starting the consuming correctness row's watchdog.
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            binaries=list(pool.map(lambda kind: build(kind, a.cores, a.jobs), a.case or CONTROLS))
        (out/'builds.json').write_text(json.dumps([str(binary) for binary in binaries],indent=2)+'\n')
        return 0
    for kind in a.case or CONTROLS:
        binary=build(kind, a.cores, a.jobs, cached_only=a.no_build)
        variant, assertion=WITNESSES[kind]
        for mode, parser, local in [('1s','plain',0),('1s','plain',1),('1s','r7',0),('1s','r7',1),('2s','plain',0)]:
            for atomic in (0,1):
                case=f'rl12pub-{variant}-{mode}-{parser}-rl{local}-at{atomic}'
                logfile=out/(kind+'-'+case+'.log')
                with logfile.open('w') as log:
                    rc=subprocess.run(['taskset','-c',a.test_cores,str(binary),case],
                                      stdout=log,stderr=subprocess.STDOUT,env={**os.environ,'LC_ALL':'C'},timeout=15).returncode
                detail=logfile.read_text()
                row=dict(kind='negative-control',defect=kind,case=case,returncode=rc,
                         status='PASS' if rc==1 and 'FAIL core concurrency: '+assertion in detail.splitlines() else 'FAIL',
                         log=str(logfile),binary=str(binary),sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
                rows.append(row);print(json.dumps(row),flush=True)
                (out/'result.json').write_text(json.dumps(rows,indent=2)+'\n')
    return int(any(row['status']!='PASS' for row in rows))


if __name__ == '__main__': raise SystemExit(main())
