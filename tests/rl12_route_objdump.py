#!/usr/bin/env python3
"""Record broad-admission instructions in every linked ordinary parser.

These are static instruction inventories, not instructions/request measurements.
Only POST is checked: PRE/reference retain the before evidence without imposing
the new flag representation on historical images. No server is executed.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess


PARSER = re.compile(
    r'IoLoop::(?:r7_)?parse_and_dispatch<(?:false|true), (?:0|32)u(?:, false)?>'
    r'\(tomo(?:_db0)?::Client\*\)>:')
BIT = re.compile(r'\bbt\s+\$0x25,|\btestb?\s+\$0x20,0x14\(')
OLD_CALLS = ('command_is_broad_route', 'command_is_publish', 'BroadOrderPublication')


def inspect(arm, path):
    path = Path(path).resolve()
    asm = subprocess.check_output(['objdump', '-Cd', '--no-show-raw-insn', str(path)], text=True)
    result = dict(arm=arm, path=str(path), sha256=hashlib.sha256(path.read_bytes()).hexdigest(), parsers=[])
    for block in re.split(r'\n(?=[0-9a-f]+ <)', asm):
        lines = block.splitlines()
        if not lines or not PARSER.search(lines[0]):
            continue
        name, body = lines[0], lines[1:]
        calls = [line for line in body if re.search(r'\bcall\b', line)]
        bits = [i for i, line in enumerate(body) if BIT.search(line)]
        if arm == 'POST':
            assert bits, 'missing admission bit: ' + name
            assert not any(any(key in line for key in OLD_CALLS) for line in calls), name
            # The first admission branch skips directly to the keyed path. Any
            # second classification test belongs to its broad/Publish successor.
            assert re.search(r'\bj(?:b|ae|e|ne)\b', body[bits[0] + 1]), name
        result['parsers'].append(dict(
            name=name,
            static_body_instructions=sum(bool(re.match(r'\s*[0-9a-f]+:', line)) for line in body),
            classification_tests=[body[max(0, i - 2):i + 3] for i in bits],
            relevant_calls=[line for line in calls if any(key in line for key in
                            (*OLD_CALLS, 'command_broad_arguments', 'resp_parse_t<'))]))
    assert len(result['parsers']) == 12, (arm, len(result['parsers']))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--post', required=True)
    parser.add_argument('--pre')
    parser.add_argument('--reference')
    parser.add_argument('--output', required=True)
    args = parser.parse_args()
    rows = [inspect(arm, path) for arm, path in
            [('public117', args.reference), ('PRE', args.pre), ('POST', args.post)] if path]
    Path(args.output).write_text(json.dumps(rows, indent=2) + '\n')
    print('PASS linked classification: 12 parsers/arm, plain split/fused + R7 fused, TLS/plain, DB/DB0')


if __name__ == '__main__':
    main()
