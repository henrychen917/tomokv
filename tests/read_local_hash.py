#!/usr/bin/env python3
"""G1: exact replies/counters and hash-view product behavior on an existing endpoint.

--transcript emits the differential wire transcript (works with read-local 0).
--reference consumes a transcript from the control boot and requires byte identity.
No server is launched. Missing mechanism evidence is a failure, never a skip.
"""
import argparse
import json
import time
from pathlib import Path
import _lib
from _rlhash import stats, warm, delta


class WireFile:
    def __init__(self, stream):
        self.stream, self.bytes = stream, bytearray()
    def read(self, size):
        data = self.stream.read(size); self.bytes.extend(data); return data
    def readline(self):
        data = self.stream.readline(); self.bytes.extend(data); return data
    def close(self):
        self.stream.close()


def transcript(host, port):
    out = []
    for resp in (2, 3):
        c = _lib.Conn(host, port)
        c.must("HELLO", resp)
        c.file = WireFile(c.file)
        def issue(*args):
            c.file.bytes.clear()
            result = c.cmd(*args)
            out.append(c.file.bytes.hex())
            return result
        for shape, width, count in (("embedded", 3, 2), ("compact", 32, 8), ("table", 100, 10)):
            key = "rlh:diff:" + shape
            issue("DEL", key)
            pairs = [b"", b"", b"f\0\r\n", b"v\0\r\n"]
            for n in range(count):
                pairs += ["f%d" % n, chr(65 + n) * width]
            issue("HSET", key, *pairs)
            for _ in range(4): issue("HGETALL", key)
            for verb, tail in (("HGETALL", ()), ("HKEYS", ()), ("HVALS", ()), ("HLEN", ()),
                               ("HGET", ("f0",)), ("HGET", ("absent",)), ("HGET", (b"f\0\r\n",)),
                               ("HMGET", ("f0", "absent", "f0", "")), ("HEXISTS", ("f1",)),
                               ("HEXISTS", ("absent",)), ("HSTRLEN", ("f0",)), ("HSTRLEN", ("absent",))):
                issue(verb, key, *tail)
                issue(verb, key + ":missing", *tail)
            issue("HSETNX", key, "f0", "unchanged")
            issue("HINCRBY", key, "number", 5)
            issue("HINCRBYFLOAT", key, "number", "0.5")
            issue("HDEL", key, "f1", "absent")
            issue("HMSET", key, "new", "new-value")
            for _ in range(3): issue("HGETALL", key)
            issue("SET", key, "string")
            issue("HGET", key, "f0")
            issue("DEL", key)
        c.close()
    return out


