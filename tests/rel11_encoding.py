#!/usr/bin/env python3
"""Release 1.1 encoding observations. Correctness only; owns every PID it boots.

The JSON receipt keeps replies, value digests, lengths, types and expiry checks,
as well as encodings. Markdown has one row per observation, including restarts.
Run with the pinned release binary; no source-derived encoding oracle is used.
"""
import argparse
import contextlib
import hashlib
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import time

from _lib import Conn, RespError, info, wait_ready

ROOT = Path(__file__).resolve().parents[1]
KEY = "rel11:{k}:key"
SRC = "rel11:{k}:src"
LENGTHS = (0, 1, 44, 45, 192, 193, 512, 513, 1024, 1025, 8191, 8192, 8193, 1048576)
INTEGERS = ("0", "5", "-5", "9223372036854775807", "-9223372036854775808",
            "9223372036854775808", "18446744073709551615", "-9223372036854775809",
            " 5", "05", "-0", "+5", "5 ", "5.0", "5e0")
MUTATIONS = (("APPEND", ""), ("APPEND", "z"), ("SETRANGE", 0, ""),
             ("SETRANGE", 0, "a"), ("SETBIT", 0, 0), ("SETBIT", 0, 1),
             ("BITFIELD", "GET", "u8", 0), ("BITFIELD", "SET", "u8", 0, 97),
             ("BITFIELD", "OVERFLOW", "FAIL", "INCRBY", "u8", 0, 999))
SEEDS = (("missing", None), ("empty", b""), ("a", b"a"), ("int5", b"5"),
         ("200", b"x" * 200))


# Measured on the pinned 1.1 candidate, battery-7. These are literal release
# expectations, not values computed from the server implementation.
# Codes: E=embstr, R=raw, I=int, -=missing; order is write/PEXPIRE/PERSIST.
CD415_ENCODINGS = {
    ('missing', 0): ('EEE', 'EEE'),
    ('missing', 1): ('EEE', 'EEE'),
    ('missing', 2): ('---', '---'),
    ('missing', 3): ('RRR', 'REE'),
    ('missing', 4): ('RRR', 'REE'),
    ('missing', 5): ('RRR', 'REE'),
    ('missing', 6): ('---', '---'),
    ('missing', 7): ('RRR', 'REE'),
    ('missing', 8): ('RRR', 'REE'),
    ('empty', 0): ('RRR', 'REE'),
    ('empty', 1): ('RRR', 'REE'),
    ('empty', 2): ('EEE', 'EEE'),
    ('empty', 3): ('RRR', 'REE'),
    ('empty', 4): ('RRR', 'REE'),
    ('empty', 5): ('RRR', 'REE'),
    ('empty', 6): ('EEE', 'EEE'),
    ('empty', 7): ('RRR', 'REE'),
    ('empty', 8): ('RRR', 'REE'),
    ('a', 0): ('RRR', 'REE'),
    ('a', 1): ('RRR', 'REE'),
    ('a', 2): ('EEE', 'EEE'),
    ('a', 3): ('RRR', 'REE'),
    ('a', 4): ('RRR', 'REE'),
    ('a', 5): ('RRR', 'REE'),
    ('a', 6): ('EEE', 'EEE'),
    ('a', 7): ('RRR', 'REE'),
    ('a', 8): ('RRR', 'REE'),
    ('int5', 0): ('RRR', 'REE'),
    ('int5', 1): ('RRR', 'REE'),
    ('int5', 2): ('III', 'III'),
    ('int5', 3): ('RRR', 'REE'),
    ('int5', 4): ('RRR', 'REE'),
    ('int5', 5): ('RRR', 'REE'),
    ('int5', 6): ('III', 'III'),
    ('int5', 7): ('RRR', 'REE'),
    ('int5', 8): ('RRR', 'REE'),
    ('200', 0): ('RRR', 'REE'),
    ('200', 1): ('RRR', 'REE'),
    ('200', 2): ('RRR', 'EEE'),
    ('200', 3): ('RRR', 'REE'),
    ('200', 4): ('RRR', 'REE'),
    ('200', 5): ('RRR', 'REE'),
    ('200', 6): ('RRR', 'EEE'),
    ('200', 7): ('RRR', 'REE'),
    ('200', 8): ('RRR', 'REE'),
}
WATCH_ENCODINGS = {513: (b"raw", b"embstr"), 1024: (b"raw", b"embstr"),
                   8192: (b"raw", b"raw"), 8193: (b"raw", b"raw"),
                   200000: (b"raw", b"raw")}

def cd415_expected(seed, command_index, target):
    codes = CD415_ENCODINGS[seed, command_index][int(target)]
    names = {"E": b"embstr", "R": b"raw", "I": b"int", "-": None}
    return tuple(names[code] for code in codes)


