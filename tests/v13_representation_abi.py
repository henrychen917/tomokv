"""Compile the platform check and the strict boot contract under one ABI mutation at a time."""
import subprocess
import sys
from pathlib import Path

header = '#include "src/base/platform.h"\n'
compiler = [*sys.argv[1:], "-std=c++20", "-fsyntax-only", "-I.", "-x", "c++", "-"]
cases = [
    ("x86", "-U__x86_64__"), ("ELF", "-U__ELF__"), ("LP64", "-U__LP64__"),
    ("int128", "-U__SIZEOF_INT128__"), ("endian", "-U__BYTE_ORDER__"),
]
failed = []
subprocess.run(compiler, input=header, text=True, check=True)
for case, mutation in cases:
    probe = subprocess.run([compiler[0], mutation, *compiler[1:]], input=header,
                           text=True, capture_output=True)
    if not probe.returncode or "TomoKV requires" not in probe.stderr:
        failed.append(case)

# INFO states the types that the strict boot bridge reads, in each specialization.
fields = "\n".join(line for line in Path("src/cmd/info_counters.inc").read_text().splitlines()
                   if line.startswith("static_assert(std::is_same_v<decltype(Config::"))
assert fields.count("static_assert") == 2
for mutation in ("", "strict_order", "atomic"):
    source = "#include <cstdint>\n#include <type_traits>\nstruct Config {\n"
    for field in ("strict_order", "atomic"):
        source += ("uint64_t" if field == mutation else "uint32_t") + " " + field + ";\n"
    source += "};\nvoid consumer() {\n" + fields + "\n}\n"
    probe = subprocess.run(compiler, input=source, text=True, capture_output=True)
    if bool(mutation) != bool(probe.returncode) or (mutation and "static assertion" not in probe.stderr):
        failed.append("field " + mutation)
if failed:
    sys.exit("ABI controls missing: " + ", ".join(failed))
print("PASS representation ABI, five target refusals and two strict boot field controls")
