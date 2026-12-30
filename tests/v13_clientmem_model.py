#!/usr/bin/env python3
"""Every order of steps of a shortage of reply memory, on the real headers, and then once more with
each rule taken out: every one of those has to break (docs/design/reply-memory.md)."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
BUDGET, SHORTAGE = 'src/core/client_budget.h', 'src/net/reply_shortage.h'
RULES = [   # name, file, text of the rule, what stands there without it
    ('what is coming back counts', BUDGET,
     'owed - std::min(owed, output_limit::shortage.coming.load(std::memory_order_seq_cst));', 'owed;'),
    ('all workers put down their figures first', BUDGET,
     'out.complete &= !local_[i] || reported_[i] == round;', ';'),
    ('never more than clients hold', SHORTAGE, 'owes > std::max(old, held.load(std::memory_order_relaxed)) ||', ''),
    ('nobody can go: nothing more is lent', SHORTAGE, '(nobody.load(std::memory_order_relaxed) &&\n', '(false &&\n'),
    ('memory that did not come back is asked for again', SHORTAGE,
     'if (storage.owed() > coming.load(std::memory_order_seq_cst)) open();\n    }\n    void open', '}\n    void open'),
    ('a reading that does not cover the loan leaves the limit', SHORTAGE, 'if (can_give < storage.owed()) return;', ''),
    ('a round without a reason ends', BUDGET, 'settled_ && settled_) s.finish();', 'settled_ && settled_) {}'),
    ('the debt is that of the figures', BUDGET, 'std::min(asked_, missing());', 'missing();'),
    ('values on loan do not count', BUDGET, 'cap ? item.bytes : item.worth();', 'item.bytes;'),
    ('NO-EVICT', BUDGET, 'item.closing || item.exempt ||', 'item.closing ||'),
    ('memory that is back already counts', BUDGET, 'output_limit::follow(can_give);', ''),
    ('the one who has the largest gets the turn', BUDGET, 's.chosen.store(best->owner, std::memory_order_release);', ';'),
    ('a round looks once more when it ends', None, None, '-DHANDSHAKE_OFF=true'),
]


def run(directory, name, path=None, old=None, new=None):
    tree = directory / 'tree'
    if tree.exists(): shutil.rmtree(tree)
    for part in ('src/base/accounting.h', BUDGET, SHORTAGE, 'tests/v13_clientmem_model.cc'):
        (tree / part).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(ROOT / part, tree / part)
    if path:
        text = (tree / path).read_text()
        assert text.count(old) == 1, f'{name}: the rule is not in {path} as it is written here'
        (tree / path).write_text(text.replace(old, new))
    flag = new if new and new.startswith('-D') else '-DHANDSHAKE_OFF=false'
    subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++20', '-O2', '-w', flag, '-I.',
                    'tests/v13_clientmem_model.cc', '-o', 'model'], cwd=tree, check=True)
    done = subprocess.run(['./model'], cwd=tree, capture_output=True, text=True)
    return done.returncode, (done.stdout.strip() or done.stderr.strip()).splitlines()[-1]


def main():
    failures = 0
    with tempfile.TemporaryDirectory() as d:
        code, line = run(Path(d), 'the rule')
        print(f'the rule: {line}', flush=True)
        failures += code != 0
        for name, path, old, new in RULES:
            code, line = run(Path(d), name, path, old, new)
            print(f'without "{name}": {line}', flush=True)
            failures += code == 0 or 'BROKEN' not in line
    print(f'v13_clientmem_model: {failures} failed checks')
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
