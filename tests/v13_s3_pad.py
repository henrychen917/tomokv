"""Relink an isolated S3 PRE as a PAD A behaviour twin at POST section bounds.

Run at the worktree root after building build/pre-scan with the same PRE
sources as build/tomokv-pre, saving its make output in build/pad-pre.log.
No image is executed. This only controls section size and start address.
"""
from pathlib import Path
import shlex
import subprocess

import v13_r0_identity as elf
from v13_d_w2_pad import positions, sections


def main():
    root = Path('build/pre-scan')
    binary = Path('build/tomokv-pad-a').absolute()
    pre, post = Path('build/tomokv-pre'), Path('build/tomokv')
    local = Path('build/tomokv')
    source, target = sections(root / local), sections(post)
    print('PRE relink input', elf.file_sha(root / local))
    print('PRE release input', elf.file_sha(pre))
    print('POST release input', elf.file_sha(post))
    original = sections(pre)
    for name, section in source.items():
        print(name, 'PRE rebuild identical bounds and bytes', section == original[name])
    print('PRE rebuild identical relative symbols', positions(pre) == positions(root / local))

    base = Path('build/strict_engine.ld')
    linker = binary.with_suffix('.ld')
    script = (root / base).read_text()
    head = '  .text           :'
    elf.require(script.count(head) == 1, 'unexpected .text declaration')
    script = script.replace(head, '  .text ' + hex(target['.text'][0]) + ' :')
    # PRE has a 64-byte-aligned long_yield_step. POST inlines it and
    # permits 16-byte alignment. Keep PRE's own alignment after a short
    # strict prefix, taking those bytes out of its tail.
    strict = '.tomokv_strict.text'
    address = target[strict][0]
    prefix = (source[strict][0] - address) % 64
    head = '  .tomokv_strict.text :\n  {'
    elf.require(script.count(head) == 1, 'unexpected strict declaration')
    script = script.replace(head, f'  {strict} {hex(address)} :\n  {{\n'
                            f'    FILL(0x90909090)\n    . += {prefix};')
    for name, tail in [('.text', '    *(.gnu.warning)'),
                       ('.tomokv_strict.text', '    *strict-engine/*(.rlfence)')]:
        delta = target[name][1] - source[name][1]
        if name == strict:
            delta -= prefix
        elf.require(delta > 0 and script.count(tail) == 1, name)
        script = script.replace(tail, tail + f'\n    FILL(0x90909090)\n    . += {delta};')
    linker.write_text(script)

    lines = Path('build/pad-pre.log').read_text().splitlines()
    for suffix in ('.default-layout', ''):
        matches = [line for line in lines if f' -o {local}{suffix} ' in line]
        elf.require(len(matches) == 1, 'one release link per image')
        command = shlex.split(matches[0])
        command[command.index('-o') + 1] = f'{binary}{suffix}'
        command[command.index(f'-Wl,-T,{base}')] = f'-Wl,-T,{linker}'
        subprocess.run(command, cwd=root, check=True)
    subprocess.run(['python3', 'tools/strict_engine_layout.py', 'check',
                    f'{binary}.default-layout', binary, '--json', f'{binary}.layout.json'],
                   check=True)
    for name, (address, size, data) in sections(binary).items():
        elf.require((address, size) == target[name][:2], name + ' POST bounds')
        extra = size - source[name][1]
        if name == strict:
            elf.require(data[:prefix] == b'\x90' * prefix, 'strict prefix')
            extra -= prefix
            print(name, 'prepended NOP bytes', prefix)
        elf.require(data[-extra:] == b'\x90' * extra, name + ' fill')
        print(name, hex(address), size, 'appended NOP bytes', extra)
    expected = sorted((section, symbol, offset + (prefix if section == strict else 0), *rest)
                      for section, symbol, offset, *rest in positions(root / local))
    elf.require(expected == positions(binary), 'relative symbol drift')
    print('PAD A behaviour twin at section bounds only, PRE offsets from aligned code', elf.file_sha(binary))


if __name__ == '__main__':
    main()
