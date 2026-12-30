#!/usr/bin/env python3
"""RL4.15 section-union wire battery plus a real-handler no-cell-read witness.

The gate owns all boots. The native fixture initializes stores but starts no
workers/listeners. It protects filter pages, so PRE deterministically faults;
no latency threshold is involved. --unit may name the frozen PRE-linked unit.
"""
import argparse
import os
import resource
import subprocess

from _lib import Conn, info
from wave7 import selected_fields


SECTIONS = ("server", "clients", "memory", "persistence", "stats", "replication",
            "cpu", "commandstats", "latencystats", "errorstats", "cluster", "keyspace", "writeback", "lb", "napi")
DEFAULT = set(SECTIONS) - {"commandstats", "latencystats", "lb"}


def headings(body):
    assert isinstance(body, bytes), body
    if body.startswith(b"txt:"): body = body[4:]
    names = [line[2:].decode().lower() for line in body.split(b"\r\n") if line.startswith(b"# ")]
    assert len(names) == len(set(names)), names
    return set(names)


def native(unit, *arguments):
    # The Python wire client belongs to the gate's load allocation, which may
    # contain only two CPUs per slot. This fixture models eight worker CPUs.
    # Use the same slot-owned server mask as the real boot, without widening
    # the lane allocation or hard-coding machine CPU numbers.
    cores = os.environ.get("GATE_CORES")
    command = (["taskset", "-c", cores] if cores else []) + [unit, *arguments]
    return subprocess.run(command, capture_output=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("host"); p.add_argument("port", type=int)
    p.add_argument("--unit", required=True, action="append")
    args = p.parse_args()
    c = Conn(args.host, args.port)
    try:
        server = info(c, "server")
        mode = server["thread_mode"]
        for resp in (2, 3):
            assert isinstance(c.cmd("HELLO", resp), list)
            # No section alias creates duplicate headings, including repeated
            # names and overlapping DEFAULT/ALL/EVERYTHING unions.
            for names in ((), ("default",), ("all",), ("everything",),
                          ("SERVER", "clients", "server"), ("unknown",),
                          ("default", "commandstats"), ("everything", "unknown", "all"),
                          ("default", "latencystats"), ("latencystats", "commandstats"),
                          *((section,) for section in SECTIONS)):
                selected = DEFAULT if not names else set()
                for name in names:
                    name = name.lower()
                    if name in ("all", "everything"): selected |= set(SECTIONS)
                    elif name == "default": selected |= DEFAULT
                    elif name in SECTIONS: selected.add(name)
                got = headings(c.cmd("INFO", *names))
                assert got == selected, (resp, names, got, selected)
        selected_fields(c)
        print(f"RL4.15 wire unions PASS: {mode}, read-local {server['read_local']}", flush=True)
    finally:
        c.close()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    failures = []
    # Run all legs even when PRE faults. Both 16- and 256-shard paths must prove
    # they execute with their pages accessible before the protected call.
    for unit in args.unit:
        print(f"Native image: {unit}", flush=True)
        r = native(unit, "rewrite", mode, "16")
        print(f"RL4.11 CONFIG REWRITE rc={r.returncode}", flush=True)
        if r.returncode: failures.append((unit, "rewrite", r.returncode, r.stderr.decode(errors="replace")))
        for shards in (16, 256):
            # SERVER shows what the stores keep for reuse and has to ask them.
            for names in (("clients",), ("persistence", "clients", "replication"), ("unknown",)):
                r = native(unit, "metadata", mode, str(shards), *names)
                print(f"RL4.15 metadata {mode} shards={shards} sections={names} rc={r.returncode}", flush=True)
                if r.returncode: failures.append((unit, "metadata", shards, names, r.returncode))
            for names in (("server",), ("all",), ("everything",), ("server", "clients")):
                for arm in ("snapshot", "guard"):
                    r = native(unit, arm, mode, str(shards), *names)
                    print(f"RL4.15 unit {mode} shards={shards} sections={names} {arm} rc={r.returncode}", flush=True)
                    if r.returncode:
                        failures.append((unit, shards, names, arm, r.returncode, r.stderr.decode(errors="replace")))
        r = native(unit, "counts")
        print(f"RL4.15 counter transitions rc={r.returncode}", flush=True)
        if r.returncode: failures.append((unit, "counts", r.returncode, r.stderr.decode(errors="replace")))
    assert not failures, failures


if __name__ == "__main__":
    main()