def encoding_contract_markdown():
    """The same literals drive CD4.15/CD4.9 and the checked documentation table."""
    lines = ["| Case | Redis 7.4.10 | TomoKV 1.1 | Reason |",
             "| --- | --- | --- | --- |"]
    for (seed, index), (redis, tomo) in CD415_ENCODINGS.items():
        if redis == tomo:
            continue
        command = " ".join(map(str, MUTATIONS[index]))
        def names(target):
            return " / ".join("null" if value is None else value.decode() for value in cd415_expected(seed, index, target))
        reason = ("Wider initial embedding; this command does not materialize a raw value."
                  if index in (2, 6) else "TTL reheader rebuilds the external value into its object block.")
        lines.append(f"| CD4.15 {seed}: `{command}` (write / PEXPIRE / PERSIST) | {names(False)} | {names(True)} | {reason} |")
    for size, (redis, tomo) in WATCH_ENCODINGS.items():
        if redis != tomo:
            lines.append(f"| CD4.9 successful SET, {size} bytes | {redis.decode()} | {tomo.decode()} | Owner builds inside the object block; below the prebuild boundary. |")
    return "\n".join(lines) + "\n"



def wire(value):
    if isinstance(value, bytes):
        if len(value) > 128:
            return {"bytes": len(value), "sha256": hashlib.sha256(value).hexdigest()}
        return {"hex": value.hex()}
    if isinstance(value, RespError):
        return {"error": value.message.decode(errors="replace")}
    if isinstance(value, (list, tuple)):
        return [wire(item) for item in value]
    return value


def clock_ms(c):
    seconds, micros = c.must("TIME")
    return int(seconds) * 1000 + int(micros) // 1000


def checked(c, command):
    reply = c.cmd(*command)
    assert not isinstance(reply, RespError), (command[:2], reply)
    return reply


def state(c, key):
    kind = c.must("TYPE", key).decode()
    commands = {"string": ("GET", key), "list": ("LRANGE", key, 0, -1),
                "hash": ("HGETALL", key), "set": ("SMEMBERS", key),
                "zset": ("ZRANGE", key, 0, -1, "WITHSCORES"),
                "stream": ("XRANGE", key, "-", "+")}
    value = c.must(*commands[kind]) if kind != "none" else None
    if kind == "hash":
        value = sorted(zip(value[::2], value[1::2]))
    if kind == "set":
        value = sorted(value)
    lengths = {"string": "STRLEN", "list": "LLEN", "hash": "HLEN", "set": "SCARD",
               "zset": "ZCARD", "stream": "XLEN"}
    size = c.must(lengths[kind], key) if kind != "none" else 0
    encoding = c.must("OBJECT", "ENCODING", key)
    before = clock_ms(c)
    ttl = c.must("PTTL", key)
    deadline = c.must("PEXPIRETIME", key)
    after = clock_ms(c)
    if deadline >= 0:
        assert before <= deadline - ttl <= after, (key, before, ttl, deadline, after)
    else:
        assert ttl == deadline, (key, ttl, deadline)
    return dict(encoding=encoding.decode() if encoding else "missing", type=kind,
                length=size, value=wire(value), ttl="expires" if ttl >= 0 else ttl)


