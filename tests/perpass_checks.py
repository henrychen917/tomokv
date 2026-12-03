#!/usr/bin/env python3
"""Finite per-pass production schedules and precise source-removal controls."""
import argparse
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, default=ROOT / 'build/perpass-evidence/controls')
    a = p.parse_args(); out = a.output.resolve()
    assert out.is_relative_to(ROOT / 'build')
    out.mkdir(parents=True, exist_ok=True)
    cases = {
        'positive': None,
        'no-client-count': ('thread.h', 'client_pending_.fetch_add(1, std::memory_order_relaxed);',
                            '(void)0;', 'sample includes every family and quiet task lane'),
        'no-release-count': ('thread.h', 'release_pending_.fetch_add(1, std::memory_order_relaxed);',
                             '(void)0;', 'sample includes every family and quiet task lane'),
        'no-transfer-count': ('thread.h', 'transfer_pending_.fetch_add(1, std::memory_order_relaxed);',
                              '(void)0;', 'sample includes every family and quiet task lane'),
        'no-task-repair': ('thread.h', 'if (missing) task_notify_.restore(word, missing);',
                           '(void)missing;', 'one beat repairs both mask words'),
        'no-audit-take': ('thread.h', '(void)task_notify_.take(word);', '(void)word;',
                          'audit clears old bits and retains a new earlier-lane publication'),
    }
    cases.update({
        'no-slow-start-epoch': ('wblat.h',
            'thread->threads[0].routes.slow_epoch.fetch_add(1, std::memory_order_seq_cst);',
            '(void)0;', 'slow epoch wakes a cached idle owner'),
        'no-slow-end-epoch': ('wblat.h',
            'thread->threads[0].routes.slow_epoch.fetch_add(1, std::memory_order_release);',
            '(void)0;', 'slow end wakes a cached busy owner'),
        'no-epoch-cache': ('wblat.h', 'if (epoch == seen_slow_epoch) return;',
            '(void)epoch;', 'quiet epochs reuse the owner snapshot'),
    })
    receipts = []
    for name, mutation in cases.items():
        overlay = out / name; core = overlay / 'src/core'; core.mkdir(parents=True, exist_ok=True)
        for directory in (ROOT / 'src').iterdir():
            if directory.name != 'core':
                target = overlay / 'src' / directory.name
                if not target.exists(): target.symlink_to(directory)
        for file in (ROOT / 'src/core').iterdir():
            target = core / file.name
            if target.exists() or target.is_symlink(): target.unlink()
            if file.name != (mutation[0] if mutation else 'thread.h'):
                target.symlink_to(file); continue
            data = file.read_text()
            if mutation:
                _, old, new, _ = mutation
                assert data.count(old) == (3 if name == 'no-audit-take' else 1), name
                data = data.replace(old, new)
            target.write_text(data)
        epoch = mutation is not None and mutation[0] == 'wblat.h'
        test = 'wb_rule_completion_unit.cc' if epoch else 'perpass_unit.cc'
        binary = overlay / 'unit'
        command = ['g++', '-std=c++20', '-O2', '-g', '-Wall', '-Wextra', '-march=native',
                   '-pthread', '-DTOMO_JEMALLOC', '-I'+str(overlay), '-I'+str(ROOT), str(ROOT/'tests'/test),
                   '-o', str(binary), '-luring', '-lssl', '-lcrypto', '-ljemalloc']
        subprocess.run(command, check=True)
        result = subprocess.run([str(binary)] + (['wblat'] if epoch else []), text=True, capture_output=True, timeout=30)
        (overlay/'run.log').write_text(result.stdout+result.stderr)
        if mutation:
            prefix = 'FAIL wb-completion wblat: ' if epoch else 'FAIL perpass: '
            assert result.returncode == 1 and prefix+mutation[3] in result.stderr, (name,result)
        else:
            assert result.returncode == 0, result
        receipts.append(dict(case=name, exit=result.returncode,
                             expected_failure=mutation[3] if mutation else None))
        print('PASS', name, flush=True)
    (out/'receipt.json').write_text(json.dumps(receipts,indent=2)+'\n')


if __name__ == '__main__':
    main()
