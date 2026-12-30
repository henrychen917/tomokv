"""Build the D3 inverse control from the actual release objects, without running it.

The two .text totals and origins match PRE. Within each section the
functions retain their POST offsets, so this is only a size control.
"""
from pathlib import Path
import shlex
import subprocess
import v13_r0_identity as elf


def sections(binary):
    return {name: (address, size, data) for name, address, size, _, _, data
            in elf.sections(binary).values() if name in (".text", ".tomokv_strict.text")}


def positions(binary):
    table = elf.sections(binary)
    return sorted((table[index][0], name, pc - table[index][1], size, bind, vis)
                  for name, pc, size, index, bind, vis in elf.functions(binary)
                  if table[index][0] in (".text", ".tomokv_strict.text"))


def main():
    pre, post = Path("build/tomokv-dw2-pre"), Path("build/tomokv")
    binary = Path("build/tomokv-dw2-pad-b")
    source, target = sections(post), sections(pre)
    base = Path("build/strict_engine.ld")
    linker = binary.with_suffix(".ld")
    script = base.read_text()
    for name, tail in [(".text", "    *(.gnu.warning)"),
                       (".tomokv_strict.text", "    *strict-engine/*(.rlfence)")]:
        delta = target[name][1] - source[name][1]
        elf.require(delta > 0 and script.count(tail) == 1, name)
        script = script.replace(tail, tail + f"\n    FILL(0x90909090)\n    . += {delta};")
    linker.write_text(script)
    dry = subprocess.check_output(["make", "-j12", "-n", "-W", "build/src/main.o", post],
                                  text=True)
    for suffix in (".default-layout", ""):
        lines = [line for line in dry.splitlines() if f" -o {post}{suffix} " in line]
        elf.require(len(lines) == 1, "one release link per image")
        command = shlex.split(lines[0])
        command[command.index("-o") + 1] = f"{binary}{suffix}"
        command[command.index(f"-Wl,-T,{base}")] = f"-Wl,-T,{linker}"
        subprocess.run(command, check=True)
    subprocess.run(["python3", "tools/strict_engine_layout.py", "check",
                    f"{binary}.default-layout", binary, "--json", f"{binary}.layout.json"],
                   check=True)
    for name, (address, size, data) in sections(binary).items():
        elf.require((address, size) == target[name][:2], name + " PRE bounds")
        extra = size - source[name][1]
        elf.require(data[-extra:] == b"\x90" * extra, name + " fill")
        print(name, hex(address), size, "appended NOP bytes", extra)
    elf.require(positions(post) == positions(binary), "function placement drift within section")
    print("PAD B inverse control, POST section-relative function offsets", elf.file_sha(binary))


if __name__ == "__main__":
    main()
