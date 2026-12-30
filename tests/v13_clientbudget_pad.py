"""Relink base objects with trailing NOPs. Only the two text sizes are controlled."""
from pathlib import Path
import shlex
import subprocess

import v13_r0_identity as elf
from v13_d_w2_pad import positions, sections


def main():
    source = Path("build/pre-pad")
    base, post = Path("build/tomokv.PRE"), Path("build/tomokv.POST")
    binary = Path("build/tomokv.PAD-A").resolve()
    original = Path("build/strict_engine.ld")
    link = binary.with_suffix(".pad.ld")
    script = (source / original).read_text()
    before, target = sections(base), sections(post)
    elf.require(positions(source / "build/tomokv") == positions(base), "recreated PRE functions")
    for name, tail in ((".text", "    *(.gnu.warning)"),
                       (".tomokv_strict.text", "    *strict-engine/*(.rlfence)")):
        delta = target[name][1] - before[name][1]
        elf.require(delta >= 0 and script.count(tail) == 1, name)
        script = script.replace(tail, tail + f"\n    FILL(0x90909090)\n    . += {delta};")
    link.write_text(script)
    dry = subprocess.check_output(["make", "-j12", "-n", "-W", "build/src/main.o", "build/tomokv"],
                                  cwd=source, text=True)
    for suffix in (".default-layout", ""):
        lines = [line for line in dry.splitlines() if f" -o build/tomokv{suffix} " in line]
        elf.require(len(lines) == 1, "one release link")
        argv = shlex.split(lines[0])
        argv[argv.index("-o") + 1] = f"{binary}{suffix}"
        argv[argv.index(f"-Wl,-T,{original}")] = f"-Wl,-T,{link}"
        subprocess.run(argv, cwd=source, check=True)
    subprocess.run(["python3", "tools/strict_engine_layout.py", "check",
                    f"{binary}.default-layout", binary, "--json", f"{binary}.layout.json"],
                   check=True)
    for name, (address, size, data) in sections(binary).items():
        extra = size - before[name][1]
        elf.require(size == target[name][1], name + " size")
        if extra:
            elf.require(data[-extra:] == b"\x90" * extra, name + " NOP fill")
        print(name, hex(address), size, "appended NOP bytes", extra,
              "POST origin", hex(target[name][0]))
    elf.require(positions(base) == positions(binary), "function drift within section")
    print("PAD A base behaviour with candidate text sizes", elf.file_sha(binary))


if __name__ == "__main__":
    main()
