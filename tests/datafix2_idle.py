#!/usr/bin/env python3
"""SO4.2: OBJECT IDLETIME for every non-LFU policy: a key that was not used, and what counts as a use."""
import mmap
import os
import struct
import time
from compat3_lib import equal, run
from _lib import RespError, info
from ntnew4_clock import freeze_at

POLICIES = ("noeviction", "allkeys-random", "volatile-random", "volatile-ttl",
            "allkeys-lru", "volatile-lru", "allkeys-lfu", "volatile-lfu")
LFU_ERROR = ("ERR An LFU maxmemory policy is selected, idle time not tracked. Please note that "
             "when switching between policies at runtime LRU and LFU data will take some time to adjust.")


# With read-local other workers report a use at most once in 256 seconds. Over 300 the answer
# is exact to a second or two everywhere.
IDLE = 300


def untouched(age, freeze):
    return isinstance(age, int) and (IDLE - 2 <= age <= IDLE if freeze else age >= 1)


def aged(c, key, freeze):
    # Opening the idle window is a requirement. Fresh-state retries are bounded;
    # a missing clock never becomes a skipped assertion or a wider tolerance.
    age = None
    for attempt in range(3):
        if freeze:  # Keep time monotone within this boot.
            start = int(c.must("TIME")[0]) * 1000 + 5000
            freeze(start)
        c.cmd("DEL", key)
        equal(c.cmd("SET", key, "value"), b"OK", "fresh idle key")
        if c.cmd("OBJECT", "IDLETIME", key) != 0: continue
        if freeze:
            freeze(start + 999)
            equal(c.cmd("OBJECT", "IDLETIME", key), 0, "last millisecond of the first second")
            freeze(start + IDLE * 1000)
        end = time.monotonic() + 2.5
        while time.monotonic() < end:
            age = c.cmd("OBJECT", "IDLETIME", key)
            if untouched(age, freeze): return
            if not isinstance(age, int): break
            time.sleep(.025)
    raise AssertionError(("the key was never seen idle", key, age))


def resets(c, command, freeze):
    for attempt in range(3):
        if attempt: aged(c, "idle:k", freeze)
        c.cmd(*command)
        if c.cmd("OBJECT", "IDLETIME", "idle:k") == 0: return
    raise AssertionError(("read did not reset three fresh aged keys", command))


def probe(c, _case):
    if "tomokv_version" not in info(c, "server"):
        return policies(c, None)
    with open(os.environ["TOMO_IDLE_CLOCK"], "r+b") as f, mmap.mmap(f.fileno(), 4096) as clock:
        freeze = freeze_at(lambda offset, value: struct.pack_into("Q", clock, offset, value))
        try:
            return policies(c, freeze)
        finally:
            freeze(0)


def policies(c, freeze):
    # Normalize only after checking the seconds on each endpoint.
    print("idle for seconds", IDLE if freeze else 1, flush=True)
    out = {}
    for policy in POLICIES:
        c.cmd("CONFIG", "SET", "maxmemory", 0)
        c.cmd("FLUSHALL")
        equal(c.cmd("CONFIG", "SET", "maxmemory-policy", policy), b"OK", "policy")
        equal(c.cmd("CONFIG", "SET", "maxmemory", 1 << 30), b"OK", "arm cap")
        c.cmd("SET", "idle:k", "value")
        if policy.endswith("lfu"):
            reply = c.cmd("OBJECT", "IDLETIME", "idle:k")
            assert isinstance(reply, RespError), (policy, reply)
            equal(str(reply), LFU_ERROR, "LFU error for a present key")
            equal(c.cmd("OBJECT", "IDLETIME", "missing"), None, "LFU missing key")
            equal(c.cmd("OBJECT", "FREQ", "missing"), None, "LFU FREQ missing")
            out[policy] = LFU_ERROR
            continue
        equal(c.cmd("OBJECT", "IDLETIME", "missing"), None, "missing key")
        aged(c, "idle:k", freeze)
        for command in [("EXISTS", "idle:k"), ("EXISTS", "idle:k", "missing"),
                        ("TYPE", "idle:k"), ("TTL", "idle:k"), ("PTTL", "idle:k"),
                        ("EXPIRETIME", "idle:k"), ("PEXPIRETIME", "idle:k"),
                        ("OBJECT", "ENCODING", "idle:k"), ("OBJECT", "REFCOUNT", "idle:k"),
                        ("SCAN", 0, "TYPE", "string")]:
            c.cmd(*command)
            age = c.cmd("OBJECT", "IDLETIME", "idle:k")
            assert untouched(age, freeze), (policy, command, age)
        equal(c.cmd("CLIENT", "NO-TOUCH", "ON"), b"OK", "no-touch on")
        c.cmd("GET", "idle:k")
        assert untouched(c.cmd("OBJECT", "IDLETIME", "idle:k"), freeze), policy
        c.cmd("SET", "idle:k", "other")
        assert untouched(c.cmd("OBJECT", "IDLETIME", "idle:k"), freeze), (policy, "no-touch SET")
        equal(c.cmd("CLIENT", "NO-TOUCH", "OFF"), b"OK", "no-touch off")
        resets(c, ("GET", "idle:k"), freeze)
        aged(c, "idle:k", freeze)
        resets(c, ("MGET", "idle:k", "missing"), freeze)
        equal(c.cmd("OBJECT", "FREQ", "missing"), None, "FREQ missing before policy check")
        out[policy] = {"new": 0, "aged": True, "notouch": True, "get": 0, "mget": 0, "missing": None}
    return out

if __name__ == "__main__":
    run(probe, ["idle"])
