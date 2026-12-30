#!/usr/bin/env python3
"""docs/CONSTANTS.md names every fixed number of the server, without a server.

Check scalar constexpr and inline const declarations with arithmetic or numeric literals, including
shifted capacities and bit positions. --list gives every site, including names reused
in different classes. The formulas and literals inside functions still need review.
"""
from pathlib import Path
import re
import sys
import tempfile

import source_tokens as cpp

ROOT = Path(__file__).resolve().parents[1]
TABLE = ROOT / 'docs/CONSTANTS.md'
# Written by a tool from other files of src/, so whatever they define is found there.
GENERATED = re.compile(r'(_generated\.(h|inc)|core/reorder\.cc|core/strict_order_r7\.inc)$')
NUMBER = re.compile(r'^(?:0[xX][0-9a-fA-F\']+|0[bB][01\']+|[0-9][0-9\']*(?:\.[0-9]*)?(?:[eE][+-]?[0-9]+)?|\.[0-9]+)[a-zA-Z]*$')
NOT_NUMBERS = {'bool', 'string_view'}


def own_numbers(init):
    # A shifted one can be a capacity (OpenWrites::kMost) just as easily as a flag.
    # A product of two named widths can introduce a new bound (HashReadView::kOneGo).
    if any(NUMBER.fullmatch(t) or t in ('+', '-', '*', '/', '%', '<<', '>>') for t in init):
        return init
    return []


def definitions(text):
    """(name, numbers, offset) of each constant of an arithmetic type."""
    code = cpp.lex(text)
    words = [t.text for t in code]

    def initializer(at):
        if at >= len(words): return False
        if words[at] in ('=', '{'): return True
        if words[at] != '(': return False
        # Direct initialization can start with a number or a sign. A function
        # parameter cannot. Do not count literals in a function's arguments or body.
        return at + 1 < len(words) and (NUMBER.fullmatch(words[at + 1]) or words[at + 1] in ('+', '-', '~'))

    for i, word in enumerate(words):
        if word != 'constexpr' and not (word == 'const' and i and words[i - 1] == 'inline'): continue
        if i and words[i - 1] == 'if': continue
        end = i
        while end < len(words) and words[end] not in (';', '{', '(', '='): end += 1
        if not initializer(end): continue
        head, name = words[i + 1:end], words[end - 1]
        if len(head) < 2 or NOT_NUMBERS & set(head) or '*' in head or '&' in head or ']' in head or not re.fullmatch(r'[a-zA-Z_]\w*', name): continue
        # One declaration can define several: a = 1, b = 2;
        at, depth, init = end + (words[end] == '='), 0, []
        while at < len(words):
            token = words[at]
            if token in '([{': depth += 1
            elif token in ')]}': depth -= 1
            if depth == 0 and token in (',', ';'):
                yield name, own_numbers(init) if '[' not in init[:1] else [], code[i].start
                if token == ';': break
                if not initializer(at + 2): break
                name, init = words[at + 1], []
                at += 2 + (words[at + 2] == '=')
                continue
            init.append(token)
            at += 1


def constants(root):
    files = [p for p in sorted((root / 'src').rglob('*')) if p.suffix in ('.h', '.cc', '.inc') and not GENERATED.search(str(p))]
    if len(files) < 100: raise SystemExit(f'only {len(files)} source files found')
    found = {}
    for path in files:
        text = path.read_text(errors='replace')
        for name, numbers, offset in definitions(text):
            if numbers:
                found.setdefault(name, []).append((f'{path.relative_to(root)}:{text.count(chr(10), 0, offset) + 1}', ' '.join(numbers)))
    if len(found) < 100: raise SystemExit(f'only {len(found)} constants found: has the way they are written changed?')
    return found


def check(root, table):
    found, document = constants(root), table.read_text()
    named = set(re.findall(r'`(\w+)`', document))
    errors = [f'{places[0][0]}: {name} = {places[0][1]} is not in {table.name}' for name, places in sorted(found.items()) if name not in named]
    # Names of constants are written kLikeThis or are in the list of a group. Others in backticks can be anything.
    gone = {n for n in re.findall(r'`(k[A-Z]\w+)`', document)} - set(found)
    if gone:
        source = ' '.join(p.read_text(errors='replace') for p in (root / 'src').rglob('*') if p.suffix in ('.h', '.cc', '.inc'))
        errors += [f'{table.name} names {n}, which src/ does not have' for n in sorted(gone) if not re.search(rf'\b{n}\b', source)]
    return found, errors


def self_test():
    """The test sees a new number, a changed way to write one, and a constant that is gone."""
    sample = '''
    inline constexpr uint32_t kSlots = 1024; static constexpr uint8_t kFlag = 1u << 3; constexpr bool kOn = true;
    constexpr uint64_t kBit = uint64_t{1} << 40; static constexpr double near = 1.2, far = 4; // constexpr int no = 7;
    constexpr int same = kSlots; constexpr char text[] = "a 9"; if constexpr (x) { int y = 12; }
    template <int N> constexpr int f(int a) { return a * 100; }
    constexpr int g(int a = 7); constexpr int kDirect(0x40), kOff(-1); constexpr unsigned char kWidth(8);
    constexpr auto kCap = 1u << 15; static constexpr int kBrace{31}; constexpr auto kArea = width * width;
    inline const size_t kPages = 3 * page; constexpr size_t kBytes = 4 * 1024 * 1024;'''
    got = {name for name, numbers, _ in definitions(sample) if numbers}
    want = {'kSlots', 'kFlag', 'kBit', 'near', 'far', 'kPages', 'kBytes', 'kCap', 'kBrace', 'kArea',
            'kDirect', 'kOff', 'kWidth'}
    if got != want: raise SystemExit(f'self-test: found {sorted(got)}, expected {sorted(want)}')
    with tempfile.TemporaryDirectory() as d:
        root = Path(d)
        (root / 'src').mkdir()
        for i in range(120): (root / f'src/a{i}.h').write_text(f'constexpr int kNumber{i} = {i + 2};\n')
        table = root / 'table.md'
        table.write_text(' '.join(f'`kNumber{i}`' for i in range(119)) + ' `kGone`\n')
        errors = check(root, table)[1]
        if len(errors) != 2 or 'kNumber119' not in errors[0] or 'kGone' not in errors[1]: raise SystemExit(f'self-test: {errors}')


def main():
    self_test()
    if sys.argv[1:] == ['--list']:
        for name, places in sorted(constants(ROOT).items(), key=lambda x: x[1][0][0]):
            for path, numbers in places: print(f'{path:46} {name} = {numbers}')
        return 0
    found, errors = check(ROOT, TABLE)
    for text in errors: print('FAIL', text)
    print(f'{len(found)} constants, {len(errors)} errors')
    return bool(errors)


if __name__ == '__main__':
    sys.exit(main())