def product(host, port):
    c, writer = _lib.Conn(host, port), _lib.Conn(host, port)
    start = stats(c)
    key = "rlh:product"
    try:
        c.must("DEL", key)
        c.must("HSET", key, "a", "old", "b", "old")
        warm(c, key)
        before = stats(c)
        cmds = [("HGETALL", key), ("HGET", key, "a"), ("HMGET", key, "a", "b", "absent"),
                ("HLEN", key), ("HEXISTS", key, "a"), ("HSTRLEN", key, "a"),
                ("HKEYS", key), ("HVALS", key)]
        expected = [[b"a", b"old", b"b", b"old"], b"old", [b"old", b"old", None],
                    2, 1, 3, [b"a", b"b"], [b"old", b"old"]]
        for _ in range(8):
            c.raw(b"".join(_lib.encode(*cmd) for cmd in cmds))
            assert [c.read() for cmd in cmds] == expected
        change = delta(before, stats(c))
        assert change["read_local_hash_hits"] == 64 and change["read_local_hash_fallbacks"] == 0, change
        print("PASS G1 exact local counters: 64/64, zero fallback")
        # Acknowledged cross-client writes and pipelined same-connection RYOW.
        for n in range(32):
            value = str(n).encode()
            writer.must("HSET", key, "a", value, "b", value)
            assert c.must("HMGET", key, "a", "b") == [value, value], "acknowledged write went stale"
            c.raw(_lib.encode("HSET", key, "a", value, "b", value) +
                  _lib.encode("HGET", key, "a") + _lib.encode("HMGET", key, "b", "a"))
            assert [c.read(), c.read(), c.read()] == [0, value, [value, value]], "RYOW"
        warm(c, key)
        c.raw(_lib.encode("HGET", key, "a") + _lib.encode("HSET", key, "a", "later") +
              _lib.encode("HGET", key, "a"))
        assert [c.read(), c.read(), c.read()] == [b"31", 0, b"later"], "younger write overtook read"
        print("PASS G1 RYOW and pending-read/write order")
        for n in range(16):
            writer.must("SET", key, "string")
            assert isinstance(c.cmd("HGET", key, "a"), _lib.RespError)
            writer.must("DEL", key)
            writer.must("HSET", key, "a", n)
            assert c.must("HGET", key, "a") == str(n).encode()
            writer.must("RENAME", key, key + ":renamed")
            assert c.must("HGET", key, "a") is None
            writer.must("RENAME", key + ":renamed", key)
            assert c.must("HGET", key, "a") == str(n).encode()
            warm(c, key)
        print("PASS G1 type changes DEL and RENAME")
        # Key TTL may serve locally before expiry; field TTL never admits a view.
        c.must("PEXPIRE", key, 100)
        warm(c, key)
        time.sleep(.15)
        assert c.must("HGET", key, "a") is None
        c.must("HSET", key, "a", "v")
        c.must("HPEXPIRE", key, 100000, "FIELDS", 1, "a")
        before = stats(c)
        for _ in range(8): assert c.must("HGET", key, "a") == b"v"
        change = delta(before, stats(c))
        assert change["read_local_hash_hits"] == 0 and change["read_local_hash_refused_ttl"] > 0, change
        c.must("HPERSIST", key, "FIELDS", 1, "a")
        c.must("DEL", key)
        c.must("HSET", key, "a", "v")
        warm(c, key)
        print("PASS G1 key TTL and field-TTL refusal")
        for verb, deadline in (("HEXPIRE", 600), ("HEXPIREAT", int(time.time()) + 600),
                               ("HPEXPIREAT", int(time.time() * 1000) + 600000)):
            writer.must("DEL", key); writer.must("HSET", key, "a", "v"); warm(c, key)
            assert writer.must(verb, key, deadline, "FIELDS", 1, "a") == [1]
            before = stats(c)
            for _ in range(4): assert c.must("HGET", key, "a") == b"v"
            change = delta(before, stats(c))
            assert change["read_local_hash_hits"] == 0 and change["read_local_hash_refused_ttl"] > 0
            assert writer.must("HPERSIST", key, "FIELDS", 1, "a") == [1]
        writer.must("HPEXPIRE", key, 50, "FIELDS", 1, "a")
        time.sleep(.08)
        assert c.must("HGET", key, "a") is None, "expired hash field survived"
        writer.must("DEL", key); writer.must("HSET", key, "a", "v"); warm(c, key)
        print("PASS G1 field-TTL write families and actual field expiry")
        c.must("WATCH", key)
        before = stats(c)
        assert c.must("HGET", key, "a") == b"v"
        assert delta(before, stats(c))["read_local_hash_fallback_other"] == 1
        c.must("UNWATCH")
        print("PASS G1 WATCH owner fallback")
        # One limit in bytes for a shard: neither the number of fields nor the size of a value has
        # its own. A hash above the limit is refused, one far below it is not.
        limit = int(_lib.info(c, "server")["hash_view_limit"])
        for fields, width in ((129, 1), (1, 5000)):
            c.must("DEL", capkey := "rlh:fits:%d" % fields)
            c.must("HSET", capkey, *[a for i in range(fields) for a in ("f%d" % i, "x" * width)])
            warm(c, capkey)
        for fields, width in ((limit // 16, 1), (1, limit)):
            capkey = "rlh:cap:%d" % fields
            c.must("DEL", capkey)
            for i in range(0, fields, 1000):
                c.must("HSET", capkey, *[a for j in range(i, min(fields, i + 1000)) for a in ("f%d" % j, "x" * width)])
            before = stats(c)
            for _ in range(4): assert c.must("HLEN", capkey) == fields
            change = delta(before, stats(c))
            assert change["read_local_hash_hits"] == 0 and change["read_local_hash_refused_cap"] > 0, change
        print("PASS G1 one byte limit")
        # Tracking must observe a read completed locally, and deliver the later invalidation.
        tracking = _lib.Conn(host, port)
        try:
            tracking.must("HELLO", 3)
            tracking.must("CLIENT", "TRACKING", "ON")
            before = stats(c)
            assert tracking.must("HGET", key, "a") == b"v"
            assert delta(before, stats(c))["read_local_hash_hits"] == 1
            writer.must("HSET", key, "a", "invalidated")
            tracking.send("PING")
            invalidated = False
            pong = False
            for _ in range(8):
                reply = tracking.read()
                pong |= reply == b"PONG"
                invalidated |= reply == [b"invalidate", [key.encode()]]
                # PING is effect-free: its reply is not a fence for a different
                # connection's asynchronous invalidation delivery. Require both
                # messages; a missing invalidation still fails at the socket timeout.
                if invalidated and pong: break
            assert invalidated, "local read did not register tracking"
            assert pong, "tracking connection did not answer PING"
        finally: tracking.close()
        print("PASS G1 CLIENT TRACKING local registration")
        sub = _lib.Conn(host, port)
        try:
            c.must("CONFIG", "SET", "notify-keyspace-events", "Em")
            sub.must("SUBSCRIBE", "__keyevent@0__:keymiss")
            assert c.must("HGET", "rlh:absent-keymiss", "a") is None
            assert sub.read() == [b"message", b"__keyevent@0__:keymiss", b"rlh:absent-keymiss"]
        finally:
            sub.close()
            c.must("CONFIG", "SET", "notify-keyspace-events", "")
        print("PASS G1 keymiss notification")
        for verb in ("FLUSHDB", "FLUSHALL"):
            c.must("HSET", key, "a", "before-flush")
            warm(c, key)
            writer.must(verb)
            assert c.must("HGETALL", key) == []
        print("PASS G1 FLUSHDB/FLUSHALL invalidation")
        # View bytes never change the hash object's encoding/accounted footprint,
        # and admission must refuse an over-limit store without changing reads.
        budgetkey = "rlh:memory-budget"
        c.must("HSET", budgetkey, "f", "value")
        size = c.must("MEMORY", "USAGE", budgetkey)
        encoding = c.must("OBJECT", "ENCODING", budgetkey)
        warm(c, budgetkey)
        assert c.must("MEMORY", "USAGE", budgetkey) == size
        assert c.must("OBJECT", "ENCODING", budgetkey) == encoding
        c.must("DEL", budgetkey); c.must("HSET", budgetkey, "f", "value")
        c.must("CONFIG", "SET", "maxmemory", 1)
        before = stats(c)
        for _ in range(4): assert c.must("HGET", budgetkey, "f") == b"value"
        change = delta(before, stats(c))
        assert change["read_local_hash_hits"] == 0 and change["read_local_hash_refused_budget"] > 0, change
        denied = writer.cmd("HSET", budgetkey, "f", "denied")
        assert isinstance(denied, _lib.RespError) and str(denied).startswith("OOM"), denied
        c.must("CONFIG", "SET", "maxmemory", 0)
        assert c.must("HGET", budgetkey, "f") == b"value"
        warm(c, budgetkey)
        assert c.must("MEMORY", "USAGE", budgetkey) == size
        print("PASS G1 object accounting, encoding, maxmemory admission and DENYOOM")
        # Local LFU touches must be observable without owner-side hash reads.
        c.must("CONFIG", "SET", "maxmemory", 1024 * 1024 * 1024)
        c.must("CONFIG", "SET", "maxmemory-policy", "allkeys-lfu")
        c.must("HSET", key, "a", "lfu")
        warm(c, key)
        old = c.must("OBJECT", "FREQ", key)
        before = stats(c)
        for _ in range(1024): assert c.must("HGET", key, "a") == b"lfu"
        assert delta(before, stats(c))["read_local_hash_hits"] == 1024
        assert c.must("OBJECT", "FREQ", key) > old, "LFU did not record local accesses"
        c.must("CONFIG", "SET", "maxmemory-policy", "allkeys-lru")
        # Idle time counts in steps of 256 s. evict_battery.py lruclock waits for one.
        assert c.must("HGET", key, "a") == b"lfu"
        assert c.must("OBJECT", "IDLETIME", key) == 0, "LRU did not record local access"
        c.must("CONFIG", "SET", "maxmemory", 0)
        c.must("CONFIG", "SET", "maxmemory-policy", "noeviction")
        print("PASS G1 LFU/LRU touches")
        end = stats(c)
        assert end["read_local_hash_hits"] > start["read_local_hash_hits"]
        assert end["read_local_hash_views_built"] > start["read_local_hash_views_built"]
        print(json.dumps({"G1": "PASS", "counters": delta(start, end)}, sort_keys=True))
        c.must("CONFIG", "RESETSTAT")
        reset = stats(c)
        gauges = {"read_local_hash_view_count", "read_local_hash_view_bytes"}
        assert reset["read_local_hash_view_count"] > 0, "RESETSTAT dropped the armed views"
        assert all(v == 0 for k, v in reset.items()
                   if k.startswith("read_local_hash_") and k not in gauges), reset
        assert c.must("HGET", key, "a") == b"lfu"
        after_reset = stats(c)
        assert after_reset["read_local_hash_hits"] == 1
        assert after_reset["read_local_hash_views_built"] == 0, "RESETSTAT forced a rebuild"
        print("PASS G1 RESETSTAT resets hash counters and preserves the cached view")
    finally:
        c.close(); writer.close()


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("host", nargs="?", default="127.0.0.1")
    p.add_argument("port", nargs="?", type=int, default=21000)
    p.add_argument("--transcript")
    p.add_argument("--reference")
    p.add_argument("--transcript-only", action="store_true")
    a = p.parse_args(argv)
    wire = transcript(a.host, a.port)
    if a.transcript: Path(a.transcript).write_text(json.dumps(wire))
    if a.reference:
        reference = json.loads(Path(a.reference).read_text())
        assert wire == reference, ("hash transcript differs from read-local 0",
                                  [(i, bytes.fromhex(x), bytes.fromhex(y)) for i, (x, y) in
                                   enumerate(zip(reference, wire)) if x != y][:8], len(reference), len(wire))
        print("PASS G1 differential: %d byte-identical RESP replies" % len(wire))
    if not a.transcript_only: product(a.host, a.port)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
