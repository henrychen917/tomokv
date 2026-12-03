#!/usr/bin/env python3
"""Whole-pipeline reply order and a witnessed slow-tail latency bound on a live test server.

The caller owns the server. DEBUG ATOMIC-COMMIT-HOLD keeps the final MSET unfinished;
this avoids scheduler-dependent long-list runtimes or DEBUG SLEEP's global worker pause.
No throughput measurement, rate loop, tolerance widening, or skipped window.
"""
import argparse
from contextlib import closing
import select
import time
import _lib


def check_equal(actual, expected, label):
    assert actual == expected, (label, actual, expected)


def reply_order(admin, port):
    value = bytes(range(256))
    admin.must("SET", "s64:order:value", value)
    for depth in (1, 16, 32, 64, 65, 129):
        key = f"s64:order:counter:{depth}"
        admin.must("SET", key, "0")
        commands, expected, count = [], [], 0
        for i in range(depth):
            if i % 3 == 0:
                count += 1
                commands.append(("INCR", key)); expected.append(count)
            elif i % 3 == 1:
                commands.append(("GET", "s64:order:value")); expected.append(value)
            else:
                marker = f"reply:{depth}:{i}".encode()
                commands.append(("ECHO", marker)); expected.append(marker)
        with closing(_lib.Conn("127.0.0.1", port, timeout=3)) as conn:
            conn.raw(b"".join(_lib.encode(*c) for c in commands))
            check_equal([conn.read() for _ in commands], expected, f"ordered pipeline {depth}")
            check_equal(conn.must("PING"), b"PONG", "no duplicate or extra reply")
        admin.must("DEL", key)
    admin.must("DEL", "s64:order:value")


def slow_tail(admin, port, wait_us):
    value = bytes(range(256))  # 15 replies exceed 512 units but stay below 16 KiB.
    key = "s64:latency:read"
    admin.must("SET", key, value)
    left, right, _, _ = _lib.cross_owner_pair(admin, "s64:latency:tail")
    stats = _lib.info(admin, "stats")
    before = int(stats["wb_visits_deferred"])
    check_equal(admin.must("DEBUG", "ATOMIC-COMMIT-HOLD", "1"), b"OK", "arm slow tail")
    with closing(_lib.Conn("127.0.0.1", port, timeout=3)) as conn:
        try:
            started = time.monotonic()
            conn.raw(_lib.encode("GET", key) * 15 + _lib.encode("MSET", left, "a", right, "b"))
            window_deadline = started + 2
            while True:
                stats = _lib.info(admin, "stats")
                if int(stats["atomic_inflight"]) and int(stats["wb_visits_deferred"]) > before:
                    break
                assert time.monotonic() < window_deadline, "slow-tail/complete-wait window never opened"
                time.sleep(.0001)
            if wait_us == 0:
                assert not select.select([conn.sock], [], [], .03)[0], "unbounded wait served an incomplete pipeline"
            else:
                bound = (4000 if wait_us < 0 else wait_us) / 1e6
                # A positive fixed bound also rejects the old in-walk eight-unit escape.
                if wait_us > 0:
                    early = started + bound - .002 - time.monotonic()
                    if early > 0:
                        assert not select.select([conn.sock], [], [], early)[0], "units served before fixed bound"
                deadline = started + bound + .005
                conn._read_deadline = deadline
                check_equal([conn.read() for _ in range(15)], [value] * 15, "ready prefix before held MSET")
                elapsed = time.monotonic() - started
                assert elapsed <= bound + .005, ("prefix exceeded bound plus 5 ms margin", elapsed, bound)
                assert int(_lib.info(admin, "stats")["atomic_inflight"]) > 0, "slow tail completed before latency witness"
                conn._read_deadline = None
                conn.sock.settimeout(3)
                print(f"PASS slow tail: wait_us={wait_us}, prefix_us={elapsed * 1e6:.1f}, margin_us=5000")
        finally:
            check_equal(admin.must("DEBUG", "ATOMIC-COMMIT-HOLD", "0"), b"OK", "release slow tail")
        if wait_us == 0:
            check_equal([conn.read() for _ in range(15)], [value] * 15, "unbounded prefix after release")
        check_equal(conn.read(), b"OK", "tail remains last")
        check_equal(conn.must("PING"), b"PONG", "post-tail stream remains ordered")
    admin.must("DEL", key, left, right)


def run(port, mode, wait_us):
    with closing(_lib.Conn("127.0.0.1", port, timeout=3)) as admin:
        for name, value in (("thread-mode", mode), ("wb-policy", "1"), ("wb-small-pipe", "64"),
                            ("wb-complete-wait-us", str(wait_us))):
            check_equal(admin.must("CONFIG", "GET", name), [name.encode(), value.encode()], name)
        check_equal(_lib.info(admin, "WRITEBACK")["wb_complete_wait_auto_cap_us"], "4000", "auto cap")
        reply_order(admin, port)
        slow_tail(admin, port, wait_us)
    print(f"PASS whole-pipeline writeback mode={mode} wait_us={wait_us}; depths=1,16,32,64,65,129")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--mode", choices=("1s", "2s"), required=True)
    parser.add_argument("--wait-us", type=int, default=-1)
    args = parser.parse_args()
    run(args.port, args.mode, args.wait_us)
