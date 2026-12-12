#!/usr/bin/env python3
"""P2/G3: immutable hash reads against whole-command and MULTI/EXEC writes.
Every HGETALL/HMGET must contain exactly one generation. EXEC updates halves
of one hash, or whole values on two hashes; the two-hash reader checks its
connection's nondecreasing generation order for each key. --unit-binary adds the forced
undecided-publication invariant witness (F4), without relying on scheduling.
"""
import argparse
import _lib
from _rlhash import fields, token, values, warm, concurrent, control_unit, fresh_campaign


def run_once(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--shape", choices=("hmset", "exec", "exec-pair", "exec-replace", "all"), default="all")
    p.add_argument("--seconds", type=float, default=2)
    p.add_argument("--min-checked", type=int, default=1000)
    p.add_argument("--unit-binary")
    a = p.parse_args(argv)
    control_unit(a.unit_binary, "publish")
    shapes = ("hmset", "exec", "exec-pair", "exec-replace") if a.shape == "all" else (a.shape,)
    for shape in shapes:
        keys = ["rlh:paper:torn:" + shape + ":a", "rlh:paper:torn:" + shape + ":b"]
        nfields = 8
        admin = _lib.Conn(a.host, a.port)
        if shape == "exec-replace":
            candidates = ["rlh:torn:crossowner:%d" % i for i in range(128)]
            placement = admin.must("DEBUG", "SHARDS", *candidates)
            keys = [candidates[0], next(k for k, where in zip(candidates, placement)
                                       if where[1] != placement[0][1])]
            assert len({row[1] for row in admin.must("DEBUG", "SHARDS", *keys)}) == 2
        for key in keys:
            admin.must("DEL", key)
            admin.must("HSET", key, *fields(nfields, token(0)))
            if shape == "exec-replace":
                payload = admin.must("DUMP", key)
                admin.must("DEL", key); admin.must("RESTORE", key, 0, payload)
            warm(admin, key)
        admin.close()
        def writer(c, stop, count):
            n = 0
            while not stop.is_set():
                n += 1; v = token(n)
                if shape == "exec-replace":
                    # Two owner reads within EXEC must refuse admission while the
                    # record is undecided. RESTORE bypasses hash write wrappers;
                    # following plain recreations expose any leaked source by ABA.
                    donor = keys[1]
                    c.must("HSET", donor, *fields(nfields, v))
                    payload = c.must("DUMP", donor)
                    transaction = [("MULTI",), ("HSET", keys[0], "f0", v),
                                   ("HGETALL", keys[0]), ("HGETALL", keys[0]),
                                   ("RESTORE", keys[0], 0, payload, "REPLACE"),
                                   ("HSET", donor, "f0", v), ("EXEC",)]
                    c.raw(b"".join(_lib.encode(*cmd) for cmd in transaction))
                    replies = [c.read() for _ in transaction]
                    assert replies[:6] == [b"OK"] + [b"QUEUED"] * 5, replies
                    done = replies[-1]
                    assert done[0] == 0 and done[3:] == [b"OK", 0], replies
                    # The writing connection sees its own intermediate update;
                    # foreign readers may see only the whole committed generation.
                    for reply in done[1:3]:
                        intermediate = dict(zip(reply[::2], reply[1::2]))
                        assert intermediate == {("f%d" % i).encode(): token(n if i == 0 else n-1)
                                                for i in range(nfields)}, intermediate
                    for _ in range(8):
                        n += 1
                        c.must("HSET", donor, *fields(nfields, token(n)))
                        payload = c.must("DUMP", donor)
                        assert c.must("DEL", keys[0]) == 1
                        assert c.must("RESTORE", keys[0], 0, payload) == b"OK"
                        assert values(c.must("HGETALL", keys[0]), nfields, "HGETALL") == n, \
                            "UNSAFE-HASH-VIEW: stale after EXEC and acknowledged RESTORE"
                        count()
                    continue
                if shape == "hmset":
                    assert c.must("HMSET", keys[0], *fields(nfields, v)) == b"OK"
                else:
                    if shape == "exec":
                        first = ["HSET", keys[0], *fields(nfields // 2, v)]
                        last = ["HSET", keys[0], *[item for i in range(nfields // 2, nfields)
                                                 for item in ("f%d" % i, v)]]
                    else:
                        first, last = [["HSET", k, *fields(nfields, v)] for k in keys]
                    c.raw(_lib.encode("MULTI") + _lib.encode(*first) + _lib.encode(*last) + _lib.encode("EXEC"))
                    assert [c.read() for _ in range(4)] == [b"OK", b"QUEUED", b"QUEUED", [0, 0]]
                count()
        def reader(c, stop, count):
            per_key = {}
            while not stop.is_set():
                commands = [("HGETALL", keys[0])]
                if shape == "exec-pair": commands.append(("HMGET", keys[1], *["f%d" % i for i in range(nfields)]))
                else: commands.append(("HMGET", keys[0], *["f%d" % i for i in range(nfields)]))
                c.raw(b"".join(_lib.encode(*cmd) for cmd in commands))
                for cmd in commands:
                    reply = c.read()
                    if shape == "exec-replace" and reply == ([] if cmd[0] == "HGETALL" else [None] * nfields):
                        continue  # A separate plain DEL has an intentional absence interval.
                    n = values(reply, nfields, cmd[0])
                    prior = per_key.get(cmd[1], 0)
                    assert n >= prior, ("TORN/SESSION-BACKWARDS", shape, cmd[1], prior, n)
                    per_key[cmd[1]] = n
                    count()
        totals = concurrent(a.host, a.port, [writer], [reader, reader], seconds=a.seconds, min_checked=a.min_checked)
        if shape == "exec-replace":
            transactions = totals["writes"] // 8
            assert transactions > 0 and totals["counters"]["read_local_hash_dropped_atomic"] > 0, \
                "NOT-CHECKED: cross-owner transaction never invalidated a published view"
            # Each completed transaction issues two owner HGETALLs after its
            # first write, while the same key's atomic record is undecided.
            # This is a live admission invariant as well as a reply oracle. F4
            # must fail it even when later invalidation masks a stale reply.
            assert totals["counters"]["read_local_hash_refused_unsafe"] >= 2 * transactions, \
                ("UNSAFE-HASH-VIEW admission during EXEC", transactions, totals["counters"])
        print("PASS hash_torn", shape, flush=True)
    return 0


def main(argv=None):
    return fresh_campaign(lambda: run_once(argv))


if __name__ == "__main__": raise SystemExit(main())
