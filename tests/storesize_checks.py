#!/usr/bin/env python3
"""Emit cold-walk instrumentation; never starts a server or a benchmark."""
import source_tokens as cpp
import argparse
import subprocess
import sys
from pathlib import Path


def instrument(source, output):
    text = cpp.read(Path(source))
    anchor = 'namespace tomo {'
    assert text.count(anchor) == 1
    text = text.replace(anchor, anchor + '\nuint64_t storesize_walk_slots = 0, storesize_walk_objects = 0;\n', 1)
    # Where the walk of each function begins, and the start of what it does with an object.
    for name, first, visit in (
            ('multidb_size', 'if constexpr (kSingleDatabase) {\n        shard.store().for_each(count);',
             'const auto count = [&](KvObj* object) {'),
            ('multidb_stats', 'shard.store().for_each([&](KvObj* object) {', 'shard.store().for_each([&](KvObj* object) {')):
        start, _, end = cpp.function_span(text, name)
        body = text[start:end]
        assert body.count(first) == body.count(visit) == 1, name
        body = body.replace(visit, visit + '\n        ++storesize_walk_objects;', 1)
        body = body.replace(first.split('\n')[0] if first != visit else visit,
                            'storesize_walk_slots += shard.store().capacity();\n    ' +
                            (first.split('\n')[0] if first != visit else visit), 1)
        text = text[:start] + body + text[end:]
    Path(output).parent.mkdir(parents=True, exist_ok=True)
    Path(output).write_text(text)


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] in ('check', 'check-all'):
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
        from storesize_artifacts import pad
        unit = Path(sys.argv[2]).resolve()
        positive_args = [] if sys.argv[1] == 'check-all' else ['--db0-only']
        subprocess.run([str(unit), *positive_args], check=True)
        control = unit.with_name(unit.name + '-pad')
        print(pad(unit, control), flush=True)
        subprocess.run([str(control), '--legacy'], check=True)
        rejected = subprocess.run([str(control), *positive_args], capture_output=True, text=True)
        assert rejected.returncode == 1 and 'FAIL storesize: monitor route' in rejected.stderr, rejected
        print('PASS negative control: restored census route fails the exact monitor-route assertion')
        sys.exit(0)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source')
    parser.add_argument('output')
    args = parser.parse_args()
    instrument(args.source, args.output)