class Battery:
    def __init__(self, c, target):
        self.c, self.target, self.rows = c, target, {}

    def add(self, label, key=KEY, replies=(), ttl=None, evidence=None):
        assert label not in self.rows, label
        row = state(self.c, key)
        if ttl is not None:
            assert row["ttl"] == ttl, (label, "TTL", row["ttl"], ttl)
        row["replies"] = wire(replies)
        if evidence is not None:
            row["evidence"] = evidence
        self.rows[label] = row
        print(json.dumps(dict(case=label, target=self.target, **row)), flush=True)

    def reset(self, value=None):
        self.c.must("DEL", KEY, SRC)
        if value is not None:
            assert self.c.must("SET", KEY, value) == b"OK"

    def lengths(self, prefix="SET"):
        for n in LENGTHS:
            self.reset()
            result = self.c.must("SET", KEY, b"x" * n)
            self.add(f"{prefix}/length={n}", replies=[result], ttl=-1)
        for value in INTEGERS:
            self.reset()
            result = self.c.must("SET", KEY, value)
            self.add(f"{prefix}/integer={value!r}", replies=[result], ttl=-1)

    def builders(self):
        c = self.c
        for n in (1, 45, 193, 513, 1024, 8193):
            value = b"a" * n
            for name in ("SET NX", "SET XX", "SET GET", "SET EX", "SET PX", "SET EXAT",
                         "SET PXAT", "SET KEEPTTL", "SETEX", "PSETEX", "SETNX", "MSET",
                         "GETSET", "GETDEL+SET", "APPEND missing", "SETRANGE missing",
                         "SETBIT missing", "BITFIELD missing", "BITOP", "COPY", "RENAME",
                         "RESTORE", "script", "EXEC"):
                self.reset()
                replies = []
                expected_ttl = -1
                if name in ("SET XX", "SET GET", "GETSET", "GETDEL+SET", "SET KEEPTTL"):
                    c.must("SET", KEY, "old")
                if name == "SET KEEPTTL":
                    c.must("PEXPIREAT", KEY, 2000000000000)
                    expected_ttl = "expires"
                if name.startswith("SET "):
                    option = name.split()[1]
                    tail = {"EX": (60,), "PX": (60000,), "EXAT": (2000000000,),
                            "PXAT": (2000000000000,)}.get(option, ())
                    if tail:
                        expected_ttl = "expires"
                    replies.append(c.must("SET", KEY, value, option, *tail))
                elif name in ("SETEX", "PSETEX"):
                    replies.append(c.must(name, KEY, 60 if name == "SETEX" else 60000, value))
                    expected_ttl = "expires"
                elif name in ("SETNX", "GETSET"):
                    replies.append(c.must(name, KEY, value))
                elif name == "MSET":
                    replies.append(c.must("MSET", KEY, value, SRC, value))
                elif name == "GETDEL+SET":
                    replies.extend((c.must("GETDEL", KEY), c.must("SET", KEY, value)))
                elif name == "APPEND missing":
                    replies.append(c.must("APPEND", KEY, value))
                elif name == "SETRANGE missing":
                    replies.append(c.must("SETRANGE", KEY, 0, value))
                elif name == "SETBIT missing":
                    replies.append(c.must("SETBIT", KEY, n * 8 - 1, 1))
                elif name == "BITFIELD missing":
                    replies.append(c.must("BITFIELD", KEY, "SET", "u8", (n - 1) * 8, 97))
                elif name in ("BITOP", "COPY", "RENAME", "RESTORE"):
                    c.must("SET", SRC, value)
                    if name == "BITOP":
                        replies.append(c.must("BITOP", "OR", KEY, SRC))
                    elif name == "COPY":
                        replies.append(c.must("COPY", SRC, KEY))
                    elif name == "RENAME":
                        replies.append(c.must("RENAME", SRC, KEY))
                    else:
                        replies.append(c.must("RESTORE", KEY, 0, c.must("DUMP", SRC)))
                elif name == "script":
                    replies.append(c.must("EVAL", "return redis.call('SET',KEYS[1],ARGV[1])", 1, KEY, value))
                else:
                    replies.extend((c.must("MULTI"), c.must("SET", KEY, value), c.must("EXEC")))
                self.add(f"build/{name}/{n}", replies=replies, ttl=expected_ttl)
        for command in (("INCR",), ("INCRBY", 5), ("INCRBYFLOAT", "0.5"), ("DECR",), ("DECRBY", 5)):
            self.reset()
            self.add("build/" + command[0], replies=[c.must(command[0], KEY, *command[1:])], ttl=-1)

    def afterwards(self):
        c = self.c
        # Same 45 probes as CD4.15, including all three observations, not just the final one.
        for seed, value in SEEDS:
            for index, command in enumerate(MUTATIONS):
                self.reset(value)
                result = c.must(command[0], KEY, *command[1:])
                base = f"CD4.15/{seed}/{index}:{command[0]}"
                self.add(base + "/write", replies=[result])
                before = clock_ms(c)
                expired = c.must("PEXPIRE", KEY, 60000)
                deadline = c.must("PEXPIRETIME", KEY)
                after = clock_ms(c)
                if expired:
                    assert before + 60000 <= deadline <= after + 60000
                self.add(base + "/PEXPIRE", replies=[expired], ttl="expires" if expired else -2)
                persisted = c.must("PERSIST", KEY)
                self.add(base + "/PERSIST", replies=[persisted], ttl=-1 if persisted else -2)
        self.reset(b"a")
        c.must("MULTI"); c.must("APPEND", KEY, ""); c.must("OBJECT", "ENCODING", KEY)
        self.add("CD4.15/EXEC", replies=[c.must("EXEC")], ttl=-1)
        for n in (1, 45, 193, 513, 1024, 8193):
            for origin in ("SET", "APPEND", "APPEND existing"):
                for name, tail in (("EXPIRE", (60,)), ("PEXPIRE", (60000,)), ("EXPIREAT", (2000000000,)),
                                   ("PERSIST", ()), ("GETEX", ()), ("GETEX", ("EX", 60)),
                                   ("GETEX", ("PX", 60000)), ("GETEX", ("EXAT", 2000000000)),
                                   ("GETEX", ("PXAT", 2000000000000)), ("GETEX", ("PERSIST",)),
                                   ("SET", (b"a" * n,))):
                    self.reset()
                    c.must("SET" if origin == "APPEND existing" else origin, KEY, b"a" * n)
                    if name == "PERSIST" or tail == ("PERSIST",):
                        c.must("PEXPIREAT", KEY, 2000000000000)
                    if origin == "APPEND existing":
                        c.must("APPEND", KEY, b"")
                        assert c.must("OBJECT", "ENCODING", KEY) == b"raw", "mutable seed must be raw"
                    reply = c.must(name, KEY, *tail)
                    suffix = "same value" if name == "SET" else " ".join(map(str, tail))
                    self.add(f"after/{origin}/{n}/{name} {suffix}", replies=[reply])
        self.reset(b"5")
        self.add("after/int/INCR", replies=[c.must("INCR", KEY)], ttl=-1)

    def movers(self):
        c = self.c
        # Equal-length keys keep allocator-class decisions comparable while
        # DEBUG proves the topology separately on every randomized boot.
        for placement in ("same-shard", "same-owner", "cross-owner"):
            source = "rel11move:000000"
            destination = "rel11move:000001"
            evidence = None
            if self.target:
                home = c.must("DEBUG", "SHARDS", source)[0]
                for i in range(1, 2048):
                    destination = f"rel11move:{i:06d}"
                    route = c.must("DEBUG", "SHARDS", destination)[0]
                    if ((placement == "same-shard" and route[0] == home[0]) or
                        (placement == "same-owner" and route[0] != home[0] and route[1] == home[1]) or
                        (placement == "cross-owner" and route[1] != home[1])):
                        break
                else:
                    raise AssertionError(("mover topology never armed", placement))
                evidence = dict(source=home, destination=route)
            for n in (193, 513, 1024):
                for command in ("COPY", "RENAME"):
                    c.must("DEL", source, destination)
                    c.must("SET", source, b"a" * n)
                    reply = c.must(command, source, destination)
                    self.add(f"move/{placement}/{command}/{n}", destination, [reply], -1, evidence)
                    c.must("DEL", source, destination)

    def budgets(self, boot_budget):
        c = self.c
        for n in (192, 193, 256, 512, 513, 1024, 1025):
            self.reset()
            c.must("SET", KEY, b"a" * n)
            self.add(f"budget/boot={boot_budget}/length={n}", ttl=-1)
        # A CONFIG update is not itself a rebuild. Compare existing, same-value
        # overwrite and forced fresh construction separately at each setting.
        for old, new in ((0, 25), (25, 0), (0, 100), (100, 0), (25, 100), (100, 25)):
            for n in (193, 256, 512, 513, 1024):
                if self.target:
                    c.must("CONFIG", "SET", "embed-budget", old)
                self.reset()
                c.must("SET", KEY, b"a" * n)
                if self.target:
                    c.must("CONFIG", "SET", "embed-budget", new)
                    assert int(c.must("CONFIG", "GET", "embed-budget")[1]) == new
                base = f"budget/live={old}->{new}/length={n}"
                self.add(base + "/existing", ttl=-1)
                self.add(base + "/same SET", replies=[c.must("SET", KEY, b"a" * n)], ttl=-1)
                self.reset()
                self.add(base + "/fresh SET", replies=[c.must("SET", KEY, b"a" * n)], ttl=-1)
        if self.target:
            c.must("CONFIG", "SET", "embed-budget", boot_budget)

    def pressure(self):
        """All pressure assertions live here so evict11 can revise one group."""
        c = self.c
        c.must("FLUSHALL")
        key = "rel11:pressure:probe"
        ballast = SRC
        if self.target:
            c.must("CONFIG", "SET", "embed-budget", 25)
            sid = int(c.must("DEBUG", "SHARD", key))
            for i in range(1024):
                ballast = f"rel11:pressure:{i}"
                if int(c.must("DEBUG", "SHARD", ballast)) == sid:
                    break
            else:
                raise AssertionError("pressure ballast never shared the probe's shard")
            assert int(c.must("DEBUG", "SHARD", ballast)) == sid
        c.must("SET", ballast, b"p" * 65536)
        if self.target:
            # Enabling maxmemory creates accounted idle-clock storage. Include
            # it in the shard's charge before positioning either bound.
            c.must("CONFIG", "SET", "maxmemory", 16 * 1024 * 1024)
            c.must("SET", key, b"a" * 512)
            c.must("DEL", key)
        for step, (basis_points, short) in enumerate(((7499, 0), (7501, 0), (8749, 0), (8751, 1),
                                                      (8749, 1), (7501, 1), (7499, 0))):
            c.must("DEL", key)
            evidence = {"target_fill_basis_points": basis_points, "expected_short": short}
            if self.target:
                assert c.must("KEYS", "*") == [ballast.encode()], "pressure cohort contains exactly one key"
                previous = None
                for _ in range(100):
                    words = next(line.split() for line in c.must("DEBUG", "LBSIGNALS").decode().splitlines()
                                 if line.startswith(f"shard {sid} "))
                    charge = (int(words[7]), int(words[8]))
                    if charge[0] == 1 and charge == previous:
                        break
                    previous = charge
                    time.sleep(.001)
                else:
                    raise AssertionError("pressure shard accounting never settled")
                # LBSIGNALS publishes objects plus retained/idle metadata; the
                # configured budget also charges 12 slot bytes per live key.
                used = charge[1] + 12 * charge[0]
                share = used * 10000 // basis_points
                c.must("CONFIG", "SET", "maxmemory", share * 16)
                evidence.update(used_before=used, shard_limit=share)
            c.must("SET", key, b"a" * 512)
            if self.target:
                fields = embed_state(c)[sid]
                assert fields["memory_short"] == short, (evidence, fields)
                evidence.update(fields)
            label = f"pressure/step={step}/fill={basis_points}/short={short}"
            self.add(label, key, ttl=-1, evidence=evidence)
        c.must("CONFIG", "SET", "maxmemory", 0)
        c.must("FLUSHALL")

    def collections(self):
        c = self.c
        kept = []
        def mark(base, stage, key, replies=()):
            self.add(f"collection/{base}/{stage}", key, replies, ttl=-1)
            if stage == "removed":
                kept.append((base, key))
        for kind, limit in (("hash", 512), ("set", 128), ("intset", 512), ("zset", 128)):
            key = "rel11:collection:" + kind + ":count"
            c.must("DEL", key)
            for i in range(limit + 1):
                member = str(i) if kind == "intset" else f"m{i}"
                command = (("HSET", key, member, "v") if kind == "hash" else
                           ("ZADD", key, i, member) if kind == "zset" else ("SADD", key, member))
                reply = c.must(*command)
                if i + 1 in (limit - 1, limit, limit + 1):
                    mark(kind + "/count", str(i + 1), key, [reply])
            remove = "HDEL" if kind == "hash" else "ZREM" if kind == "zset" else "SREM"
            members = [str(i) if kind == "intset" else f"m{i}" for i in range(1, limit + 1)]
            mark(kind + "/count", "removed", key, [c.must(remove, key, *members)])
        for kind in ("hash-field", "hash-value", "set", "zset"):
            key = "rel11:collection:" + kind + ":bytes"
            c.must("DEL", key)
            members = []
            for n in (63, 64, 65):
                member = "a" * n
                if kind == "hash-field": command = ("HSET", key, member, "v")
                elif kind == "hash-value": command = ("HSET", key, str(n), member)
                elif kind == "set": command = ("SADD", key, member)
                else: command = ("ZADD", key, n, member)
                mark(kind + "/bytes", str(n), key, [c.must(*command)])
                members.append(str(n) if kind == "hash-value" else member)
            remove = "HDEL" if kind.startswith("hash") else "ZREM" if kind == "zset" else "SREM"
            mark(kind + "/bytes", "removed", key, [c.must(remove, key, *members[1:])])
        list_cases = [(setting, "a" * ((1 << (11 - setting)) // 2 - 32),
                       "b" * ((1 << (11 - setting)) + 1)) for setting in range(-1, -6, -1)]
        list_cases += [(0, "a", "b"), (3, "a", "b")]
        for setting, small, large in list_cases:
            c.must("CONFIG", "SET", "list-max-listpack-size", setting)
            key = f"rel11:collection:list:{setting}"
            c.must("DEL", key)
            initial = (small,) if setting == 0 else (small, small)
            mark(f"list/{setting}", "below", key, [c.must("RPUSH", key, *initial)])
            mark(f"list/{setting}", "above", key, [c.must("RPUSH", key, large, large)])
            mark(f"list/{setting}", "removed", key, [c.must("LTRIM", key, 0, 0)])
        c.must("CONFIG", "SET", "list-max-listpack-size", -2)
        for axis in ("entries", "bytes"):
            key = "rel11:collection:stream:" + axis
            c.must("DEL", key)
            if axis == "entries":
                for i in range(1, 102):
                    reply = c.must("XADD", key, f"{i}-0", "f", "v")
                    if i in (99, 100, 101): mark("stream/entries", str(i), key, [reply])
                mark("stream/entries", "removed", key, [c.must("XTRIM", key, "MAXLEN", 1)])
            else:
                for i, n in enumerate((4095, 4096, 4097), 1):
                    mark("stream/bytes", str(n), key, [c.must("XADD", key, f"{i}-0", "f", "v" * n)])
                mark("stream/bytes", "removed", key, [c.must("XTRIM", key, "MAXLEN", 1)])
                # Payload size alone does not prove a node-byte crossing: the
                # entry also has metadata. Disable the independent count axis
                # and witness the actual node count on fresh, identical data.
                probe = key + ":rollover"
                c.must("DEL", probe)
                c.must("CONFIG", "SET", "stream-node-max-entries", 0)
                assert c.must("CONFIG", "GET", "stream-node-max-entries")[1] == b"0"
                assert c.must("CONFIG", "GET", "stream-node-max-bytes")[1] == b"4096"
                replies = [c.must("XADD", probe, f"{i}-0", "f", "v" * 1000) for i in range(1, 4)]
                fields = c.must("XINFO", "STREAM", probe)
                nodes = fields[fields.index(b"radix-tree-keys") + 1]
                assert nodes == 1, ("stream byte window did not start below rollover", nodes)
                self.add("collection/stream/bytes/below-node-rollover", probe, replies, -1,
                         dict(nodes=nodes, count_limit=0, byte_limit=4096))
                replies = [c.must("XADD", probe, f"{i}-0", "f", "v" * 1000) for i in range(4, 6)]
                fields = c.must("XINFO", "STREAM", probe)
                nodes = fields[fields.index(b"radix-tree-keys") + 1]
                assert nodes == 2, ("stream byte window never crossed rollover", nodes)
                self.add("collection/stream/bytes/above-node-rollover", probe, replies, -1,
                         dict(nodes=nodes, count_limit=0, byte_limit=4096))
                c.must("CONFIG", "SET", "stream-node-max-entries", 100)
                c.must("DEL", probe)
        return kept


def embed_state(c):
    rows = {}
    for line in c.must("DEBUG", "EMBED-FIT", "STATE").decode().splitlines():
        words = line.split()
        rows[int(words[1])] = {k: int(v) for k, v in zip(words[2::2], words[3::2])}
    assert len(rows) == 16, rows
    return rows


class Server:
    def __init__(self, args, label, target, mode="1s", atomic=0, budget=25, aof=False):
        self.args, self.label, self.target = args, label, target
        self.directory = args.output / label
        self.directory.mkdir(parents=True, exist_ok=True)
        self.port = args.port if target else args.port + 1
        self.boots, self.proc = 0, None
        binary = args.binary if target else args.oracle
        self.argv = ["taskset", "-c", args.cores, str(binary), "--port", str(self.port),
                     "--bind", "127.0.0.1", "--dir", str(self.directory.resolve()), "--save", "",
                     "--appendonly", "yes" if aof else "no", "--enable-debug-command", "yes"]
        if aof:
            self.argv += ["--appendfsync", "always"]
        if target:
            self.argv += ["--shards", "16", "--databases", "1", "--net-io", "epoll",
                          "--atomic", str(atomic), "--read-local", "0", "--key-lb", "0",
                          "--client-lb", "0", "--flip-auto", "0", "--embed-budget", str(budget)]
            self.argv += ["--ratio", "6:2"] if mode == "2s" else ["--thread-mode", "1s"]

    def start(self):
        with socket.socket() as guard:
            guard.bind(("127.0.0.1", self.port))
        self.boots += 1
        log = self.directory / f"boot-{self.boots}.log"
        with log.open("w") as stream:
            self.proc = subprocess.Popen(self.argv, stdout=stream, stderr=subprocess.STDOUT,
                                         env=dict(os.environ, LC_ALL="C"))
        wait_ready("127.0.0.1", self.port, timeout=30, process=self.proc).close()
        self.c = Conn("127.0.0.1", self.port)
        observed = info(self.c, "server")
        assert observed["redis_version"] == "7.4.10", observed
        if self.target:
            for field in ("shards", "thread_mode", "atomic", "read_local", "net_io"):
                expected = {"shards": "16", "read_local": self.argv[self.argv.index("--read-local") + 1], "net_io": "epoll",
                            "thread_mode": "2s" if "--ratio" in self.argv else "1s",
                            "atomic": self.argv[self.argv.index("--atomic") + 1]}[field]
                assert observed[field] == expected, (field, observed[field], expected)
            expected_budget = self.argv[self.argv.index("--embed-budget") + 1]
            assert self.c.must("CONFIG", "GET", "embed-budget")[1].decode() == expected_budget
        (self.directory / "argv.json").write_text(json.dumps(self.argv) + "\n")
        return self

    def stop(self):
        if self.proc is None:
            return
        self.c.close()
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
        try:
            self.proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.proc.kill(); self.proc.wait()
            raise AssertionError(f"{self.label}: clean shutdown timed out")
        assert self.proc.returncode == 0, (self.label, self.proc.returncode)
        self.proc = None

    def __enter__(self):
        return self.start()

    def __exit__(self, *_):
        self.stop()


def run_leg(args, label, target, mode="1s", atomic=0):
    rows = {}
    with Server(args, label, target, mode, atomic) as s:
        b = Battery(s.c, target)
        b.lengths(); b.builders(); b.movers(); b.afterwards(); b.budgets(25); b.pressure()
        collection_keys = b.collections()
        # Keep independent strings across a real process restart.
        persisted = []
        for n in LENGTHS:
            for builder in ("SET", "APPEND"):
                key = f"rel11:restart:{builder}:{n}"
                s.c.must(builder, key, b"a" * n)
                b.add(f"snapshot/{builder}/{n}/before", key)
                persisted.append((f"snapshot/{builder}/{n}", key))
        for kind, key in collection_keys:
            persisted.append(("snapshot/collection/" + kind, key))
        s.c.must("SAVE")
        rows.update(b.rows)
        before = {key: state(s.c, key) for _, key in persisted}
        s.stop(); s.start()
        b = Battery(s.c, target)
        for name, key in persisted:
            b.add(name + "/restart", key)
            assert {k: v for k, v in state(s.c, key).items() if k != "encoding"} == {
                k: v for k, v in before[key].items() if k != "encoding"}, (name, "snapshot changed data")
        rows.update(b.rows)
    for budget in (0, 100):
        with Server(args, f"{label}-budget{budget}", target, mode, atomic, budget) as s:
            b = Battery(s.c, target)
            # Runtime transitions are identical questions at every boot; record once.
            for n in (192, 193, 256, 512, 513, 1024, 1025):
                b.reset(); s.c.must("SET", KEY, b"a" * n)
                b.add(f"budget/boot={budget}/length={n}", ttl=-1)
            rows.update(b.rows)
    with Server(args, label + "-aof", target, mode, atomic, aof=True) as s:
        b = Battery(s.c, target)
        kept = b.collections()
        for n in LENGTHS:
            for builder in ("SET", "APPEND"):
                key = f"rel11:aof:{builder}:{n}"
                s.c.must(builder, key, b"a" * n)
                kept.append((f"{builder}/{n}", key))
        before = {key: state(s.c, key) for _, key in kept}
        for name, key in kept: b.add("aof/" + name + "/before", key)
        rows.update({k: v for k, v in b.rows.items() if k.startswith("aof/")})
        s.stop(); s.start()
        b = Battery(s.c, target)
        for name, key in kept:
            b.add("aof/" + name + "/restart", key)
            assert {k: v for k, v in state(s.c, key).items() if k != "encoding"} == {
                k: v for k, v in before[key].items() if k != "encoding"}, (name, "AOF changed data")
        rows.update(b.rows)
    return rows


def summarize(results, output):
    oracle = results["Redis"]
    labels = list(results)
    findings = []
    counts = {name: {"agree": 0, "differ": 0} for name in labels[1:]}
    table = ["| Case | Redis 7.4.10 | Fused a0 | Fused a1 | Split a0 | Split a1 |",
             "| --- | --- | --- | --- | --- | --- |"]
    for case, reference in oracle.items():
        encs = [results[name][case]["encoding"] for name in labels]
        table.append("| " + " | ".join([case.replace("|", "\\|")] + encs) + " |")
        if len(set(encs[1:])) != 1:
            findings.append(dict(case=case, finding="TomoKV modes/atomic settings disagree", encodings=encs))
        for name in labels[1:]:
            row = results[name][case]
            counts[name]["agree" if row["encoding"] == reference["encoding"] else "differ"] += 1
            for field in ("type", "length", "value", "ttl", "replies"):
                if row[field] != reference[field]:
                    findings.append(dict(case=case, target=name, finding=field,
                                         redis=reference[field], tomokv=row[field]))
    (output / "table.md").write_text("\n".join(table) + "\n")
    summary = dict(cases=len(oracle), counts=counts, findings=findings)
    (output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))
    return summary


