#!/usr/bin/env python3
"""Small deterministic serverless busy-script matrix and strict deletion controls."""
import argparse
from pathlib import Path
import re
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def controls():
    source = (ROOT / 'src/core/io_loop.h').read_text()
    source = re.sub(r'#include "([^"]+)"',
                    lambda m: '#include "' + str((ROOT / 'src/core' / m[1]).resolve()) + '"', source)
    busy = (ROOT / 'src/core/script_busy.inc').read_text()
    for name, old, new in (
        ('no-pass', '        if (script_busy_active_) return;', '        return; // restricted pass removed'),
        ('own-client', 'c && c != script_busy_client_ && c->ifid_thread()', 'c && c->ifid_thread()'),
        ('no-reap', 'ring_.submit_and_reap();', 'ring_.submit();'),
    ):
        assert busy.count(old) == (2 if name == 'no-reap' else 1), (name, 'anchor drift')
        out = ROOT / 'build/scriptbusy-controls' / name
        out.mkdir(parents=True, exist_ok=True)
        (out / 'script_busy.inc').write_text(busy.replace(old, new))
        (out / 'io_loop.h').write_text(source.replace(
            str(ROOT / 'src/core/script_busy.inc'), str(out / 'script_busy.inc')))
    (ROOT / 'build/scriptbusy-controls/stamp').touch()


def run():
    count = 0
    for binary in ('scriptbusy-unit', 'scriptbusy-db0-unit'):
        for mode in ('1s', '2s', 'read-local', 'reorder', 'combined'):
            for kind in ('eval', 'function'):
                for case in ('fresh', 'behind', 'full', 'remote'):
                    result = subprocess.run([str(ROOT / 'build' / binary), mode, kind, case],
                                            capture_output=True, text=True, timeout=8)
                    if result.returncode != 0:
                        raise SystemExit(f'{binary} {mode} {kind} {case}: {result.returncode}\n{result.stdout}{result.stderr}')
                    count += 1
            for case in ('written', 'short', 'multi', 'transport', 'local', 'handoff', 'reply', 'taskrun'):
                result = subprocess.run([str(ROOT / 'build' / binary), mode, 'eval', case],
                                        capture_output=True, text=True, timeout=8)
                if result.returncode != 0:
                    raise SystemExit(f'{binary} {mode} {case}: {result.returncode}\n{result.stdout}{result.stderr}')
                count += 1
    for name, code, message in (
        ('no-pass', -signal.SIGALRM, None),
        ('own-client', 1, 'FAIL scriptbusy: script connection pipeline stays unread'),
        ('no-reap', 1, 'FAIL scriptbusy: taskrun entry makes a same-thread KILL visible'),
    ):
        for suffix in ('', '-db0'):
            result = subprocess.run([str(ROOT / f'build/scriptbusy-{name}{suffix}-unit'), '1s', 'eval', 'taskrun' if name == 'no-reap' else 'fresh'],
                                    capture_output=True, text=True, timeout=8)
            if result.returncode != code or (message and message not in result.stderr):
                raise SystemExit(f'control {name}{suffix}: unexpected {result.returncode}\n{result.stdout}{result.stderr}')
            count += 1
    print(f'PASS scriptbusy: {count} strict serverless outcomes (both images, five modes, deletion controls)')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--emit-controls', action='store_true')
    args = parser.parse_args()
    controls() if args.emit_controls else run()
