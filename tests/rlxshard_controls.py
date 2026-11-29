#!/usr/bin/env python3
"""rlxshard negative controls: generate, build and run; never launches tomokv.

Each control is a mutated COPY of the production source that only this script builds: src/ is
copied into build/rlxshard/controls/<name>/, one protection is removed there (an exact
substitution with an asserted count, or the reverse of the read-order fix's diff), and the
core-concurrency unit (ASAN/UBSAN) is built from that copy with the repository Makefile and run
on the rlxshard row. Nothing under src/ of the worktree changes; no knob, hook or #ifdef.

Usage (from the worktree root, under an explicit taskset of the lane's CPUs):
  taskset -c <cpus> python3 tests/rlxshard_controls.py generate <name>
  taskset -c <cpus> python3 tests/rlxshard_controls.py build <name> [-j N]
  taskset -c <cpus> python3 tests/rlxshard_controls.py run <name>
The script removes nothing: delete a control tree with a plain rm once it has answered.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/rlxshard/controls'
F2 = '72884f6066'  # rlorder F2: the read-order fence
F2_FILES = ['src/core/ex_loop.h', 'src/core/io_loop.h', 'src/core/read_local_parse.inc',
            'src/core/reorder.cc']
# name -> (protection, list of (file, old, new, expected count)) or 'revert-f2'
CONTROLS = {
    # The order fence of the read-order fix: every hunk of 72884f6066 in the four files that
    # implement it, reversed (the two INFO counters in thread.h/t_server.cc stay; they are inert).
    'fence': ('order fence (read_local_parse.inc, both ReadLocalDemotionPlan copies, lane drain)',
              'revert-f2'),
    # The local read's back-off on a pending atomic mark: the foreign-read filter never reports a
    # key unsafe, so lane reads (parse-time and execution-time) never step aside for a record.
    'backoff': ('local read back-off on a pending atomic mark (FlatStore::foreign_read_key_unsafe)',
                [('src/store/flatstore.h',
                  '        if (!read_local_pending(state)) return false;\n'
                  '        return read_local_store_state_required().foreign_reads.might_contain(hash);\n',
                  '        (void)state;\n        (void)hash;\n'
                  '        return false;  // rlxshard negative control: no back-off\n', 1)]),
    # The history hold: plain read holds no longer constrain the published read floor, so a
    # cleanup may collapse a version a held reader still needs (scatter snapshots still count).
    'hold': ('plain read hold in the published read floor (ScatterArenaPool::publish_snapshot_floor)',
             [('src/cmd/atomics_glue.inc',
               'const uint64_t floor = std::min(unresolved_snapshot_floor_, holds_.floor());',
               'const uint64_t floor = unresolved_snapshot_floor_;  // rlxshard negative control',
               1)]),
    # The preservation of old versions in collapse until readers have passed, entirely: the read
    # floor every cleanup and promotion respects is always "no reader" (UINT64_MAX).
    'floor': ('collapse preservation floor (Server::atomic_read_floor)',
              [('src/core/server.h',
                'floor = std::min(floor, atomic_read_floors_[i].load(std::memory_order_seq_cst));',
                '(void)i;  // rlxshard negative control: no reader holds the floor', 1)]),
    # The owner read's cut pinned at parse in program order: the owner reads the newest world.
    'cut': ('owner read at the parse-pinned cut (plain_read_cut)',
            [('src/cmd/atomics_glue.inc', '    if (!op.has_read_cut()) return now;',
              '    return now;  // rlxshard negative control: no pinned cut', 1)]),
}
COPY_DIRS = ['src', 'tests']
COPY_FILES = ['Makefile']


def tree(name):
    return OUT / name


def generate(name):
    protection, mutation = CONTROLS[name]
    t = tree(name)
    t.mkdir(parents=True, exist_ok=True)
    for d in COPY_DIRS:
        shutil.copytree(ROOT / d, t / d, dirs_exist_ok=True,
                        ignore=shutil.ignore_patterns('*.o', '__pycache__'))
    for f in COPY_FILES:
        shutil.copyfile(ROOT / f, t / f)
    for link in ('third_party', 'tools'):
        if not (t / link).exists():
            (t / link).symlink_to(ROOT / link, target_is_directory=True)
    rows = []
    if mutation == 'revert-f2':
        patch = subprocess.run(['git', '-C', str(ROOT), 'show', '--format=', F2, '--', *F2_FILES],
                               check=True, stdout=subprocess.PIPE).stdout
        (t / 'f2.patch').write_bytes(patch)
        subprocess.run(['patch', '-R', '-p1', '--no-backup-if-mismatch', '-i', 'f2.patch'], cwd=t,
                       check=True, stdout=subprocess.PIPE)
        assert subprocess.run(['grep', '-rq', 'OrderFence', 'src/core/read_local_parse.inc'],
                              cwd=t).returncode != 0, 'fence still present after the reverse patch'
        rows.append(dict(file=' '.join(F2_FILES), substitution=f'reverse of {F2}',
                         patch_sha256=hashlib.sha256(patch).hexdigest()))
    else:
        for file, old, new, expected in mutation:
            path = t / file
            text = path.read_text()
            count = text.count(old)
            assert count == expected, f'{name}: {file}: {count} occurrences, expected {expected}'
            path.write_text(text.replace(old, new))
            rows.append(dict(file=file, old=old, new=new, count=count,
                             sha256=hashlib.sha256(path.read_bytes()).hexdigest()))
    manifest = dict(name=name, protection=protection, mutations=rows)
    (t / 'control.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(f'generated control {name}: {protection}')


def build(name, jobs):
    t = tree(name)
    log = t / 'build.log'
    with log.open('w') as out:
        rc = subprocess.run(['make', f'-j{jobs}', 'build/core-concurrency-mdbqsbr-asan'], cwd=t,
                            stdout=out, stderr=subprocess.STDOUT).returncode
    print(f'build {name}: exit {rc} (log {log})')
    raise SystemExit(rc)


def run(name):
    t = tree(name)
    binary = t / 'build/core-concurrency-mdbqsbr-asan'
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1', UBSAN_OPTIONS='halt_on_error=1')
    result = subprocess.run([str(binary), 'rlxshard'], cwd=t, env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, timeout=1800)
    output = result.stdout.decode(errors='replace')
    (t / 'run.log').write_text(output)
    violations = re.findall(r'^VIOLATION rlxshard (\S+):', output, re.M)
    armed = len(re.findall(r'^ARMED rlxshard ', output, re.M))
    tally = re.findall(r'^TALLY rlxshard .*$', output, re.M)
    last = output.strip().splitlines()[-1:] if output.strip() else []
    summary = dict(name=name, protection=CONTROLS[name][0], exit=result.returncode, armed=armed,
                   violations=violations, tally=tally, last_line=last,
                   binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
    (t / 'result.json').write_text(json.dumps(summary, indent=2) + '\n')
    (OUT / f'{name}.result.json').write_text(json.dumps(summary, indent=2) + '\n')
    (OUT / f'{name}.violations.txt').write_text('\n'.join(violations) + ('\n' if violations else ''))
    print(f'control {name}: exit {result.returncode}, {armed} variants, '
          f'{len(violations)} new-then-predecessor; last: {last}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('action', choices=('generate', 'build', 'run'))
    parser.add_argument('name', choices=sorted(CONTROLS))
    parser.add_argument('-j', type=int, default=32)
    args = parser.parse_args()
    if args.action == 'generate':
        generate(args.name)
    elif args.action == 'build':
        build(args.name, args.j)
    else:
        run(args.name)
