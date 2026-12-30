"""Each test-only production defect must fail its own deterministic assertion."""
import subprocess
import sys
assertions = {
    30: "held read must wait behind older deferred write",
    31: "snapshot progress hook must admit held read before own write",
    32: "connection admission touches only admitted entries and neighbours",
    33: "cleanup preserves the next draw",
    36: "unsampleable batches retain one dispatch span",
    18: "follower batch contains three tasks",
    19: "follower batch is maximal and ordered",
    17: "held WB serves first prefix on late member",
    16: "a gather of ordinary commands is not looked at again",
    14: "257th hold grows without inline admission",
    15: "wrapped growth preserves FIFO and timestamps",
    13: "every owner has history and only reorder has held storage",
    1: 'inbox empty must not flush held tasks',
    2: 'non-holdable follower must admit its held predecessors first',
    3: 'special must admit all held tasks first',
    4: 'held queue prevents park',
    7: 'mixed runnable tasks use one ordinary batch',
    8: 'uniform rank scan touches no Op',
    9: 'a turn is as long as the others had, whatever is held',
    10: 'a paused command goes on beside held reads that begin',
    20: 'the message to a sleeping worker leaves with the turn',
    21: 'a command of the whole server does not wait for reads that came after it',
    5: 'guaranteed service admits one long then yields to inbound work',
}
for binary in sys.argv[1:]:
    for control, assertion in assertions.items():
        result = subprocess.run([binary, str(control)], capture_output=True, text=True, timeout=15)
        assert result.returncode == 1 and assertion in result.stderr, (binary, control, result)
        print(f'PASS held negative control {binary} {control}: {assertion}', flush=True)
