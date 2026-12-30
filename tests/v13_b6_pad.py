"""Inverse size control for the shrinking engine. Never run either image."""
from pathlib import Path
import shlex
import subprocess

import v13_r0_identity as elf
from v13_d_w2_pad import positions, sections


def main():
    pre, post = Path("build/tomokv-b6-pre"), Path("build/tomokv")
    candidate, target = sections(post), sections(pre)
    binary = Path("build/tomokv-b6-pad-b")
    original = Path("build/strict_engine.ld")
    linker = binary.with_suffix(".ld")
    script = original.read_text()
    for name, tail in ((".text", "    *(.gnu.warning)"),
                       (".tomokv_strict.text", "    *strict-engine/*(.rlfence)")):
        extra = target[name][1] - candidate[name][1]
        if extra <= 0:
            print(name, "cannot shrink by padding, keep POST size")
            continue
        elf.require(script.count(tail) == 1, name)
        script = script.replace(tail, tail + f"\n    FILL(0x90909090)\n    . += {extra};")
    elf.require(script != original.read_text(), "neither section shrank")
    linker.write_text(script)
    dry = subprocess.check_output(["make", "-j12", "-n", "-W", "build/src/main.o", post],
                                  text=True)
    for suffix in (".default-layout", ""):
        lines = [line for line in dry.splitlines() if f" -o {post}{suffix} " in line]
        elf.require(len(lines) == 1, "one release link per image")
        argv = shlex.split(lines[0])
        argv[argv.index("-o") + 1] = f"{binary}{suffix}"
        argv[argv.index(f"-Wl,-T,{original}")] = f"-Wl,-T,{linker}"
        if not suffix:
            argv.append("-Wl,--strip-debug")
        subprocess.run(argv, check=True)
    subprocess.run(["python3", "tools/strict_engine_layout.py", "check",
                    f"{binary}.default-layout", binary, "--json", f"{binary}.layout.json"],
                   check=True)
    for name, (address, size, data) in sections(binary).items():
        extra = size - candidate[name][1]
        elf.require(address == target[name][0], name + " PRE origin")
        elf.require(size == max(candidate[name][1], target[name][1]), name + " size")
        if extra:
            elf.require(data[-extra:] == b"\x90" * extra, name + " fill")
        print(name, hex(address), size, "appended NOP bytes", extra)
    elf.require(positions(post) == positions(binary), "function drift within section")
    print("PAD B inverse size control, POST section-relative offsets", elf.file_sha(binary))


if __name__ == "__main__":
    main()
