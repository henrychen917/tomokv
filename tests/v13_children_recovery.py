"""Prove EXEC stream PEL and sibling durability across a real AOF restart."""

import argparse
from pathlib import Path

from _lib import RespError, probe_keys, shard_of, topology
from persistfix2 import boot


def equal(actual, expected):
    if actual != expected:
        raise AssertionError(f"received {actual!r}, expected {expected!r}")


def verify(conn, rows, src, dst, sibling):
    for key, group, consumer in rows:
        equal(conn.must("XPENDING", key, group), [1, b"1-0", b"1-0", [[consumer, b"1"]]])
    equal(conn.must("LRANGE", src, 0, -1), [b"v"])
    equal(conn.must("EXISTS", dst), 0)
    equal(conn.must("GET", sibling), b"ok")


def run(args):
    options = ["--appendonly", "yes", "--appendfsync", "always", "--databases", "16"]
    rows = []
    with boot(args, "create", options) as (_, conn, data):
        topo = topology(conn)
        home = shard_of(conn, "STREAMS")
        keys = list(probe_keys(conn, "v13:pel", topo))
        local = [k for k, sid, _ in keys if sid == home]
        remote = [k for k, _, owner in keys if owner != topo.shard_owner[home]]
        if not local or not remote:
            raise AssertionError("both local and foreign owners required")
        for key in (local.pop(), remote.pop()):
            equal(conn.must("XADD", key, "1-0", "f", "v"), b"1-0")
            for group, consumer in ((b"sTrEaMs", b"STREAMS"), (b"g", b"StReAmS")):
                equal(conn.must("XGROUP", "CREATE", key, group, 0), b"OK")
                equal(conn.must("MULTI"), b"OK")
                equal(conn.must("XREADGROUP", "GROUP", group, consumer, "STREAMS", key, ">"),
                      b"QUEUED")
                equal(conn.must("EXEC"), [[[key.encode(), [[b"1-0", [b"f", b"v"]]]]]])
                rows.append((key, group, consumer))
        src, dst, sibling = local.pop(), remote.pop(), local.pop()
        equal(conn.must("RPUSH", src, "v"), 1)
        equal(conn.must("MULTI"), b"OK")
        equal(conn.must("BLMOVE", src, dst, "LEFT", "RIGHT", "-1"), b"QUEUED")
        equal(conn.must("SET", sibling, "ok"), b"QUEUED")
        equal(conn.cmd("EXEC"), [RespError(b"ERR timeout is negative"), b"OK"])
        equal(conn.must("WAITAOF", 1, 0, 0), [1, 0])
        verify(conn, rows, src, dst, sibling)
    with boot(args, "recover", options, existing_data=data) as (_, conn, _):
        verify(conn, rows, src, dst, sibling)
    print("PASS local and remote PEL, invalid move and sibling across WAITAOF and restart")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--cores", required=True)
    parser.add_argument("--engine", choices=("uring", "epoll"), required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.set_defaults(oracle=False, mode="1s")
    run(parser.parse_args())
