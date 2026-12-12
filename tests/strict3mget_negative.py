#!/usr/bin/env python3
"""Build seeded-defect negative-controls of the real owner fixture and require failure.

Run after strictplumb-fixture/strictplumb-atomic have been built. Only the
fixture translation unit changes; all production support objects are shared.
No server or load generator is started.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CONTROLS = [
    ('bundle', 'NO_VALIDATION', 'strict3mget-instant', 'first mixed collect MUST NOT be accepted'),
    ('physical-marker', 'PHYSICAL_MARKER', 'strict3mget-visible', 'changed visible identity MUST reject'),
    ('publication-cut', 'PUBLICATION_CUT', 'strict3mget-current', 'versioned read samples CURRENT M'),
    ('no-fallback', 'NO_FALLBACK', 'strict3mget-hot', 'hot-writer livelock'),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--cores', default='0-111')
    args = parser.parse_args()
    out = args.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    plan = subprocess.check_output(['make', '-C', str(ROOT), '-f', 'tests/strictplumb_fixture.mk',
                                    '-B', '-n', 'strictplumb-atomic'], text=True)
    compile_cmd = next(shlex.split(line) for line in plan.splitlines()
                       if line.startswith('g++ ') and '-c tests/atomic_survivors_unit.cc ' in line)
    link_cmd = next(shlex.split(line) for line in plan.splitlines()
                    if line.startswith('g++ ') and '-c ' not in line and '/atomic-unit ' in line)
    old_obj = compile_cmd[compile_cmd.index('-o') + 1]
    def check(control):
        name, macro, witness, expected = control
        base = out / ('negative-control-' + name)
        obj, binary = base.with_suffix('.o'), base.with_suffix('.unit')
        build = list(compile_cmd)
        build.insert(1, '-DTOMO_STRICT3_READ_' + macro)
        build[build.index('-o') + 1] = str(obj)
        link = [str(obj) if arg == old_obj else arg for arg in link_cmd]
        link[link.index('-o') + 1] = str(binary)
        with base.with_suffix('.build.log').open('w') as log:
            for command in (build, link):
                log.write(shlex.join(command) + '\n'); log.flush()
                subprocess.run(['taskset', '-c', args.cores, *command], cwd=ROOT,
                               stdout=log, stderr=subprocess.STDOUT, check=True)
        run = subprocess.run(['taskset', '-c', args.cores, str(binary), witness, '1s', '1'],
                             cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             text=True, timeout=20)
        base.with_suffix('.witness.log').write_text(run.stdout)
        assert run.returncode != 0 and expected in run.stdout, (name, run.returncode, run.stdout)
        result = dict(name='negative-control-' + name, status='PASS', witness=witness,
                      expected_failure=expected, returncode=run.returncode, binary=str(binary),
                      sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
        print(json.dumps(result), flush=True)
        return result
    with ThreadPoolExecutor(max_workers=2) as pool:
        results = list(pool.map(check, CONTROLS))
    (out / 'result.json').write_text(json.dumps(results, indent=2) + '\n')


if __name__ == '__main__':
    main()
