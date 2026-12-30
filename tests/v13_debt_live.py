"""Maintainer's quiet-box comparison. Run from the worktree root."""
import argparse
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
from threading import Event, Thread
import time

from compat2_support import Client, server

COUNT = 100_000


def seed(c, start, count, suffix):
    for i in range(0, count, 500):
        c.s.sendall(b"".join(b"SET %s%012d v%s\r\n" % (start, j, suffix)
                             for j in range(i, i + 500)))
        for _ in range(500):
            if c.read() != b"OK":
                raise RuntimeError("SET failed")


def churn(port, stop, cycles):
    with Client(port) as c:
        members = [f"m{i}" for i in range(10_000)]
        # Pre-encode once to keep Python formatting out of the loop.
        batch = b"*10002\r\n$4\r\nSADD\r\n$3\r\nbag\r\n" + b"".join(
            b"$%d\r\n%s\r\n" % (len(m), m.encode()) for m in members) + b"DEL bag\r\n"
        while not stop.is_set():
            c.s.sendall(batch)
            if (c.read(), c.read()) != (10_000, 1):
                raise RuntimeError("incomplete SADD/DEL")
            cycles[0] += 1


def run(arm, port, root):
    binary = Path("build") / ("v13debt-" + arm)
    with server(binary, root / arm, port, "64-71", mode="1s"), Client(port) as c:
        seed(c, b"hot", 10_000, b"")
        due = time.time_ns() // 1_000_000 + 2500
        seed(c, b"ttl", COUNT, b" PXAT %d" % due)
        stop, cycles = Event(), [0]
        worker = Thread(target=churn, args=(port, stop, cycles))
        cmd = ["taskset", "-c", "60-63", "redis-benchmark", "-p", str(port),
               "--threads", "4", "--csv", "-n", "100000000", "-P", "32", "-c", "128",
               "-r", "10000", "GET", "hot__rand_int__"]
        print(arm, "ms_from_expiry outstanding_ttl calendar_bytes pending_objects set_cycles", flush=True)
        with subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True) as load:
            worker.start()
            try:
                first = None
                tick = time.monotonic()
                while True:
                    if not worker.is_alive() and not stop.is_set():
                        raise RuntimeError("churn stopped early")
                    info = dict(line.split(b":", 1) for line in c.cmd("INFO").splitlines() if b":" in line)
                    ms = time.time_ns() // 1_000_000 - due
                    left = COUNT - int(info[b"expired_keys"])
                    pending = int(info[b"reclaim_pending_objects"])
                    print(arm, ms, left, int(info[b"expiry_calendar_bytes"]), pending, cycles[0], flush=True)
                    if first is None:
                        if ms >= 0 or left != COUNT:
                            raise RuntimeError("expiry burst was not armed")
                        first = tick
                    if load.poll() is not None:
                        if load.returncode or ms < 1000 or not cycles[0]:
                            raise RuntimeError("GET did not cover the expiry window")
                        if stop.is_set() and not pending and not left:
                            break
                        stop.set()
                        worker.join()
                    if time.monotonic() - first > 90:
                        raise RuntimeError("workload or drain timed out")
                    tick += 0.1
                    time.sleep(max(0, tick - time.monotonic()))
            finally:
                stop.set()
                worker.join()
                if load.poll() is None:
                    load.terminate()
            print(arm, load.stdout.read(), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pad-only", action="store_true")
    arms = ("pad-a",) if parser.parse_args().pad_only else ("pre-info", "post")
    os.sched_setaffinity(0, {188, 189, 190, 191})
    with TemporaryDirectory(dir="build") as tmp:
        for offset, arm in enumerate(arms):
            run(arm, 26360 + offset, Path(tmp))
