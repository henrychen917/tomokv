#!/usr/bin/env python3
"""Serverless reverted-fix controls; invoke only through lk-build.

Use the Makefile's unit compile command and a private header overlay. Never
mutate production source or the regular unit binaries while testing defects.
"""
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
variants = (
    ('static-stamp', 'reorder.h',
     'if (!task.client || task.scatter || task.shard >= 0) return;',
     'if (!learn || !task.client || task.scatter || task.shard >= 0) return;',
     'off stamps immutable short rank'),
    ('uncertain-static', 'reorder_learn.h',
     'word = kLearnValid | fallback | kLearnUncertain;',
     'word = kLearnValid | 2 | kLearnUncertain;',
     'uncertain cell immediately publishes static rank'),
)
for name, header, before, after, assertion in variants:
    with tempfile.TemporaryDirectory(prefix='reorderlearn-r4-') as tmp:
        directory = Path(tmp)
        core = directory / 'src/core'
        core.mkdir(parents=True)
        for filename in ('reorder.h', 'reorder_learn.h'):
            source = (ROOT / 'src/core' / filename).read_text()
            if filename == header:
                assert source.count(before) == 1, (name, 'mutation anchor')
                source = source.replace(before, after)
            (core / filename).write_text(source)
        for target in ('build/reorderlearn-unit', 'build/reorderlearn-db0-unit'):
            dry = subprocess.check_output(['make', '-Bn', target], cwd=ROOT, text=True)
            commands = [shlex.split(line) for line in dry.splitlines()
                        if 'tests/reorderlearn_unit.cc' in line and ' -o ' in line]
            assert len(commands) == 1, (target, 'unit compile command')
            command = commands[0]
            command[command.index('-o') + 1] = str(directory / 'unit')
            command[1:1] = ['-I' + str(directory), '-iquote', str(ROOT / 'src/core')]
            with (directory / 'build.log').open('w') as log:
                result = subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT)
            if result.returncode:
                raise SystemExit((directory / 'build.log').read_text())
            result = subprocess.run([str(directory / 'unit')], cwd=ROOT,
                                    text=True, capture_output=True, timeout=30)
            assert result.returncode == 1 and assertion in result.stderr, (
                name, target, result.returncode, result.stdout, result.stderr)
            print(f'PASS negative control {name} {target}: {assertion}', flush=True)
