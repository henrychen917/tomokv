#!/usr/bin/env python3
"""P3/G2: writer HSET A then B; reader HGET B then A, with mixed owner/local reads.
Cross-key order is unconstrained. Per-key histories may never decrease when
the reader alternates local pairs, STRLEN, HRANDFIELD and HSCAN predecessors.
F1 is caught by the acknowledged-publication precondition as well as mixed venues.
"""
import argparse
import _lib
from _rlhash import token, generation, warm, coexist, concurrent, control_unit, fresh_campaign


def run_once(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--shape", choices=("pair", "strlen", "randfield", "hscan", "all"), default="all")
    p.add_argument("--seconds", type=float, default=2)
    p.add_argument("--min-checked", type=int, default=1000)
    p.add_argument("--unit-binary")
    a = p.parse_args(argv)
    control_unit(a.unit_binary, "copy")
    admin, ctl = _lib.Conn(a.host, a.port), _lib.Conn(a.host, a.port)
    # DEBUG proves one shard and one owner for both keys, matching rlorder_probe.
    keys = []
    try:
        candidates = ["rlh:paper:order:%d" % i for i in range(256)]
        placements = admin.must("DEBUG", "SHARDS", *candidates)
        target = placements[0][0]
        same = [k for k, row in zip(candidates, placements) if row[0] == target]
        assert len(same) >= 2, "NOT-CHECKED: same-shard geometry absent"
        # A same-shard pair can share one direct-mapped view slot for this boot's
        # hash seed; such a pair is never local together. Keep the first key and
        # take the first partner whose view coexists with it.
        for partner in same[1:]:
            keys = [same[0], partner]
            for key in keys:
                admin.must("DEL", key)
                admin.must("HSET", key, "f", token(0))
                warm(admin, key)
            for key in keys: ctl.must("HSET", key, "f", token(1))
            for key in keys:
                assert generation(admin.must("HGET", key, "f")) == 1, "acknowledged hash publication is stale"
                warm(admin, key)
            if coexist(admin, keys):
                print("hash_order pair %s %s (partner %d of %d)"
                      % (keys[0], partner, same.index(partner), len(same) - 1), flush=True)
                break
            admin.must("DEL", partner)
        else:
            raise AssertionError("NOT-CHECKED: no same-shard pair with coexisting views")
    finally:
        admin.close(); ctl.close()
    shapes = ("pair", "strlen", "randfield", "hscan") if a.shape == "all" else (a.shape,)
    def writer(c, stop, count):
        n = 1
        while not stop.is_set():
            n += 1
            c.raw(_lib.encode("HSET", keys[0], "f", token(n)) + _lib.encode("HSET", keys[1], "f", token(n)))
            assert [c.read(), c.read()] == [0, 0]
            count()
    def reader(c, stop, count):
        previous = [1, 1]
        turn = 0
        while not stop.is_set():
            shape = shapes[turn % len(shapes)]; turn += 1
            prefix = []
            if shape == "strlen": prefix = [("STRLEN", keys[1])]
            elif shape == "randfield": prefix = [("HRANDFIELD", keys[1], 1, "WITHVALUES")]
            elif shape == "hscan": prefix = [("HSCAN", keys[1], 0)]
            cmds = prefix + [("HGET", keys[1], "f"), ("HGET", keys[0], "f")]
            c.raw(b"".join(_lib.encode(*cmd) for cmd in cmds))
            replies = [c.read() for _ in cmds]
            if prefix:
                if shape == "strlen": assert isinstance(replies[0], _lib.RespError)
                else:
                    payload = replies[0] if shape == "randfield" else replies[0][1]
                    observed = generation(payload[1])
                    assert observed >= previous[1], ("owner read regressed", observed, previous)
                    previous[1] = observed
            b, first = generation(replies[-2]), generation(replies[-1])
            assert b >= previous[1] and first >= previous[0], ("SESSION-BACKWARDS", shape, previous, b, first)
            previous = [first, b]
            count()
    concurrent(a.host, a.port, [writer], [reader, reader], seconds=a.seconds, min_checked=a.min_checked)
    print("PASS hash_order", a.shape, flush=True)
    return 0


def main(argv=None):
    return fresh_campaign(lambda: run_once(argv))


if __name__ == "__main__": raise SystemExit(main())
