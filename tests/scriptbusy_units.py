#!/usr/bin/env python3
"""Small deterministic serverless busy-script matrix and strict deletion controls."""
import source_tokens as cpp
import argparse
from pathlib import Path
import re
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def controls():
    def render(name):
        parent = ROOT / 'src/core'
        return re.sub(r'#include "([^"]+)"',
                      lambda m: '#include "' + str((parent / m[1]).resolve()) + '"',
                      cpp.read(parent / name))

    source = render('io_loop.h')
    busy = render('script_busy.inc')
    for name, edits in (
        ('no-pass', [('        if (script_busy_active_) return;', '        return; // restricted pass removed', 1)]),
        ('own-client', [('c && c != script_busy_client_ && c->ifid_thread()', 'c && c->ifid_thread()', 1)]),
        ('no-reap', [('ring_.submit_and_reap();', 'ring_.submit();', 2)]),
        # The frame of a local command is consumed after its handler again, as before the repair.
        ('late-advance', [('            c->advance_parse(consumed);\n            if (!refused) {',
                           '            if (!refused) {', 1),
                          ('            script_busy_finish(c, *op);\n            if (c->closing()',
                           '            c->advance_parse(consumed);\n            script_busy_finish(c, *op);\n'
                           '            if (c->closing()', 1)]),
    ):
        text = busy
        for old, new, count in edits:
            assert text.count(old) == count, (name, 'anchor drift')
            text = text.replace(old, new)
        out = ROOT / 'build/scriptbusy-controls' / name
        out.mkdir(parents=True, exist_ok=True)
        (out / 'script_busy.inc').write_text(text)
        (out / 'io_loop.h').write_text(source.replace(
            str(ROOT / 'src/core/script_busy.inc'), str(out / 'script_busy.inc')))
    (ROOT / 'build/scriptbusy-controls/stamp').touch()


def run():
    count = 0
    for binary in ('scriptbusy-unit', 'scriptbusy-db0-unit'):
        for mode in ('1s', 'read-local', 'reorder', 'combined'):
            for kind in ('eval', 'function'):
                for case in ('fresh', 'behind', 'full', 'remote'):
                    result = subprocess.run([str(ROOT / 'build' / binary), mode, kind, case],
                                            capture_output=True, text=True, timeout=8)
                    if result.returncode != 0:
                        raise SystemExit(f'{binary} {mode} {kind} {case}: {result.returncode}\n{result.stdout}{result.stderr}')
                    count += 1
            for case in ('written', 'short', 'multi', 'transport', 'local', 'quit', 'handoff', 'reply', 'taskrun'):
                result = subprocess.run([str(ROOT / 'build' / binary), mode, 'eval', case],
                                        capture_output=True, text=True, timeout=8)
                if result.returncode != 0:
                    raise SystemExit(f'{binary} {mode} {case}: {result.returncode}\n{result.stdout}{result.stderr}')
                count += 1
    for name, code, message in (
        ('no-pass', -signal.SIGALRM, None),
        ('own-client', 1, 'FAIL scriptbusy: script connection pipeline stays unread'),
        ('no-reap', 1, 'FAIL scriptbusy: taskrun entry makes a same-thread KILL visible'),
        ('late-advance', 1, 'FAIL scriptbusy: QUIT while busy consumes its frame once'),
    ):
        for suffix in ('', '-db0'):
            result = subprocess.run([str(ROOT / f'build/scriptbusy-{name}{suffix}-unit'), '1s', 'eval',
                                     {'no-reap': 'taskrun', 'late-advance': 'quit'}.get(name, 'fresh')],
                                    capture_output=True, text=True, timeout=8)
            if result.returncode != code or (message and message not in result.stderr):
                raise SystemExit(f'control {name}{suffix}: unexpected {result.returncode}\n{result.stdout}{result.stderr}')
            count += 1
    print(f'PASS scriptbusy: {count} strict serverless outcomes (both images, four modes, deletion controls)')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--emit-controls', action='store_true')
    args = parser.parse_args()
    controls() if args.emit_controls else run()
