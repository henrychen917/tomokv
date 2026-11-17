#!/usr/bin/env python3
"""Remove one WORD-PUBLISH mechanism in a disposable source copy; require failure.

All compilation and execution uses the shared lab lock. No server is started.
Usage: python3 tests/wordpub_negative.py integer|deadline|unaligned|pending|snapshot|concurrent|atomic|alignment|counters
"""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parent.parent
kind = sys.argv[1] if len(sys.argv) == 2 else ""
cases = {
    "counters": "wordpub-counters",
    "integer": "wordpub-integer",
    "deadline": "wordpub-deadline",
    "unaligned": "wordpub-unaligned",
    "pending": "wordpub-pending",
    "snapshot": "wordpub-snapshot",
    "concurrent": "wordpub-concurrent",
    "atomic": "wordpub-concurrent",
    "alignment": "wordpub-unaligned",
}
if kind not in cases:
    raise SystemExit("choose: " + "|".join(cases))
with tempfile.TemporaryDirectory(prefix="tomokv-wordpub-negative-") as directory:
    work = Path(directory)
    for name in ("src", "tests", "third_party"):
        shutil.copytree(root / name, work / name)
    shutil.copy2(root / "Makefile", work / "Makefile")
    header = work / "src/store/flatstore_impl.h"
    code = header.read_text()
    if kind == "counters":
        old = "++storesize_state()->word_publish_incr;"
        new = "/* negative: omit relocated counter update */"
    elif kind == "alignment":
        header = work / "src/store/kvobj.h"
        code = header.read_text()
        old = "return ((reinterpret_cast<uintptr_t>(this) + ext + klen()) & 7u) == 0;"
        new = "return false;"
    elif kind == "atomic":
        header = work / "src/store/kvobj.h"
        code = header.read_text()
        old = "__atomic_store_n(reinterpret_cast<int64_t*>(p), value, __ATOMIC_RELEASE);"
        new = "std::memcpy(p, &value, sizeof(value));"
    elif kind in ("integer", "concurrent"):
        old = "if (word_publish_suppressed || !o || !o->is_int() ||"
        new = "if (true || word_publish_suppressed || !o || !o->is_int() ||"
    elif kind == "deadline":
        old = "if (word_publish_suppressed || !o->has_ttl_slot() ||"
        new = "if (true || word_publish_suppressed || !o->has_ttl_slot() ||"
    elif kind == "unaligned":
        old = "if (read_local_enabled_ && o && !o->int_word_aligned())"
        new = "if (false && read_local_enabled_ && o && !o->int_word_aligned())"
        code = code.replace("if (read_local_enabled_) word_publish_store(o->val_ptr(), value);",
                            "if (read_local_enabled_) o->set_int_value(value);", 1)
    elif kind == "pending":
        old = "atomic_has_records() || snapshot_active_)"
        new = "snapshot_active_)"
    else:
        old = "atomic_has_records() || snapshot_active_)"
        new = "atomic_has_records())"
    assert old in code, "negative-control source anchor changed"
    header.write_text(code.replace(old, new, 1))
    binary = "wordpub-store-tsan-unit" if kind == "atomic" else "wordpub-store-unit"
    subprocess.run(["/home/henry/Projects/lab/scripts/lk-build", "make", "-j8",
                    "build/" + binary], cwd=work, check=True)
    result = subprocess.run(["/home/henry/Projects/lab/scripts/lk-build",
                             "./build/" + binary, cases[kind]], cwd=work,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    print(result.stdout, end="")
    witnesses = {
        "counters": "FAIL: cold counters survive arming",
        "integer": "FAIL: eligible integer publishes in place",
        "deadline": "FAIL: deadline identity follows alignment",
        "unaligned": "FAIL: unaligned integer fallback",
        "pending": "FAIL: pending atomic prevents integer publication",
        "snapshot": "FAIL: snapshot keeps immutable integer preimage",
        "concurrent": "FAIL: concurrent owner publishes",
        "atomic": "WARNING: ThreadSanitizer: data race",
        "alignment": "FAIL: early alignment matches decoded address",
    }
    witness = witnesses[kind]
    if result.returncode == 0 or witness not in result.stdout:
        raise SystemExit("negative control did not produce the required assertion failure")
    print("PASS negative control:", kind)
