#!/usr/bin/env python3
"""Offline per-function comparison using bytes and resolved ELF relocation targets.
No opcode, register, immediate or branch within a function is masked.
"""
import argparse
import hashlib
import inspect
import textwrap
import json
from pathlib import Path
import re
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import lbstall_artifacts as elf_tools
from lbstall_artifacts import Elf

# GOTTPOFF is a four-byte TLS address relocation, like the existing TPOFF32.
# Preserve its symbol/addend; only the relocation displacement is normalized.
method = textwrap.dedent(inspect.getsource(Elf.canonical))
assert method.count("23: 4, 24: 8,") == 1
scope = vars(elf_tools).copy()
exec(method.replace("23: 4, 24: 8,", "22: 4, 23: 4, 24: 8,"), scope)
Elf.canonical = scope["canonical"]

ALLOWED = re.compile(r"parse_and_dispatch|ReadLocalDemotionPlan::prepare|drain_local_reads_bounded_impl|"
                     r"parse_config|validate_config|init_config|cmd_info|cmd_config|cmd_debug|"
                     r"note_read_local_key_kept|RlDrainCounters::note_key_")


def compare(pre, post, out):
    out.mkdir(parents=True, exist_ok=True)
    changed, objects = [], []
    total = raw_equal = canonical_equal = 0
    for before in sorted(pre.rglob("*.o")):
        relative = before.relative_to(pre)
        after = post / relative
        assert after.is_file(), after
        left, right = Elf(before), Elf(after)
        a, b = left.functions(), right.functions()
        names = sorted(a.keys() | b.keys())
        labels = subprocess.check_output(["c++filt"], input="\n".join(names) + "\n", text=True).splitlines()
        nchanged = 0
        for name, label in zip(names, labels):
            x, y = a.get(name), b.get(name)
            raw = bool(x and y) and left.body(x) == right.body(y)
            equal = bool(x and y) and left.canonical(x) == right.canonical(y)
            raw_equal += raw
            canonical_equal += equal
            total += 1
            if not equal:
                nchanged += 1
                changed.append(dict(object=str(relative), symbol=name, function=label,
                                    pre=x["size"] if x else 0, post=y["size"] if y else 0,
                                    delta=(y["size"] if y else 0) - (x["size"] if x else 0),
                                    allowed=bool(ALLOWED.search(label)), raw_equal=raw))
        objects.append(dict(object=str(relative), functions=len(names), changed=nchanged))
    result = dict(functions=total, raw_equal=raw_equal, relocation_equal=canonical_equal,
                  changed=len(changed), outside_allowlist=sum(not r["allowed"] for r in changed))
    for name, data in (("functions.json", changed), ("objects.json", objects), ("summary.json", result)):
        (out / name).write_text(json.dumps(data, indent=2) + "\n")
    with (out / "function-deltas.tsv").open("w") as f:
        f.write("object\tPRE bytes\tPOST bytes\tdelta\tallowlisted\tfunction\n")
        for r in changed:
            f.write("%s\t%d\t%d\t%+d\t%s\t%s\n" % (r["object"], r["pre"], r["post"], r["delta"], r["allowed"], r["function"]))
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("pre", type=Path); p.add_argument("post", type=Path); p.add_argument("output", type=Path)
    args = p.parse_args()
    compare(args.pre, args.post, args.output)
