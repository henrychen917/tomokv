#!/usr/bin/env python3
"""P1: acknowledged writes, pipelined RYOW, and read/write/read hash ordering.
Run against an existing 1s --read-local 1 endpoint.
F1 (NO_WRITE_DROP) must fail the acknowledged-write oracle.
"""
import argparse
import json
import _lib
from _rlhash import stats, warm, delta, token, control_unit


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--rounds", type=int, default=512)
    p.add_argument("--unit-binary")
    a = p.parse_args(argv)
    control_unit(a.unit_binary, "copy")
    c, writer = _lib.Conn(a.host, a.port), _lib.Conn(a.host, a.port)
    try:
        key = "rlh:paper:ryow"
        c.must("DEL", key)
        c.must("HSET", key, "a", token(0), "b", token(0))
        warm(c, key)
        before = stats(c)
        for n in range(1, a.rounds + 1):
            v = token(n)
            writer.must("HSET", key, "a", v, "b", v)
            assert c.must("HGET", key, "a") == v, "R1: stale after acknowledged HSET"
            assert c.must("HMGET", key, "a", "b") == [v, v], "R1: stale HMGET"
            c.raw(_lib.encode("HMSET", key, "a", v, "b", v) + _lib.encode("HGETALL", key) +
                  _lib.encode("HGET", key, "a") + _lib.encode("HMGET", key, "a", "b"))
            replies = [c.read() for _ in range(4)]
            assert replies == [b"OK", [b"a", v, b"b", v], v, [v, v]], ("R3: pipeline RYOW", replies)
            warm(c, key)
            c.raw(_lib.encode("HGET", key, "a") + _lib.encode("HSET", key, "a", v, "b", v) +
                  _lib.encode("HGETALL", key))
            assert [c.read() for _ in range(3)] == [v, 0, [b"a", v, b"b", v]], "R5: pending read/write order"
        change = delta(before, stats(c))
        assert change["read_local_hash_hits"] > 0, "NOT-CHECKED: no local completions"
        print(json.dumps({"hash_ryow": "PASS", "rounds": a.rounds, "counters": change}, sort_keys=True))
    finally:
        c.close(); writer.close()
    return 0


if __name__ == "__main__": raise SystemExit(main())
