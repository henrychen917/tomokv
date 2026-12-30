"""Source checks for O05 and O14. No x86 hardware counterexample is claimed."""
import pathlib
import re
import sys

def check():
    errors = 0
    def expect(ok, label):
        nonlocal errors
        errors += not ok
        print("PASS" if ok else "FAIL", label)
    parked = pathlib.Path("src/core/thread.h").read_text()
    # Litmus 4. If the consumer misses the bit its SC fence precedes
    # the publisher RMW in S. A stale SC parked load must precede that
    # fence. With acquire alone that last edge is absent.
    loads = re.findall(r"parked_\.load\(std::memory_order_(\w+)\)", parked)
    expect(bool(loads) and set(loads) == {"seq_cst"} and
           "std::atomic_thread_fence(std::memory_order_seq_cst)" in parked,
           "O05 S cycle for stale bit + stale parked, all parked readers")
    queue = pathlib.Path("src/exec/exqueue.h").read_text().split("uint32_t depth()")[0]
    expect("arm_blocked" in queue and "fence" in queue, "O14 depth park precondition")
    for source, expression in [("core/thread.h", "door<D>()"),
                               ("snapshot/snapshot.cc", "chunk_notify_"),
                               ("persist/aof.cc", "chunk_notify_")]:
        text = (pathlib.Path("src") / source).read_text()
        expect(expression + ".publish(" in text, "U10 publish even with stale bit " + source)
    return bool(errors)

if __name__ == "__main__":
    sys.exit(check())
