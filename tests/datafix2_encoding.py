#!/usr/bin/env python3
"""CD4.15: measured 1.1 encoding contract, exact logical parity with Redis 7.4.10."""
import json

from compat3_lib import equal, run
from _lib import info
from rel11_encoding import MUTATIONS, SEEDS, cd415_expected, clock_ms, state


def probe(c, _case):
    server = info(c, "server")
    equal(server["redis_version"], "7.4.10", "pinned encoding oracle/compatibility")
    target = "tomokv_version" in server
    out = {}
    for seed, value in SEEDS:
        for index, command in enumerate(MUTATIONS):
            c.must("DEL", "k")
            if value is not None:
                equal(c.must("SET", "k", value), b"OK", "seed")
            result = c.must(command[0], "k", *command[1:])
            observed = [state(c, "k")]
            before = clock_ms(c)
            expired = c.must("PEXPIRE", "k", 60000)
            deadline = c.must("PEXPIRETIME", "k")
            after = clock_ms(c)
            if expired:
                assert before + 60000 <= deadline <= after + 60000, (before, deadline, after)
            else:
                equal(deadline, -2, "missing expiry")
            observed.append(state(c, "k"))
            persisted = c.must("PERSIST", "k")
            observed.append(state(c, "k"))
            equal(observed[2]["ttl"], -1 if persisted else -2, "PERSIST removes deadline")
            expected = cd415_expected(seed, index, target)
            actual = tuple(None if row["encoding"] == "missing" else row["encoding"].encode()
                           for row in observed)
            label = f"{seed}/{index}:{command}"
            equal(actual, expected, "documented encoding " + label)
            print("ENCODING " + json.dumps(dict(case=label, target=target,
                  observed=[row["encoding"] for row in observed])), flush=True)
            # Keep exact cross-server comparison for each agreeing encoding.
            # Only a literal, asserted difference is removed from that comparison;
            # values, lengths, types, TTLs and all three command replies remain.
            redis = cd415_expected(seed, index, False)
            tomo = cd415_expected(seed, index, True)
            for phase, row in enumerate(observed):
                if redis[phase] != tomo[phase]:
                    del row["encoding"]
            out[label] = [result, expired, persisted, observed]
    c.must("SET", "k", "a")
    c.must("MULTI"); c.must("APPEND", "k", ""); c.must("OBJECT", "ENCODING", "k")
    out["EXEC"] = [c.must("EXEC"), state(c, "k")]
    equal(out["EXEC"][0], [1, b"raw"], "EXEC observes encoding mutation")
    return out


if __name__ == "__main__":
    run(probe, ["encoding"])
