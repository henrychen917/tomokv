#!/usr/bin/env python3
"""Some tests run a few lines of the server outside of it. Such a copy stands between "// As in FILE:" and
"// (tests/source_excerpts.py compares)". Every one of them has to be in FILE, word for word."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
COPY = re.compile(r'// As in (\S+):\n(.*?)[ \t]*// \(tests/source_excerpts\.py compares\)', re.S)


def words(text):
    return ' '.join(re.sub(r'//[^\n]*', '', text).split())


def check(files, read):
    """The number of copies, and those whose source no longer has them."""
    count, wrong = 0, []
    for file in files:
        for name, copy in COPY.findall(file.read_text()):
            count += 1
            if words(copy) not in words(read(name)):
                wrong.append(f'{file.relative_to(ROOT)}: no longer as in {name}:\n{copy}')
    return count, wrong


if __name__ == '__main__':
    tests = sorted((ROOT / 'tests').glob('*.cc'))
    count, wrong = check(tests, lambda name: (ROOT / name).read_text())
    print(*wrong, sep='\n', end='')
    # The comparison itself: it has to notice a source without the lines.
    if wrong or not count or len(check(tests, lambda name: '')[1]) != count:
        sys.exit(1)
    print(f'PASS {count} copies of server lines are current')
