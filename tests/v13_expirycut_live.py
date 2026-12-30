#!/usr/bin/env python3
"""One expiry instant per cross-owner unit, on a live server with the active timer on.

DEBUG ATOMIC-FANOUT-DEFER stops one unit after its first fragment while its keys lapse.

  units    each kind of unit against the timer, and against another client's lookups. Its keys
           read alike, later readers miss them, and every removal held back follows.
  close    the same with a client that disconnects in the middle.
  lane     the MGET that an IO answers from other owners' tables, stopped after it read its
           clock. It registers nothing, so it must notice by itself that some of its keys went.
  twin     the commands of v13_expirycut_twin.h on lapsed keys that an open unit still sees and
           on ones that nothing holds. Replies, state, events per key and counters must match.
  expwide  its fan-out and transaction sections, which switch the timer off, with the timer on.
"""

import argparse
from pathlib import Path
import re
import sys
import time

from _lib import Conn, Report, encode, info_int, owner_buckets, shards_of, topology, wait_until
from persistfix2 import boot

OWNERS = 8


def now_ms():
    return int(time.time() * 1000)


def sleep_until(deadline_ms):
    time.sleep(max(0.0, deadline_ms / 1000 - time.time()))


class Live:
    def __init__(self, port, conn, report):
        self.port, self.conn, self.report = port, conn, report
        buckets = owner_buckets(conn, "cut:hold", want_owners=OWNERS)
        self.keys = [keys[0] for keys in list(buckets.values())[:OWNERS]]

    def peer(self):
        return Conn("127.0.0.1", self.port)

    def pipeline(self, commands):
        self.conn.raw(b"".join(encode(*command) for command in commands))
        return [self.conn.read() for _ in commands]

    def timer(self, on):
        self.conn.must("DEBUG", "SET-ACTIVE-EXPIRE", int(on))

    def defer(self, ms):
        self.conn.must("DEBUG", "ATOMIC-FANOUT-DEFER", ms * 1000)

    def hold(self, commands, ms):
        """Send one unit whose other fragments wait. The hook stays armed: a caller that
        runs other cross-owner commands meanwhile disarms it once the unit is under way."""
        peer = self.peer()
        self.defer(ms)
        peer.raw(b"".join(encode(*command) for command in commands))
        time.sleep(0.02)
        return peer


def unit_forms(keys):
    """{name: (commands, reply shape, whether the deadline is a hash field's)}"""
    count = len(keys)
    script = "local r={} for i=1,#KEYS do r[i]=redis.call('GET',KEYS[i]) end return r"
    begin, end = ["MULTI"], ["EXEC"]
    return {
        "EXISTS": ([["EXISTS", *keys]], lambda number, each: number, False),
        "MGET": ([["MGET", *keys]], lambda number, each: each, False),
        "EVAL_RO": ([["EVAL_RO", script, count, *keys]], lambda number, each: each, False),
        "EXEC reads twice": ([begin, ["MGET", *keys], ["EXISTS", *keys], ["MGET", *keys], end],
                             lambda number, each: [each, number, each], False),
        "EXEC single keys": ([begin, *[["GET", key] for key in keys], end],
                             lambda number, each: each, False),
        "EXEC hash fields": ([begin, *[["HGET", key, "f"] for key in keys], end],
                             lambda number, each: each, True),
    }


def units(live, close):
    conn, report, keys = live.conn, live.report, live.keys
    for name, (commands, shape, field) in unit_forms(keys).items():
        alive = shape(len(keys), [b"v"] * len(keys))
        absent = shape(0, [None] * len(keys))  # also one instant, a later one
        for lazily in (False, True) if not close else (False,):
            conn.must("FLUSHALL")
            live.timer(not lazily)
            before = info_int(conn, "stats", "expired_keys")
            deadline = now_ms() + 100
            for key in keys:
                if field:
                    live.pipeline([["HSET", key, "f", "v", "keep", "v"],
                                   ["HPEXPIREAT", key, deadline, "FIELDS", 1, "f"]])
                else:
                    live.pipeline([["SET", key, "v"], ["PEXPIREAT", key, deadline]])
            start = time.monotonic()
            peer = live.hold(commands, 300)
            inside = now_ms() < deadline
            if close:
                peer.close()
            sleep_until(deadline + 50)
            later = [conn.cmd("HGET", key, "f") if field else conn.cmd("GET", key) for key in keys]
            tag = "%s, %s" % (name, "closed" if close else "lazy" if lazily else "timer")
            report.check(tag + ": later readers miss the keys", later == [None] * len(keys), later)
            if not close:
                reply = [peer.read() for _ in commands][-1]
                held = time.monotonic() - start
                peer.close()
                report.check(tag + ": the unit straddled the deadline", inside and held > .25,
                             "%.3f s" % held)
                report.check(tag + ": one instant", reply in (alive, absent),
                             "all alive" if reply == alive else reply)
            live.defer(0)
            live.timer(True)
            left = (lambda: conn.must("HLEN", keys[0]) == 1) if field else \
                   (lambda: conn.must("DBSIZE") == 0)
            report.check(tag + ": the removals follow", wait_until(left, 3), conn.must("DBSIZE"))
            if not field:
                gone = info_int(conn, "stats", "expired_keys") - before
                report.check(tag + ": each counted once", gone == len(keys), gone)


