"""PAD A size control. Relink the archived PRE after building both releases.

The two text ranges must match POST, with PRE's section-relative function
offsets. Report the residual placement differences instead of claiming isolation.
"""
from pathlib import Path
import shlex
import shutil
import subprocess

import v13_r0_identity as elf
from v13_d_w2_pad import sections, positions


def main():
    directory = Path('build/transport-base')
    pre = Path('build/tomokv-transport-pre')
    post = Path('build/tomokv')
    pad = Path('build/tomokv-transport-pad-a').resolve()
    source, target = sections(pre), sections(post)
    elf.require(source == sections(directory / 'build/tomokv'), 'PRE text reproduction')
    script = (directory / 'build/strict_engine.ld').read_text()
    linker = pad.with_suffix('.ld')
    for name, tail in [('.text', '    *(.gnu.warning)'),
                       ('.tomokv_strict.text', '    *strict-engine/*(.rlfence)')]:
        extra = target[name][1] - source[name][1]
        elf.require(extra > 0 and script.count(tail) == 1, name)
        script = script.replace(tail, tail + f'\n    FILL(0x90909090)\n    . += {extra};')
    linker.write_text(script)
    dry = subprocess.check_output(['make', '-j12', '-n', '-W', 'build/src/main.o', 'build/tomokv'],
                                  text=True, cwd=directory)
    for suffix in ('.default-layout', ''):
        lines = [line for line in dry.splitlines() if f' -o build/tomokv{suffix} ' in line]
        elf.require(len(lines) == 1, 'one release link per image')
        argv = shlex.split(lines[0])
        argv[argv.index('-o') + 1] = f'{pad}{suffix}'
        argv[argv.index('-Wl,-T,build/strict_engine.ld')] = f'-Wl,-T,{linker}'
        subprocess.run(argv, cwd=directory, check=True)
    subprocess.run(['python3', 'tools/strict_engine_layout.py', 'check',
                    f'{pad}.default-layout', pad, '--json', f'{pad}.layout.json'], check=True)
    for name, (address, size, data) in sections(pad).items():
        extra = size - source[name][1]
        elf.require((address, size) == target[name][:2], name + ' POST bounds')
        elf.require(data[-extra:] == b'\x90' * extra, name + ' fill')
        print(name, hex(address), size, 'appended NOP bytes', extra)
    baseline, padded, candidate = positions(pre), positions(pad), positions(post)
    elf.require(baseline == padded, 'function drift within section')
    print('PRE and PAD A have the same relative offsets for', len(padded), 'entries')
    print('Exact position and size matches with POST', len(set(padded) & set(candidate)))
    shutil.copyfile(f'{pre}.asserts.tsv', f'{pad}.asserts.tsv')
    print('PAD A behaviour twin, section sizes only', elf.file_sha(pad))


if __name__ == '__main__':
    main()
