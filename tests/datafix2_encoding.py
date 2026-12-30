#!/usr/bin/env python3
"""CD4.15: per-boot string encoding contract, exact logical parity with Redis 7.4.10."""
import json

from compat3_lib import equal, run
from _lib import info
from rel11_encoding import MUTATIONS, SEEDS, cd415_expected, clock_ms, live_mutation, state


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
            expected = (live_mutation(server, seed, index, value) if target else
                        cd415_expected(seed, index, False))
            actual = tuple(None if row["encoding"] == "missing" else row["encoding"].encode()
                           for row in observed)
            label = f"{seed}/{index}:{command}"
            equal(actual, expected, "documented encoding " + label)
            print("ENCODING " + json.dumps(dict(case=label, target=target,
                  observed=[row["encoding"] for row in observed])), flush=True)
            # Each endpoint checked all three physical encodings above.
            # Compare the remaining logical fields and every command reply.
            for row in observed:
                del row["encoding"]
            out[label] = [result, expired, persisted, observed]
    c.must("SET", "k", "a")
    c.must("MULTI"); c.must("APPEND", "k", ""); c.must("OBJECT", "ENCODING", "k")
    out["EXEC"] = [c.must("EXEC"), state(c, "k")]
    expected = live_mutation(server, "a", 0, b"a")[0] if target else b"raw"
    equal(out["EXEC"][0], [1, expected], "EXEC observes encoding mutation")
    equal(out["EXEC"][1].pop("encoding"), expected.decode(), "EXEC installed encoding")
    out["EXEC"][0] = out["EXEC"][0][:1]
    return out


if __name__ == "__main__":
    run(probe, ["encoding"])
