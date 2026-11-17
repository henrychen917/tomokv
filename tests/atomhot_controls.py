#!/usr/bin/env python3
"""Run under lk-build after building atomhot's normal/control binaries in both images."""
import resource
import subprocess

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def run(binary, args=(), expected=0, witness=None):
    result = subprocess.run([f"./build/{binary}", *args], text=True,
                            capture_output=True, timeout=15)
    if result.returncode != expected or (witness and witness not in result.stderr):
        raise SystemExit(f"FAIL {binary} {args}: code={result.returncode}\n"
                         f"{result.stdout}{result.stderr}")
    print(f"PASS {binary} {' '.join(args)}: expected exit {expected}")
    return result.stdout


for prefix in ("atomhot", "atomhot-db0"):
    normal = run(f"{prefix}-unit")
    always = run(f"{prefix}-always-unit", ("semantics",))
    if normal != always:
        raise SystemExit("FAIL always-walk semantic control output differs")
    run(f"{prefix}-always-unit", expected=1, witness="MSET stream skips all walks")
    run(f"{prefix}-missing-unit", expected=1, witness="undecided script actually cancelled")
    run(f"{prefix}-early-unit", ("lifetime",), expected=1,
        witness="no state destroyed before last reference")
print("PASS atomhot controls: both images, semantic parity and failing negative controls")
