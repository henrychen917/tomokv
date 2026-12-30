"""Inventory shipping functions on the lane without a second emit-relocs link.

Use R0's decoded displacements, DWARF translation units, and comparison format.
Keep objdump's labels on external references. A changed label or anonymous pool
offset is a target difference, with no claim of semantic equivalence.
"""
import argparse
from bisect import bisect_left
from pathlib import Path

import v13_r0_native as native


def inspect(path):
    image = native.sections(path)
    spans, _, units = native.code_identity(
        native.functions(path), native.translation_units(path), image)
    refs = native.references(path)
    addresses = sorted(refs)
    result = {}
    for key, (pc, length, section, binding, visibility) in spans.items():
        _, base, _, _, _, data = image[section]
        raw = data[pc-base:pc-base+length]
        native.require(len(raw) == length, key)
        masked, targets = bytearray(raw), []
        for pos in addresses[bisect_left(addresses, pc):bisect_left(addresses, pc + length)]:
            op, off, width, target, label, _ = refs[pos]
            native.require(raw[pos-pc:pos-pc+len(op)] == op, key)
            if pc <= target < pc + length:
                continue
            start = pos - pc + off
            masked[start:start+width] = bytes(width)
            targets.append((start, width, label))
        result[key] = (hex(pc), length, binding, visibility,
                       native.digest(raw), native.digest(masked), targets)
    return native.file_sha(path), units, result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('pre', 'post', 'report'):
        parser.add_argument(arg, type=Path)
    args = parser.parse_args()
    native.compare(args.report, inspect(args.pre), inspect(args.post))
