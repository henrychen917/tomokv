"""The rule of the stepped table (src/store/stepped_table.h), in every order of writes on small tables.

tests/v13_tables_model.cc runs the real header. It must pass with the header as it is and with the
two numbers that hurry it along scaled down (one slot per write, tables from two slots), where every
size is within reach of a few members. Then each rule is taken out of a copy of the header in turn,
and each removal must fail: a rule that can go is no rule. An edit has to find its text exactly once,
so that header and model cannot drift apart. The proof for any size is in docs/design/tables-and-collections.md.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

ONE_SLOT = ('inline constexpr uint32_t kSlotsPerWrite = 8;', 'inline constexpr uint32_t kSlotsPerWrite = 1;')
FROM_TWO = ('inline constexpr uint32_t kMinCapacity = 8;', 'inline constexpr uint32_t kMinCapacity = 2;')
SMALL = [ONE_SLOT, FROM_TWO]

HOLDS = [
    ('as it is', []),
    ('one slot per write is enough where the room does not ask for more', [ONE_SLOT]),
    ('one slot per write, tables from two slots', SMALL),
]
BREAKS = [
    ('no more slots per write when the room asks for them',
     [('advance(std::max(table_rule::kSlotsPerWrite, (left + room - 1) / room), moved);',
       'advance(table_rule::kSlotsPerWrite + 0 * (left / room), moved);')]),
    ('an insertion does nothing for a change',
     [('step(used < grow_at_ ? grow_at_ - used : 1, moved);', '')]),
    ('a removal does nothing for a change',
     [('if (changing()) step(size_ >= shrink_at_ ? size_ - shrink_at_ + 1 : 1, moved);', '')]),
    ('a removal counts the room of insertions',
     [('if (changing()) step(size_ >= shrink_at_ ? size_ - shrink_at_ + 1 : 1, moved);',
       'if (changing()) step(std::max(1u, grow_at_ - size_ - front().tombs), moved);')]),
    ('a lookup asks the front table only',
     [('        if (__builtin_expect(!changing(), true)) return npos;\n', '        return npos;\n')]),
    ('a lookup by pointer asks the front table only',
     [('if (slot || __builtin_expect(!changing(), true)) return slot;', 'return slot;')]),
    ('a removed slot is free at once',
     [('            Kind::bury(table.at[at]);\n            ++table.tombs;\n',
       '            Kind::clear(table.at[at]);\n')]),
    ('a slot whose member moved on is free',
     [('            Kind::bury(slot);  // probes of this table go on past it\n            ++from.tombs;\n',
       '            Kind::clear(slot);\n')]),
    ('the freed tombstones before a slot go on counting',
     [('                --table.tombs;\n            }\n        } else {', '            }\n        } else {')]),
    ('the first slot that is not live ends a probe',
     [('            if (Kind::free(slot)) return nullptr;\n', '            if (!Kind::live(slot)) return nullptr;\n')]),
    ('a table that lost its members stays',
     [('if (__builtin_expect(size_ <= shrink_at_, false) && size_ && !changing()) {', 'if (false) {')]),
    ('a table is left when it is half used',
     [('capacity * kLoadPct / 400 : 0', 'capacity * kLoadPct / 200 : 0')]),
    ('the next table is as small as the members allow',
     [('std::bit_ceil(std::max<uint64_t>(2 * live, kMinCapacity))', 'std::bit_ceil(std::max<uint64_t>(live, kMinCapacity))')]),
    ('a walk follows the smaller of two tables only',
     [('            slots += scan_home(large, static_cast<uint32_t>(cursor & wide), fn);\n', '')]),
    ('a walk follows the larger of two tables only',
     [('        slots += scan_home(small, static_cast<uint32_t>(cursor & narrow), fn);\n', '')]),
    ('a walk takes one home of the larger table per step',
     [('while (cursor & (narrow ^ wide));', 'while (false);')]),
    ('a walk goes by slots and not by homes',
     [('(static_cast<uint32_t>(Kind::home(table.at[at])) & mask) == home)', 'at == home)')]),
    ('both tables have one mark',
     [('next.mark = front().mark ^ kMark;', 'next.mark = front().mark;')]),
]


def scan_order():
    """The walk's order, from the store itself."""
    text = (ROOT / 'src/store/flatstore.h').read_text()
    out = ''
    for name in ('scan_cursor_reverse_bits', 'scan_cursor_next'):
        found = re.findall(r'^inline uint64_t %s\([^)]*\) \{\n.*?^\}\n' % name, text, re.S | re.M)
        assert len(found) == 1, name + ' in flatstore.h'
        out += found[0]
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    p.add_argument('--jobs', type=int, default=len(os.sched_getaffinity(0)))
    args = p.parse_args()
    header = (ROOT / 'src/store/stepped_table.h').read_text()
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / 'base').symlink_to(ROOT / 'src/base')

        def leg(number, edits):
            text = header
            for old, new in edits:
                assert text.count(old) == 1, f'{text.count(old)} times in stepped_table.h: {old}'
                text = text.replace(old, new)
            where = tmp / f'leg{number}'
            where.mkdir()
            (where / 'stepped_table.h').write_text(text.replace('"../base/alloc.h"', f'"{ROOT}/src/base/alloc.h"'))
            (where / 'scan_order.h').write_text(scan_order())
            image = where / 'model'
            # The edited table comes first. Resolve its unchanged pin headers in the source tree.
            built = subprocess.run([args.cxx, '-std=c++20', '-O2', '-w', f'-I{where}', f'-I{ROOT}/src/store',
                                    str(ROOT / 'tests/v13_tables_model.cc'), '-o', str(image)],
                                   capture_output=True, text=True)
            if built.returncode: return None, built.stderr[-2000:]
            try:
                run = subprocess.run([str(image)], capture_output=True, text=True, timeout=600)
            except subprocess.TimeoutExpired:
                return None, 'no end within 600 s'
            return run.returncode, run.stdout

        legs = [(name, edits, 0) for name, edits in HOLDS] + [(name, SMALL + edits, 1) for name, edits in BREAKS]
        with ThreadPoolExecutor(args.jobs) as pool:
            results = list(pool.map(lambda x: leg(x[0], x[1][1]), enumerate(legs)))
    for (name, _, wanted), (code, text) in zip(legs, results):
        ok = code == wanted
        failed += not ok
        lines = text.strip().split('\n')
        if wanted == 0:
            print(f"{'PASS' if ok else 'FAIL'} the rule holds: {name}")
            print('\n'.join('     ' + line for line in lines))
        else:
            first = next((x.split(': ', 1)[-1] for x in lines if x.startswith('FAIL')), lines[-1])
            print(f"{'PASS' if ok else 'FAIL'} taken out: {name} -> {first if ok else 'nothing broke, or: ' + lines[-1]}")
    print(f'tables model: {len(legs) - failed}/{len(legs)}')
    return failed != 0


if __name__ == '__main__':
    sys.exit(main())
