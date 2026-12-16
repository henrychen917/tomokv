"""Check the actual word loop in the linked x86-64 release without starting it."""
import argparse
import re
import subprocess


def word_loop(binary, namespace):
    owner = f"{namespace}::ExLoopT<true>"
    symbol = f"{owner}::long_yield_step({owner}::LongYieldPending&)"
    asm = subprocess.check_output(
        ["objdump", "-dC", "--no-show-raw-insn", f"--disassemble={symbol}", binary],
        text=True,
    )
    instructions = [(int(pc, 16), op) for pc, op in
                    re.findall(r"^\s*([0-9a-f]+):\s+(.+)$", asm, re.MULTILINE)]
    # Find the backward branch to the memory POPCNT, excluding the byte tail.
    # Include the last byte of the branch itself. In 1.2 only that byte spills.
    targets = {pc for pc, op in instructions if re.match(r"popcnt\s+[^,]*\(", op)}
    loops = []
    for (pc, op), (next_pc, _) in zip(instructions, instructions[1:]):
        branch = re.match(r"jne\s+([0-9a-f]+)\b", op)
        if branch and (target := int(branch[1], 16)) in targets and target < pc:
            loops.append((target, next_pc - 1))
    if len(loops) != 1:
        raise SystemExit(f"FAIL {symbol} expected one POPCNT loop, found {len(loops)}")
    return loops[0]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    args = parser.parse_args()
    for ns in ("tomo_db0", "tomo", "tomo_strict_db0", "tomo_strict"):
        start, end = word_loop(args.binary, ns)
        if start // 64 != end // 64:
            raise SystemExit(f"FAIL {ns} BITCOUNT loop {start:#x}..{end:#x} crosses a cache line")
        print(f"PASS {ns} BITCOUNT loop {start:#x}..{end:#x}")