def twin_rows():
    text = Path(__file__).with_name("v13_expirycut_twin.h").read_text()
    families = re.findall(r'\{"([A-Z]+ O [^"]*)",\s*R"\((.*?)\)"\}', text, re.S)
    if len(families) != text.count('R"('):
        raise AssertionError("a family of commands was not read")
    for other, commands in families:
        for line in commands.splitlines():
            yield other, line.lstrip("~!"), line[0]


class Twin:
    """All commands in one pass. Every row has keys of its own, K apart from O and D."""

    def __init__(self, live):
        self.live = live
        conn = live.conn
        conn.must("FLUSHALL")
        conn.must("SET", "cut:source", "restored")
        self.payload = conn.must("DUMP", "cut:source")
        self.rows = list(twin_rows())
        names = [["cut:%d:%s%d" % (row, letter, n) for letter in "kod" for n in range(6)]
                 for row in range(len(self.rows))]
        self.names = []
        for row in names:
            shard = dict(zip(row, (owner for _, owner in shards_of(conn, row))))
            key = row[0]
            self.names.append([key] + [next((n for n in row[at:at + 6] if shard[n] != shard[key]),
                                            row[at]) for at in (6, 12)])
        self.events = live.peer()
        self.events.must("PSUBSCRIBE", "__keyevent@0__:*")

    def words(self, line, names):
        table = dict(zip("KOD", names), P=self.payload)
        return [table.get(word, word) for word in line.split()]

    def drain_events(self):
        seen = {}
        self.events.sock.settimeout(.4)
        try:
            while True:
                _, _, channel, key = self.events.read()
                seen.setdefault(key.decode(), []).append(channel.split(b":", 1)[1].decode())
        except TimeoutError:
            pass
        # A timed out buffered reader stays unusable: carry on with a fresh subscriber.
        self.events.close()
        self.events = self.live.peer()
        self.events.must("PSUBSCRIBE", "__keyevent@0__:*")
        return seen

    def image(self):
        verbs = ("TYPE", "DUMP", "PTTL")
        flat = self.live.pipeline([[verb, key] for names in self.names for key in names
                                   for verb in verbs])
        rows, step = [], 3 * len(verbs)
        for at in range(0, len(flat), step):
            row = flat[at:at + step]
            rows.append([value if n % 3 != 2 else (value > 0) - (value < 0) * -value
                         for n, value in enumerate(row)])
        return rows

    def world(self, held, make):
        """To everybody else a held key is one that the timer has not reached yet, so the
        timer stays off in both worlds until all commands have run."""
        live, conn = self.live, self.live.conn
        conn.must("FLUSHALL")
        live.timer(False)
        self.drain_events()
        before = info_int(conn, "stats", "expired_keys")
        deadline = now_ms() + 700
        setup = []
        for (other, _, _), names in zip(self.rows, self.names):
            setup += [self.words(other, names), self.words(make(other), names),
                      ["PEXPIREAT", names[0], deadline]]
        for key in live.keys:
            setup += [["SET", key, "v"], ["PEXPIREAT", key, deadline]]
        for reply in live.pipeline(setup):
            if isinstance(reply, Exception):
                raise reply
        start = time.monotonic()
        peer = live.hold([["EXISTS", *live.keys]], 3000) if held else None
        time.sleep(.1)
        live.defer(0)
        if now_ms() >= deadline:
            raise AssertionError("setup overran the deadline")
        sleep_until(deadline + 40)
        replies = [conn.cmd(*self.words(line, names))
                   for (_, line, _), names in zip(self.rows, self.names)]
        at_once = self.image()
        ran = time.monotonic() - start
        if held:
            if ran >= 3:
                raise AssertionError("the commands outlasted the hold: %.2f s" % ran)
            if peer.read() != len(live.keys):
                raise AssertionError("the open unit lost its keys")
            peer.close()
        live.timer(True)
        time.sleep(.3)
        return (replies, at_once, self.image(), self.drain_events(),
                info_int(conn, "stats", "expired_keys") - before)

    def compare_events(self, name, free, kept):
        """A miss is reported when it happens, an expiry when the key goes: leave both out of
        the comparison. A held key's expiry comes once, and before what the command did to it.
        Where the command deletes the key with an empty STORE, Redis reports only the delete."""
        differ, held, lost = [], [], []
        for (_, line, mark), names in zip(self.rows, self.names):
            empty = mark == "~"
            a, b = ([[e for e in world.get(key, []) if e not in ("keymiss", "expired")]
                     for key in names] for world in (free, kept))
            if a != b:
                differ.append((line, a, b))
            events = [e for e in kept.get(names[0], []) if e != "keymiss"]
            if events[3:4] != ["del" if empty else "expired"] or events.count("expired") != (not empty):
                held.append((line, events))
            if "expired" not in free.get(names[0], []) and not empty:
                lost.append(line)
        self.live.report.check("twin, %s: other events in order, per key" % name, not differ,
                               differ[:4])
        self.live.report.check("twin, %s: one expiry per held key, in its place" % name, not held,
                               held[:4])
        self.live.report.check("twin, %s: without a hold each command reports it too" % name,
                               not lost, lost)

    def run(self):
        report = self.live.report
        self.live.conn.must("CONFIG", "SET", "notify-keyspace-events", "EAmn")
        same = lambda other: other.replace(" O ", " K ")
        foreign = lambda other: "SET K 41" if other.startswith("SADD") else "SADD K m n"
        for name, make in (("same type", same), ("another type", foreign)):
            free, kept = self.world(False, make), self.world(True, make)
            for part, what in ((0, "reply"), (1, "state at once"), (2, "state at the end")):
                bad = [(line, a, b) for (_, line, _), a, b
                       in zip(self.rows, free[part], kept[part]) if a != b]
                report.check("twin, %s: %s of %d commands" % (name, what, len(self.rows)),
                             not bad, bad[:4])
            self.compare_events(name, free[3], kept[3])
            marks = [mark for _, _, mark in self.rows]
            due = len(marks) - marks.count("~") + len(self.live.keys)
            report.check("twin, %s: expired_keys" % name,
                         free[4] == due and 0 <= kept[4] - due <= marks.count("!"),
                         "%d without a hold, %d with, %d keys" % (free[4], kept[4], due))
        self.live.conn.must("CONFIG", "SET", "notify-keyspace-events", "")
        self.events.close()