def negative_controls(args):
    """Doctored expectations and a real ineligible boot must fail named checks."""
    from unittest.mock import patch
    import traceback
    import compat3_blockfix
    import datafix2_encoding
    import wave7
    # Executing this file as __main__ and importing it from a gate battery must
    # share the exact same contract object in these deliberate mutations.
    import rel11_encoding as contract
    failures = []
    def rejects(label, operation, needle, function=None):
        try:
            operation()
        except AssertionError as error:
            assert needle in str(error), (label, "wrong failure", str(error))
            frame = traceback.extract_tb(error.__traceback__)[-1]
            if function:
                assert frame.name == function, (label, "wrong assertion", frame)
            failures.append(dict(control=label, failure=str(error),
                                 assertion=f"{frame.filename}:{frame.lineno}"))
            print("PASS negative", label, str(error), frame.name, flush=True)
        else:
            raise AssertionError((label, "broken expectation was accepted"))
    for target in (False, True):
        with Server(args, "negative-encoding-" + str(target), target) as s:
            wrong = dict(contract.CD415_ENCODINGS)
            original = list(wrong["missing", 0]); original[int(target)] = "RRR"
            wrong["missing", 0] = tuple(original)
            with patch.object(contract, "CD415_ENCODINGS", wrong):
                rejects("CD4.15 target" if target else "CD4.15 oracle",
                        lambda: datafix2_encoding.probe(s.c, "encoding"), "documented encoding")
    with Server(args, "negative-budget0", True, budget=0) as s:
        rejects("CD4.9 embed-budget 0", lambda: wave7.prebuilt_watch_effects(s.c, True), "1024")
    # The real product disarms prebuilding with read-local=1. Falsely claiming
    # read-local=0 must fail the 8193-byte counter, even though encoding is raw.
    server = Server(args, "negative-prebuild-disarmed", True)
    server.argv[server.argv.index("--read-local") + 1] = "1"
    with server as s:
        real_info = wave7.info
        def wrong_geometry(c, section):
            fields = real_info(c, section)
            if section == "server":
                fields["read_local"] = "0"
            return fields
        with patch.object(wave7, "info", wrong_geometry):
            rejects("CD4.9 prebuild absent", lambda: wave7.prebuilt_watch_effects(s.c, True),
                    "prebuilt owner-build counter")

    # Exercise the unchanged users of wave7 too. Corrupt only an observation
    # after receiving its real reply; require that the corruption actually fired.
    for kind in ("registry", "structure", "mkstream", "watch", "blocking", "info", "stream-byte-window"):
        with Server(args, "negative-import-" + kind, True) as s:
            altered = []
            class WrongReply(Conn):
                def read(self):
                    reply = super().read()
                    if kind == "registry" and isinstance(reply, list) and reply[0] == b"q\x00x":
                        reply[-1] = b"wrong FIFO value"
                        altered.append("pop value")
                    return reply

                def must(self, *args):
                    reply = super().must(*args)
                    if args == ("EXEC",):
                        if kind == "watch" and reply is not None:
                            altered.append("clean EXEC")
                            return None
                        if kind == "blocking" and reply is None:
                            altered.append("dirty EXEC")
                            return []
                    return reply

            class WrongObservation:
                def __getattr__(self, name):
                    return getattr(s.c, name)

                def must(self, *args):
                    reply = s.c.must(*args)
                    if (kind == "stream-byte-window" and args[:2] == ("XINFO", "STREAM")
                            and args[2].endswith(":rollover")):
                        index = reply.index(b"radix-tree-keys") + 1
                        if reply[index] > 1:
                            reply[index] = 1
                            altered.append("byte rollover never opened")
                    return reply

                def cmd(self, *args):
                    reply = s.c.cmd(*args)
                    if kind == "structure" and args[:2] == ("XINFO", "STREAM"):
                        reply[reply.index(b"radix-tree-nodes") + 1] += 1
                        altered.append("radix nodes")
                    if kind == "mkstream" and args[:2] == ("MEMORY", "USAGE"):
                        altered.append("node allocation")
                        return 1
                    return reply

            real_info = wave7.info
            def unchanged_expiry(c, section):
                fields = real_info(c, section)
                if section == "stats" and int(fields["expired_subkeys"]) != 0:
                    fields["expired_subkeys"] = "0"
                    altered.append("expired_subkeys")
                return fields

            operations = {
                "registry": (lambda: compat3_blockfix.registry(s.c), "FIFO with duplicate", None),
                "structure": (lambda: compat3_blockfix.structure(WrongObservation()), "empty root", None),
                "mkstream": (lambda: compat3_blockfix.mkstream(WrongObservation()), "rollover allocates", None),
                "watch": (lambda: wave7.watch_effects(s.c), "", "watch_effects"),
                "blocking": (lambda: wave7.blocking_effects(s.c), "", "blocking_effects"),
                "info": (lambda: wave7.selected_fields(s.c), "", "selected_fields"),
                "stream-byte-window": (lambda: Battery(WrongObservation(), True).collections(),
                                       "stream byte window never crossed rollover", "collections"),
            }
            operation, needle, function = operations[kind]
            with patch.object(compat3_blockfix, "Conn", WrongReply), \
                    patch.object(wave7, "Conn", WrongReply), \
                    patch.object(wave7, "info", unchanged_expiry if kind == "info" else real_info):
                rejects("import " + kind, operation, needle, function)
            assert altered, (kind, "reply corruption never armed")
    (args.output / "negative-controls.json").write_text(json.dumps(failures, indent=2) + "\n")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--binary", type=Path, required=True)
    p.add_argument("--oracle", type=Path, required=True)
    p.add_argument("--cores", default="80-87")
    p.add_argument("--port", type=int, default=21600)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--negative-controls", action="store_true")
    args = p.parse_args()
    assert 21600 <= args.port < 21749, "rel11 port allocation"
    assert set(os.sched_getaffinity(0)) <= set(range(80, 96)), "taskset this battery to CPUs 80-95"
    assert not args.output.exists(), "use a fresh output directory"
    args.output.mkdir(parents=True)
    if args.negative_controls:
        negative_controls(args)
        return 0
    results = {}
    for label, target, mode, atomic in (("Redis", False, "1s", 0), ("Fused a0", True, "1s", 0),
            ("Fused a1", True, "1s", 1), ("Split a0", True, "2s", 0), ("Split a1", True, "2s", 1)):
        results[label] = run_leg(args, label.replace(" ", "-"), target, mode, atomic)
        (args.output / "observations.json").write_text(json.dumps(results, indent=2) + "\n")
    summary = summarize(results, args.output)
    return int(bool(summary["findings"]))


if __name__ == "__main__":
    raise SystemExit(main())
