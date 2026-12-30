"""Relink a frozen 308e476dc8 build as a section-level PAD A. No execution.

Run at the worktree root after saving the standalone candidate as
build/tomokv.post and building build/boot-pre with release flags. Capture
make's output in build/boot-pad-build.log. Compare both code sections with
the original before adding any linker padding.
"""
from pathlib import Path
import shlex
import subprocess

from v13_d_w2_pad import positions, sections
from v13_r0_identity import file_sha, require


def main():
    root = Path('build/boot-pre')
    pre = Path('build/tomokv.pre')
    post = Path('build/tomokv.post')
    local = Path('build/tomokv')
    pad = Path('build/tomokv.pad-a').absolute()
    for path in (pre, root / local, post):
        print(path, file_sha(path))
    source = sections(pre)
    target = sections(post)
    require(source == sections(root / local), 'PRE executable sections drifted on rebuild')
    require(positions(pre) == positions(root / local), 'PRE symbol drift on rebuild')
    print('PRE rebuild matches both text sections and relative function offsets')

    base = Path('build/strict_engine.ld')
    linker = Path(str(pad) + '.ld')
    script = (root / base).read_text()
    for name, header, tail in (
            ('.text', '  .text           :', '    *(.gnu.warning)'),
            ('.tomokv_strict.text', '  .tomokv_strict.text :', '    *strict-engine/*(.rlfence)')):
        address, size, _ = target[name]
        delta = size - source[name][1]
        require(delta > 0 and script.count(header) == 1 and script.count(tail) == 1, name)
        if name == '.text':
            # The default-only link starts earlier by whole pages. Shift
            # relative to the end of its own PLT to preserve its PT_LOADs.
            shift = address - source[name][0]
            require(shift >= 0, 'cannot move PRE code earlier by padding')
            script = script.replace(header, f'  . += {shift};\n' + header)
        script = script.replace(tail, tail + f'\n    FILL(0x90909090)\n    . += {delta};')
    linker.write_text(script)

    lines = Path('build/boot-pad-build.log').read_text().splitlines()
    for suffix in ('.default-layout', ''):
        matches = [line for line in lines if f' -o {local}{suffix} ' in line]
        require(len(matches) == 1, 'one release link per image')
        command = shlex.split(matches[0])
        command[command.index('-o') + 1] = f'{pad}{suffix}'
        command[command.index(f'-Wl,-T,{base}')] = f'-Wl,-T,{linker}'
        subprocess.run(command, cwd=root, check=True)
    subprocess.run(['python3', 'tools/strict_engine_layout.py', 'check',
                    f'{pad}.default-layout', pad, '--json', f'{pad}.layout.json'], check=True)
    for name, (address, size, data) in sections(pad).items():
        require((address, size) == target[name][:2], name + ' POST bounds')
        extra = size - source[name][1]
        require(data[-extra:] == b'\x90' * extra, name + ' fill')
        print(name, hex(address), size, 'appended NOP bytes', extra)
    require(positions(pre) == positions(pad), 'relative function displacement inside section')
    print('PAD A behaviour twin at section bounds, PRE internal offsets', file_sha(pad))


if __name__ == '__main__':
    main()