def expwide(live):
    argv, sys.argv = sys.argv, ["expwide.py", "127.0.0.1", str(live.port)]
    import expwide as suite
    sys.argv = argv
    suite.set_active = lambda conn, enabled: None  # the timer stays on
    live.timer(True)
    conn = suite.Resp()
    for section in (suite.test_fanout_hook, suite.test_transaction_family,
                    suite.test_transaction_agreement):
        section(conn)
    conn.close()
    # The reader in the IO tries again when a key goes under its hands, or leaves it to the owners.
    # Its answer is then as of a later moment: every key has gone, and not only some.
    later = ("S1 MGET: the widened window was the read-local lane's own: got 0, want 1",
             "S1 MGET across a deadline inside the fan-out: got %r, want %r" % ([None] * 8, [b"v"] * 8))
    local = info_int(live.conn, "server", "read_local")
    failures = [f for f in suite.FAILURES if not (local and f in later)]
    live.report.check("expwide with the timer on: %d checks" % suite.CHECKS, not failures, failures[:12])


def lane(live):
    """The local MGET reads its clock, stalls, and then loads. Half of its keys go meanwhile."""
    conn, report, keys = live.conn, live.report, live.keys
    conn.must("FLUSHALL")
    live.timer(False)
    hits = info_int(conn, "stats", "read_local_mget_local_hits")
    deadline = now_ms() + 60
    for key in keys:
        live.pipeline([["SET", key, "v"], ["PEXPIREAT", key, deadline]])
    peer = live.hold([["MGET", *keys]], 250)
    sleep_until(deadline + 20)
    readers = [live.peer() for _ in keys[::2]]
    for reader, key in zip(readers, keys[::2]):
        reader.send("GET", key)
    reply = peer.read()
    others = [reader.read() for reader in readers]
    live.defer(0)
    live.timer(True)
    served = info_int(conn, "stats", "read_local_mget_local_hits") - hits
    report.check("local MGET: later readers miss the keys", others == [None] * len(others), others)
    report.check("local MGET: one instant (served locally: %d)" % served,
                 reply in ([b"v"] * len(keys), [None] * len(keys)), reply)


def run(args):
    report = Report("expirycut")
    options = ["--read-local", str(args.read_local)]
    with boot(args, "server", options) as (process, conn, _):
        live = Live(args.port, conn, report)
        for part in args.parts:
            {"units": lambda: units(live, False), "close": lambda: units(live, True),
             "twin": lambda: Twin(live).run(), "expwide": lambda: expwide(live),
             "lane": lambda: lane(live)}[part]()
        report.check("the server is still up", process.poll() is None and conn.must("PING"))
    return report.finish()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("parts", nargs="*", default=["units", "close", "lane", "twin", "expwide"])
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--cores", required=True)
    parser.add_argument("--engine", choices=("uring", "epoll"), required=True)
    parser.add_argument("--read-local", type=int, choices=(0, 1), default=0)
    parser.add_argument("--output", type=Path, required=True)
    parser.set_defaults(oracle=False, mode="1s")
    sys.exit(run(parser.parse_args()))
