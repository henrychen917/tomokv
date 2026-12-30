"""E4 wire checks with realtime frozen before boot. Each write gets an immediate INFO."""
import argparse
from collections import defaultdict
from contextlib import closing
import os
import struct
import time
from unittest.mock import patch

from _lib import Conn, shards_of, topology
from compat2_support import arguments, server
from perfex_checks import prepare_clock


def keys(c):
    topo = topology(c)
    assert len(topo.shard_owner) == 16 and len(topo.owners) == 8, topo
    names = defaultdict(list)
    # Derive placement on this boot. Need a pair on one shard and a
    # singleton on another owner, independent of the random routing seed.
    for n in range(len(topo.shard_owner)):
        batch = [f"e4:{n}:{s}" for s in topo.shard_owner]
        for key, (sid, tid) in zip(batch, shards_of(c, batch), strict=True):
            assert topo.shard_owner[sid] == tid
            names[sid].append(key)
        for sid, group in names.items():
            for other in names:
                if len(group) >= 2 and topo.shard_owner[sid] != topo.shard_owner[other]:
                    return group[0], group[1], names[other][0]
    raise AssertionError("missing pair and distinct owner")


def wire(c, origin, databases):
    a, b, d = keys(c)
    count = 0

    def expect(command, reply=b"OK"):
        result = c.must(*command)
        assert result == reply, (command, result, reply)

    def body(keys=0, expires=0, ttl=0, sub=0, db=0):
        name = f"db{db}:keys={keys},expires={expires},avg_ttl={ttl},subexpiry={sub}\r\n"
        return b"# Keyspace\r\n" + (name.encode() if keys else b"")

    def check(*args, **kwargs):
        nonlocal count
        expect(["INFO", "KEYSPACE"], body(*args, **kwargs))
        count += 1

    expect(["DEBUG", "SET-ACTIVE-EXPIRE", 0])
    check()
    for i, key in enumerate((a, b, d)):
        expect(["SET", key, "v", "PXAT", origin + 100 + i])
        check(i + 1, i + 1, 100 + i // 2)
    expect(["PTTL", a], 100)
    expect(["PEXPIREAT", b, origin + 100], 1)
    check(3, 3, 100)
    expect(["GETEX", b, "PXAT", origin + 101], b"v")
    check(3, 3, 101)
    expect(["SET", a, "changed", "KEEPTTL"])
    check(3, 3, 101)
    expect(["GET", d], b"v")
    check(3, 3, 101)
    expect(["PERSIST", b], 1)
    check(3, 2, 101)
    expect(["SET", a, "plain"])
    check(3, 1, 102)
    expect(["DEL", d], 1)
    check(2, 0, 0)

    limit = (1 << 63) - 1
    left = limit - origin
    for i, key in enumerate((a, b, d)):
        expect(["SET", key, "x", "PXAT", limit])
        check(max(i + 1, 2), i + 1, left)
    # Force the field census, then both the EXEC gather and the private
    # namespace map. Verify whole rows including the field count.
    expect(["HSET", "fields", "f", "v"], 1)
    check(4, 3, left)
    expect(["HPEXPIRE", "fields", 100, "FIELDS", 1, "f"], [1])
    check(4, 3, left, 1)
    expect(["MULTI"])
    expect(["INFO", "KEYSPACE"], b"QUEUED")
    replies = [body(4, 3, left, 1)]
    if databases > 1:
        expect(["SWAPDB", 0, databases - 1], b"QUEUED")
        expect(["INFO", "KEYSPACE"], b"QUEUED")
        replies += [b"OK", body(4, 3, left, 1, databases - 1)]
    expect(["EXEC"], replies)
    check(4, 3, left, 1, databases - 1)
    if databases > 1:
        expect(["SWAPDB", 0, databases - 1])
        check(4, 3, left, 1)
    expect(["DEL", "fields"], 1)
    check(3, 3, left)
    for flush in (["FLUSHALL"], ["FLUSHDB"], ["FLUSHALL", "ASYNC"], ["FLUSHDB", "ASYNC"]):
        expect(flush)
        check()
        expect(["SET", a, "v", "PX", 7])
        check(1, 1, 7)
    expect(["PTTL", a], 7)
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    arguments(parser)
    parser.add_argument("--databases", type=int, required=True, choices=(1, 16))
    parser.add_argument("--strict", type=int, required=True, choices=(0, 1))
    parser.add_argument("--read-local", type=int, required=True, choices=(0, 1))
    args = parser.parse_args()
    directory = args.output.resolve()
    directory.mkdir(parents=True, exist_ok=False)
    clock = directory / "realtime"
    library = prepare_clock(clock)
    origin = time.time_ns() // 1_000_000
    clock.write_bytes(struct.pack("q", origin))
    flags = ["--databases", str(args.databases), "--strict-order", str(args.strict),
             "--read-local", str(args.read_local)]
    with patch.dict(os.environ, LD_PRELOAD=str(library), TOMO_PERFEX_CLOCK=str(clock)), \
            server(args.binary, directory / "server", args.port, args.cores, args.mode,
                   args.engine, extra=flags), closing(Conn("127.0.0.1", args.port)) as c:
        total = wire(c, origin, args.databases)
    print(f"PASS {total} INFO rows plus EXEC, databases={args.databases}, strict={args.strict}, "
          f"read-local={args.read_local}, {args.engine}")


if __name__ == "__main__":
    main()
