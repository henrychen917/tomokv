#!/usr/bin/env python3
"""Restore the old payload readers in an isolated tree; run via lk-build only.

PROT_NONE makes the poisoned read observable as SIGSEGV, without relying on
ASan's treatment of an invalid bool or on LeakSanitizer's ptrace support.
"""
from pathlib import Path
import shlex
import shutil
import resource
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/gatefix-payload-controls'


def main():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    OUT.mkdir(parents=True, exist_ok=True)
    for image in ('unit', 'db0-unit'):
        dest = OUT / image
        for directory in ('src', 'tests'):
            shutil.copytree(ROOT / directory, dest / directory, dirs_exist_ok=True)
        if not (dest / 'third_party').exists():
            (dest / 'third_party').symlink_to(ROOT / 'third_party', target_is_directory=True)
        source = dest / 'src/cmd/scatter_engine.inc'
        text = source.read_text()
        guard = 'if (!task.client || task.op_id == UINT64_MAX || !task.scatter || op.has_blocking_state())'
        assert text.count(guard) == 2
        text = text.replace(guard + '\n        return false;\n', '')
        text = text.replace(guard + '\n        return 0;\n', 'if (!task.scatter) return 0;\n')
        source.write_text(text)
        source = dest / 'src/core/ex_loop.h'
        text = source.read_text()
        guard = 'if (!task.scatter || !task.client || task.op_id == UINT64_MAX) continue;'
        assert text.count(guard) == 1
        # The original classifier did not need an Op. Keep the new signature but
        # use a dummy argument so the control restores its original read order.
        text = text.replace(guard, 'if (!task.scatter) continue;')
        text = text.replace('const Op& op = task.client->rob().at(task.op_id);\n            if (xshard_weave_unit(task, op))',
                            'Op op;\n            if (xshard_weave_unit(task, op))')
        source.write_text(text)
        target = 'build/gatefix-payload-' + image
        recipe = subprocess.check_output(['make', '-n', '-B', target], cwd=ROOT, text=True)
        command = next(shlex.split(line) for line in recipe.splitlines()
                       if line.startswith('g++ ') and ' tests/gatefix_payload_unit.cc ' in line)
        command[command.index('tests/gatefix_payload_unit.cc')] = str(dest / 'tests/gatefix_payload_unit.cc')
        command.insert(command.index('-I.'), '-I' + str(dest))
        command[command.index('-o') + 1] = str(dest / 'negative')
        with (dest / 'build.log').open('w') as log:
            result = subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT)
        assert result.returncode == 0, dest / 'build.log'
        with (dest / 'run.log').open('w') as log:
            result = subprocess.run([str(dest / 'negative')], cwd=ROOT,
                                    stdout=log, stderr=subprocess.STDOUT)
        assert result.returncode == -signal.SIGSEGV, (image, result.returncode, dest / 'run.log')
        print(f'PASS {image} old-order negative control: poisoned payload read -> SIGSEGV', flush=True)


if __name__ == '__main__':
    main()
