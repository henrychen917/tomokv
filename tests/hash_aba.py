#!/usr/bin/env python3
"""P4: same-size DEL/HSET, DEL/RESTORE and EXEC recreation against an acknowledged floor.
Readers snapshot the newest acknowledged generation before issuing a read.
Absence during deletion is valid; a nonempty reply older than that floor is not.
--unit-binary additionally forces every retirement/publication window (F2/F3),
so a control cannot pass merely because the allocator did not reuse an address.
"""
import argparse
import threading
import _lib
from _rlhash import token, generation, warm, concurrent, control_unit, fresh_campaign


def run_once(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--shape", choices=("plain", "restore", "exec", "exec-restore", "all"), default="all")
    p.add_argument("--seconds", type=float, default=2)
    p.add_argument("--min-checked", type=int, default=1000)
    p.add_argument("--unit-binary")
    a = p.parse_args(argv)
    control_unit(a.unit_binary, "retire")
    control_unit(a.unit_binary, "publish")
    for shape in (("plain", "restore", "exec", "exec-restore") if a.shape == "all" else (a.shape,)):
        key = "rlh:paper:aba:" + shape
        admin = _lib.Conn(a.host, a.port)
        donor = key + ":donor"
        admin.must("DEL", key, donor)
        admin.must("HSET", key, "f", token(0))
        if "restore" in shape:
            # Match the decoder's allocation shape from the first generation.
            payload = admin.must("DUMP", key)
            admin.must("DEL", key); admin.must("RESTORE", key, 0, payload)
        warm(admin, key); admin.close()
        lock = threading.Lock()
        floor = [0]
        def writer(c, stop, count):
            n = 0
            while not stop.is_set():
                n += 1
                if "restore" in shape:
                    c.must("HSET", donor, "f", token(n))
                    replacement = ("RESTORE", key, 0, c.must("DUMP", donor))
                    installed = b"OK"
                else:
                    replacement = ("HSET", key, "f", token(n))
                    installed = 1
                if shape in ("plain", "restore"):
                    assert c.must("DEL", key) == 1
                    assert c.must(*replacement) == installed
                else:
                    c.raw(_lib.encode("MULTI") + _lib.encode("DEL", key) +
                          _lib.encode(*replacement) + _lib.encode("EXEC"))
                    assert [c.read() for _ in range(4)] == [b"OK", b"QUEUED", b"QUEUED", [1, installed]]
                with lock: floor[0] = n
                # These reads exercise cache admission between recreations.
                for _ in range(3):
                    assert generation(c.must("HGET", key, "f")) == n, "writer read reused a stale source address"
                count()
        def reader(c, stop, count):
            while not stop.is_set():
                with lock: minimum = floor[0]
                value = c.must("HGET", key, "f")
                if value is not None:
                    assert generation(value) >= minimum, ("HASH-ABA", shape, minimum, value)
                    count()
        concurrent(a.host, a.port, [writer], [reader, reader], seconds=a.seconds, min_checked=a.min_checked)
        print("PASS hash_aba", shape, flush=True)
    return 0


def main(argv=None):
    return fresh_campaign(lambda: run_once(argv))


if __name__ == "__main__": raise SystemExit(main())
