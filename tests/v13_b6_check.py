"""Check the close witness per schedule, including silence below the limit."""
import subprocess
import sys

sync = {"age", "zero"}
scheduled = {"live", "held", "redirect", "blocked", "push-hard", "draws", "hash", "zset",
             "policy-hold"}
cases = ["age", "recovery", "zero", "live", "held", "trace", "redirect", "pending", "tls",
         "idle", "alternating", "blocked", "push-hard", "turnover", "draws", "hash", "zset",
         "fit", "transfer", "allocation", "pipeline", "partial-input", "write-first", "policy-hold", "late-segment", "coded-transfer",
         "wrong-count", "wrong-count-cron"]


def run(binary, case):
    result = subprocess.run([binary, case], capture_output=True, text=True, timeout=60)
    print(result.stdout, end="")
    print(result.stderr, end="")
    if result.returncode or "PASS " + case not in result.stdout.splitlines():
        return False
    expected = []
    if case in sync or case in scheduled:
        action = "closed" if case in sync else "scheduled to be closed ASAP"
        expected = [f"Client id=1 {action} for overcoming of output buffer limits."]
    found = [line for line in result.stderr.splitlines() if 'output buffer limit' in line]
    if found != expected:
        print(f"{case} expected {expected!r}, got {found!r}")
        return False
    return True


if __name__ == '__main__':
    failed = [case for case in cases if not run(sys.argv[1], case)]
    if failed:
        raise SystemExit("FAILED " + ", ".join(failed))
    print(f"PASS {len(cases)} schedules with exact close logs")
