#!/usr/bin/env python3
"""rlorder probe: same-key order, RYOW, atomic MGET and relaxed cross-key witnesses.

Contract: reads are monotonic per key; one MGET cannot tear. With --allow-cross-key,
separate reads of different keys may execute out of order. Witness: every group's keys share ONE shard (DEBUG SHARDS proves it), so one
owner queue orders the writes. Each group has exactly one writer connection; it writes values stamped
(writer, unit) with unit strictly increasing per group, either as one MSET of all keys (wmode mset) or
as SET first; SET last (wmode setpair, program order on one connection, one owner queue). A reader that
reads the LAST-written key x and then the FIRST-written key y reports unit(y) < unit(x)
as cross-key skew; --require-cross-key makes that a positive relaxation witness.

Reader modes (one pipeline of --pipeline picks):
  mget            MGET of the whole group: every element carries one stamp (F1: a half-applied MSET)
  getpair[-rev]   GET first; GET last  (rev: GET last; GET first)
  fenced-rev      STRLEN x; GET x; GET y      an owner-routed read of x before the pair
  orfirst-rev     GETRANGE x 0 -1; GET y      the owner-routed read itself carries x's value
  orsecond-rev    GET x; GETRANGE y 0 -1      an older local read, a younger owner-routed read
  persist-rev     PERSIST x; GET x; GET y     the reader's own write of x (x has no TTL)
  setc-rev        SET c 1; GET x; GET y       control: a write of another key c of x's shard
  mgetpair-rev    MGET x; MGET y
--cell NAME selects a named configuration (CELLS below); explicit flags after it override.
Exit status: 0 clean and non-vacuous; 1 order violations or torn values; 2 vacuous run or setup error.
One JSON line on stdout (and --json PATH): totals, read-local counter deltas, up to 8 samples.
"""
import argparse, json, multiprocessing as mp, os, random, socket, sys, time


# Named gate cells: probe flags. The gate runs them on a fresh boot of the mode under test.
CELLS = {
    "mset-pair-4k":      ["--mode", "getpair", "--wmode", "mset", "--value-size", "4096"],
    "mset-pairrev-4k":   ["--mode", "getpair-rev", "--wmode", "mset", "--value-size", "4096"],
    "mset-pair-100b":    ["--mode", "getpair", "--wmode", "mset", "--value-size", "100"],
    "mset-pairrev-100b": ["--mode", "getpair-rev", "--wmode", "mset", "--value-size", "100"],
    "same-owner-read":   ["--mode", "same-owner-read", "--wmode", "setpair", "--value-size", "100"],
    "same-owner-second": ["--mode", "same-owner-second", "--wmode", "setpair", "--value-size", "100"],
    "same-mget":         ["--mode", "same-mget", "--wmode", "setpair", "--value-size", "100"],
    "same-hash":         ["--mode", "same-hash", "--wmode", "hashpair", "--value-size", "100"],
    "mgetpair-100b":     ["--mode", "mgetpair-rev", "--wmode", "mset", "--value-size", "100"],
    "mgetpair-4k":       ["--mode", "mgetpair-rev", "--wmode", "mset", "--value-size", "4096"],
    "owner-read":        ["--mode", "fenced-rev", "--wmode", "setpair", "--value-size", "100"],
    "owner-read-value":  ["--mode", "orfirst-rev", "--wmode", "setpair", "--value-size", "100"],
    "owner-read-second": ["--mode", "orsecond-rev", "--wmode", "setpair", "--value-size", "100"],
    "own-write":         ["--mode", "persist-rev", "--wmode", "setpair", "--value-size", "100"],
    "control-other-key": ["--mode", "setc-rev", "--wmode", "setpair", "--value-size", "100"],
    "f1-mget-8193":      ["--mode", "mget", "--wmode", "mset", "--value-size", "8193"],
    "f1-mget-16k":       ["--mode", "mget", "--wmode", "mset", "--value-size", "16384"],
    # 160-key MGET replies are 1.44 MB each: this cell checks ~1,300-1,450 reads/s on a quiet box
    # and as little as 300/s in a loaded gate slot (measured), so no fixed window reaches the
    # 10,000 floor everywhere. Like every cell it runs until the window has passed AND the floor
    # is reached, up to --max-seconds (see main); it needs no window of its own.
    "f1-mget-k160":      ["--mode", "mget", "--wmode", "mset", "--value-size", "9000", "--keys", "160",
                          "--groups", "8", "--wconns", "8", "--rconns", "16"],
}


def enc(*args):
    out = [b"*%d\r\n" % len(args)]
    for a in args:
        if isinstance(a, str):
            a = a.encode()
        elif isinstance(a, int):
            a = b"%d" % a
        out.append(b"$%d\r\n" % len(a))
        out.append(a)
        out.append(b"\r\n")
    return b"".join(out)


class Conn:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=60)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = bytearray()
        self.pos = 0

    def _fill(self):
        if self.pos > (1 << 20):
            del self.buf[:self.pos]
            self.pos = 0
        c = self.sock.recv(1 << 21)
        if not c:
            raise EOFError("closed")
        self.buf += c

    def _line(self):
        while True:
            i = self.buf.find(b"\r\n", self.pos)
            if i >= 0:
                l = bytes(self.buf[self.pos:i])
                self.pos = i + 2
                return l
            self._fill()

    def _exact(self, n):
        while len(self.buf) - self.pos < n:
            self._fill()
        d = bytes(self.buf[self.pos:self.pos + n])
        self.pos += n
        return d

    def reply(self):
        l = self._line()
        k = l[:1]
        if k == b"$":
            n = int(l[1:])
            return None if n < 0 else self._exact(n + 2)[:-2]
        if k == b"*":
            n = int(l[1:])
            return None if n < 0 else [self.reply() for _ in range(n)]
        if k in b"+:":
            return l[1:]
        if k == b"-":
            return Exception(l.decode())
        raise IOError("bad %r" % l[:20])

    def call(self, *a):
        self.sock.sendall(enc(*a))
        return self.reply()


STAMP_LEN = 24  # b"w%05du%012d|" + pad


def make_value(wid, unit, size):
    st = b"w%05du%012d|" % (wid, unit)
    st = st.ljust(STAMP_LEN, b"#")
    if size < 2 * STAMP_LEN:
        size = 2 * STAMP_LEN
    return st + (b"x" * (size - 2 * STAMP_LEN)) + st


def decode(v):
    """returns (wid, unit, intact)"""
    if v is None:
        return None
    if isinstance(v, Exception):
        return ("ERR", str(v), False)
    head, tail = v[:STAMP_LEN], v[-STAMP_LEN:]
    try:
        wid = int(head[1:6]); unit = int(head[7:19])
    except ValueError:
        return ("?", head[:20], False)
    return (wid, unit, head == tail)



# Reader pipelines per pick: (command, role). r1 is the first value-carrying read in program
# order, r2 the second. x is the key the writer writes LAST, y the one it writes FIRST (forward
# getpair swaps them).
READ_MODES = {
    # The trailing disjoint read proves lane engagement while the pair proves same-key order.
    "same-owner-read": lambda x, y, c: [(("GETRANGE", x, "0", "-1"), "r1"), (("GET", x), "r2"), (("GET", y), None)],
    "same-owner-second": lambda x, y, c: [(("GET", x), "r1"), (("GETRANGE", x, "0", "-1"), "r2"), (("GET", y), None)],
    "same-mget": lambda x, y, c: [(("GETRANGE", x, "0", "-1"), "r1"), (("MGET", x, y), "m2"), (("GET", y), None)],
    "same-hash": lambda x, y, c: [(("HRANDFIELD", x, "1", "WITHVALUES"), "h1"), (("HGETALL", x), "h2"), (("HGETALL", y), None)],
    "getpair":      lambda x, y, c: [(("GET", x), "r1"), (("GET", y), "r2")],
    "getpair-rev":  lambda x, y, c: [(("GET", x), "r1"), (("GET", y), "r2")],
    # owner-routed read on x, then GET x (follows it to the owner by key overlap), then GET y
    "fenced-rev":   lambda x, y, c: [(("STRLEN", x), None), (("GET", x), "r1"), (("GET", y), "r2")],
    # the owner-routed read itself carries x's value, then a local GET y
    "orfirst-rev":  lambda x, y, c: [(("GETRANGE", x, "0", "-1"), "r1"), (("GET", y), "r2")],
    # a local GET x, then an owner-routed read of y (older local read, younger owner read)
    "orsecond-rev": lambda x, y, c: [(("GET", x), "r1"), (("GETRANGE", y, "0", "-1"), "r2")],
    # a write of the reader itself on x that changes nothing (x never has a TTL): RYOW demotes GET x
    "persist-rev":  lambda x, y, c: [(("PERSIST", x), None), (("GET", x), "r1"), (("GET", y), "r2")],
    # control: a write of the reader on ANOTHER key c of x's shard does not demote GET x
    "setc-rev":     lambda x, y, c: [(("SET", c, "1"), None), (("GET", x), "r1"), (("GET", y), "r2")],
    # MGET pair split across two commands: local MGET x, then MGET y
    "mgetpair-rev": lambda x, y, c: [(("MGET", x), "m1"), (("MGET", y), "m2")],
}

def writer(idx, port, groups_of, groups, size, pipeline, stop, q, wmode="mset"):
    c = Conn(port)
    mine = groups_of
    units = {g: 0 for g in mine}
    sent = 0
    j = 0
    while not stop.is_set():
        out = []
        for _ in range(pipeline):
            g = mine[j % len(mine)]; j += 1
            units[g] += 1
            if wmode == "mset":
                args = ["MSET"]
                for k in groups[g]:
                    args += [k, make_value(idx, units[g], size)]
                out.append(enc(*args))
            elif wmode == "hashpair":
                v = make_value(idx, units[g], size)
                args = [item for fi in range(10) for item in ("f%d" % fi, v)]
                out.append(enc("HSET", groups[g][0], *args))
                out.append(enc("HSET", groups[g][-1], *args))
            else:  # setpair: SET first ; SET last (same connection, program order)
                v = make_value(idx, units[g], size)
                out.append(enc("SET", groups[g][0], v)); out.append(enc("SET", groups[g][-1], v))
        c.sock.sendall(b"".join(out))
        for _ in range(pipeline * (1 if wmode == "mset" else 2)):
            r = c.reply()
            if isinstance(r, Exception):
                q.put(("err", str(r)))
                return
        sent += pipeline
    q.put(("w", sent))


def reader(idx, port, groups, spares, mode, pipeline, stop, progress, q, seed):
    rnd = random.Random(seed)
    c = Conn(port)
    checked = mixed = torn = nils = 0
    samples = []
    G = len(groups)
    while not stop.is_set():
        batch_start = checked
        picks = [rnd.randrange(G) for _ in range(pipeline)]
        if mode == "mget":
            c.sock.sendall(b"".join(enc("MGET", *groups[g]) for g in picks))
            for g in picks:
                r = c.reply()
                d = [decode(v) for v in r]
                if any(x is None for x in d):
                    nils += 1; continue
                checked += 1
                if any(not x[2] for x in d):
                    torn += 1
                    if len(samples) < 8:
                        samples.append({"kind": "torn-value", "group": g, "stamps": [list(x[:2]) for x in d]})
                    continue
                st = {(x[0], x[1]) for x in d}
                if len(st) > 1:
                    mixed += 1
                    if len(samples) < 8:
                        samples.append({"kind": "mixed", "group": g,
                                        "per_key": ["%s=w%d/u%d" % (groups[g][i], d[i][0], d[i][1]) for i in range(len(d))]})
        else:
            # getpair: GET first ; GET last.  Every other mode reads x = LAST key (written last by
            # the writer) before y = FIRST key; the reply roles say which replies carry x and y.
            rev = mode != "getpair"
            buf = []
            plan = []
            for g in picks:
                x, y = (groups[g][-1], groups[g][0]) if rev else (groups[g][0], groups[g][-1])
                cmds = READ_MODES[mode](x, y, spares[g])
                for cmd, role in cmds:
                    buf.append(enc(*cmd))
                plan.append((g, [role for _, role in cmds]))
            c.sock.sendall(b"".join(buf))
            for g, roles in plan:
                got = {}
                for role in roles:
                    r = c.reply()
                    if isinstance(r, Exception):
                        q.put(("err", str(r))); return
                    if role and role[0] == "h":
                        d = [decode(v) for v in r[1::2]] if isinstance(r, list) else []
                        got["r" + role[1]] = d[0] if d and all(x and x[2] and x[:2] == d[0][:2] for x in d) else ("ERR", str(r), False)
                    elif role and role[0] == "m":
                        got["r" + role[1]] = decode(r[0]) if isinstance(r, list) else ("ERR", str(r), False)
                    elif role:
                        got[role] = decode(r)
                a = got.get("r1"); b = got.get("r2")
                if rev and a is not None and b is not None:
                    a, b = b, a  # a = first key (written first), b = last key; read order last->first
                if a is None or b is None:
                    nils += 1; continue
                checked += 1
                if not a[2] or not b[2]:
                    torn += 1; continue
                # forward: read first then last; need u(last) >= u(first)
                # reverse: read last then first; need u(first) >= u(last)
                if a[0] == b[0] and ((not rev and b[1] < a[1]) or (rev and a[1] < b[1])):
                    mixed += 1
                    if len(samples) < 8:
                        samples.append({"kind": "pair-regress" + ("-rev" if rev else ""), "group": g,
                                        "first": "%s=w%d/u%d" % (groups[g][0], a[0], a[1]),
                                        "last": "%s=w%d/u%d" % (groups[g][-1], b[0], b[1])})
        with progress.get_lock():
            progress.value += checked - batch_start
    q.put(("r", checked, mixed, torn, nils, samples))


def info(c):
    r = c.call("INFO", "all")
    out = {}
    for line in r.decode(errors="replace").splitlines():
        if ":" in line and not line.startswith("#"):
            k, v = line.split(":", 1)
            out[k] = v.strip()
    return out


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--mode", default="mget", choices=["mget"] + sorted(READ_MODES))
    p.add_argument("--keys", type=int, default=8)
    p.add_argument("--wmode", default="mset", choices=["mset", "setpair", "hashpair"])
    p.add_argument("--groups", type=int, default=32)
    p.add_argument("--geometry", default="inside", choices=["inside", "cross"])
    p.add_argument("--value-size", type=int, default=16384)
    p.add_argument("--wconns", type=int, default=32)
    p.add_argument("--rconns", type=int, default=32)
    p.add_argument("--pipeline", type=int, default=16)
    p.add_argument("--seconds", type=float, default=10)
    p.add_argument("--min-seconds", type=float, default=0,
                   help="the window is max(--seconds, --min-seconds)")
    p.add_argument("--max-seconds", type=float, default=120,
                   help="hard cap: the run ends when the window has passed and the readers have "
                        "checked --min-checked reads, or at this cap, whichever comes first; a run "
                        "ended by the cap below the floor is judged VACUOUS as before")
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--tag", default="")
    p.add_argument("--cell", default="", choices=[""] + sorted(CELLS))
    p.add_argument("--json", default="")
    p.add_argument("--require-read-local", type=int, choices=[0, 1], default=None)
    p.add_argument("--min-checked", type=int, default=10000)
    p.add_argument("--allow-cross-key", action="store_true",
                   help="report permitted cross-key regressions; same-key and per-command tears still fail")
    p.add_argument("--require-cross-key", type=int, default=0,
                   help="fail as vacuous unless at least N cross-key regressions occurred")
    argv = sys.argv[1:]
    if "--cell" in argv:
        i = argv.index("--cell")
        if i + 1 < len(argv) and argv[i + 1] in CELLS:
            argv = CELLS[argv[i + 1]] + argv  # explicit flags that follow override the cell's
    a = p.parse_args(argv)
    if a.require_cross_key < 0 or (a.require_cross_key and not a.allow_cross_key):
        p.error("--require-cross-key needs --allow-cross-key and a nonnegative count")
    a.seconds = max(a.seconds, a.min_seconds)
    adm = Conn(a.port)
    # geometry
    cand = ["rlm%d:%d" % (a.seed, i) for i in range(max(4096, a.groups * a.keys * 40))]
    rows = []
    for i in range(0, len(cand), 256):
        r = adm.call("DEBUG", "SHARDS", *cand[i:i + 256])
        rows += [(int(x[0]), int(x[1])) for x in r]
    byshard = {}
    for k, (s, o) in zip(cand, rows):
        byshard.setdefault(s, []).append(k)
    shards = sorted(byshard)
    groups = []
    if a.geometry == "inside":
        si = 0
        pools = {s: list(v) for s, v in byshard.items()}
        while len(groups) < a.groups:
            s = shards[si % len(shards)]; si += 1
            if len(pools[s]) >= a.keys:
                groups.append([pools[s].pop() for _ in range(a.keys)])
            if si > 100000:
                sys.exit("cannot form groups")
    else:
        pools = {s: list(v) for s, v in byshard.items()}
        si = 0
        while len(groups) < a.groups:
            g = []
            for j in range(a.keys):
                s = shards[(si + j) % len(shards)]
                g.append(pools[s].pop())
            si += 1
            groups.append(g)
    # one spare key per group on the shard of its LAST key (setc-rev control)
    keyshard = dict(zip(cand, [s for s, o in rows]))
    used = {k for g in groups for k in g}
    spare_pool = {}
    for k in cand:
        if k not in used:
            spare_pool.setdefault(keyshard[k], []).append(k)
    spares = [spare_pool[keyshard[g[-1]]].pop() for g in groups]
    # verify
    allk = [k for g in groups for k in g]
    rr = []
    for i in range(0, len(allk), 256):
        rr += [tuple(int(y) for y in x) for x in adm.call("DEBUG", "SHARDS", *allk[i:i + 256])]
    pos = 0
    nshard_per_group = []
    for g in groups:
        nshard_per_group.append(len({rr[pos + j][0] for j in range(len(g))})); pos += len(g)
    if a.geometry == "inside":
        assert all(n == 1 for n in nshard_per_group), nshard_per_group
    # Fresh state between cells, including switching string and hash data on the same names.
    for i in range(0, len(allk), 256):
        adm.call("DEL", *allk[i:i + 256])
    # Values from zc-min on are lent by the owner and never copied by a reader (READLOCAL.5). A cell
    # that asks for local reads of such values is about the copy, so nothing is lent while it runs.
    lent_from = None
    if a.require_read_local == 1:
        lent_from = int(adm.call("CONFIG", "GET", "zc-min")[1])
        if 0 < lent_from <= a.value_size: adm.call("CONFIG", "SET", "zc-min", "0")
        else: lent_from = None
    # seed
    for g in groups:
        args = ["MSET"]
        for k in g:
            args += [k, make_value(99999, 0, a.value_size)]
        if a.wmode == "hashpair":
            for k in g:
                fields = [item for fi in range(10) for item in ("f%d" % fi, make_value(99999, 0, a.value_size))]
                assert adm.call("HSET", k, *fields) == b"10"
                for _ in range(3): adm.call("HGETALL", k)
        else:
            assert adm.call(*args) == b"OK"
    # assign groups to writers: each group exactly one writer
    nw = min(a.wconns, len(groups))
    assign = [[] for _ in range(nw)]
    for gi in range(len(groups)):
        assign[gi % nw].append(gi)
    before = info(adm)
    q = mp.Queue()
    # The run ends when the window has passed AND the readers together have checked --min-checked
    # reads (a slow slot reads longer instead of turning the cell vacuous), or at --max-seconds.
    # Writers write until the same stop event, i.e. for as long as readers read.
    stop = mp.Event()
    progress = mp.Value("q", 0)
    procs = []
    for i in range(nw):
        procs.append(mp.Process(target=writer, args=(i, a.port, assign[i], groups, a.value_size, a.pipeline, stop, q, a.wmode)))
    for i in range(a.rconns):
        procs.append(mp.Process(target=reader, args=(i, a.port, groups, spares, a.mode, a.pipeline, stop, progress, q, a.seed * 1000 + i)))
    for pr in procs:
        pr.start()
    began = time.time()
    window = a.seconds + 0.5
    cap = max(a.max_seconds, window)
    while True:
        elapsed = time.time() - began
        if elapsed >= cap:
            ended_by = "cap"
            break
        if elapsed >= window and progress.value >= a.min_checked:
            ended_by = "window" if elapsed < window + 0.1 else "floor"
            break
        if not any(pr.is_alive() for pr in procs):
            ended_by = "clients exited"
            break
        time.sleep(0.05)
    stop.set()
    window_used = time.time() - began
    print("rlorder probe %s: window %.1f s (base %.1f s, cap %.0f s, ended by %s), %d checked when stopped"
          % (a.cell or a.mode, window_used, window, cap, ended_by, progress.value), file=sys.stderr)
    res = {"mset": 0, "checked": 0, "mixed": 0, "torn_value": 0, "nil": 0, "samples": [], "errors": [],
           "window_s": round(window_used, 2), "window_base_s": window, "window_cap_s": cap,
           "window_ended_by": ended_by}
    for _ in procs:
        m = q.get(timeout=120)
        if m[0] == "w":
            res["mset"] += m[1]
        elif m[0] == "r":
            res["checked"] += m[1]; res["mixed"] += m[2]; res["torn_value"] += m[3]; res["nil"] += m[4]
            for s in m[5]:
                if len(res["samples"]) < 8:
                    res["samples"].append(s)
        else:
            res["errors"].append(m[1])
    for pr in procs:
        pr.join()
    after = info(adm)
    if lent_from is not None: adm.call("CONFIG", "SET", "zc-min", str(lent_from))
    for k in ("read_local_hits", "read_local_hash_hits", "read_local_mget_local_hits", "read_local_mget_fallbacks", "read_local_fallbacks",
              "read_local_mget_fallback_seq_churn", "read_local_mget_fallback_generation"):
        try:
            res[k] = int(after.get(k, 0)) - int(before.get(k, 0))
        except ValueError:
            res[k] = after.get(k)
    res["same_key"] = a.mode.startswith("same-")
    res["cross_key_regressions"] = res["mixed"] if a.mode != "mget" and not res["same_key"] else 0
    res["cross_key_rate"] = res["cross_key_regressions"] / max(1, res["checked"])
    res["cfg"] = {k: getattr(a, k) for k in ("mode", "wmode", "keys", "groups", "geometry", "value_size", "wconns", "rconns", "pipeline", "seconds", "max_seconds", "tag")}
    res["cfg"]["cell"] = a.cell
    res["version"] = after.get("tomokv_version", after.get("redis_version"))
    res["read_local"] = after.get("read_local", "")
    res["strict_owner_mget"] = (after.get("strict_order") == "1" and
                                 a.mode in ("mget", "mgetpair-rev"))
    line = json.dumps(res)
    print(line)
    if a.json:
        with open(a.json, "w") as fh:
            fh.write(line + "\n")
    if res["errors"]:
        print("rlorder probe: client errors: %s" % res["errors"][:2], file=sys.stderr)
        sys.exit(2)
    if res["torn_value"] or (res["mixed"] and
            (not a.allow_cross_key or a.mode == "mget" or res["same_key"])):
        print("rlorder probe %s: VIOLATION %d order regressions, %d torn values in %d checked; samples %s"
              % (a.cell or a.mode, res["mixed"], res["torn_value"], res["checked"], res["samples"][:2]),
              file=sys.stderr)
        sys.exit(1)
    if res["cross_key_regressions"] < a.require_cross_key:
        print("rlorder probe: VACUOUS: cross-key regressions %d < %d" %
              (res["cross_key_regressions"], a.require_cross_key), file=sys.stderr)
        sys.exit(2)
    if any(name in after for name in ("read_local_fallback_order_fence", "read_local_order_fence_opens")):
        print("rlorder probe: retired order fence counters present", file=sys.stderr)
        sys.exit(1)
    if res["checked"] < a.min_checked:
        print("rlorder probe: VACUOUS: %d checked < %d in a %.1f s window (ended by %s)"
              % (res["checked"], a.min_checked, res["window_s"], res["window_ended_by"]), file=sys.stderr)
        sys.exit(2)
    if a.require_read_local is not None and str(res.get("read_local")) != str(a.require_read_local):
        print("rlorder probe: server reports read_local=%r, required %d"
              % (res.get("read_local"), a.require_read_local), file=sys.stderr)
        sys.exit(2)
    # A relaxed cross-key witness must actually use the local lane.
    if res["strict_owner_mget"]:
        # Strict one-instant MGET uses owner certification, including these
        # same-owner controls. The checked-value floor above is still required;
        # accidentally entering the old local MGET lane is now a failure.
        if res.get("read_local_hits") or res.get("read_local_mget_local_hits"):
            print("rlorder probe: strict MGET bypassed owner certification", file=sys.stderr)
            sys.exit(1)
    elif a.require_read_local == 1 and not res.get("read_local_hits"):
        print("rlorder probe: VACUOUS: no read was served locally", file=sys.stderr)
        sys.exit(2)
    if a.require_read_local == 0 and res.get("read_local_hits"):
        print("rlorder probe: read-local 0 served %s local reads" % res["read_local_hits"], file=sys.stderr)
        sys.exit(2)
    print("rlorder probe %s: clean, %d checked, %d writes, %s local hits"
          % (a.cell or a.mode, res["checked"], res["mset"], res.get("read_local_hits")), file=sys.stderr)


# Hash shapes share the standalone paper oracle; the existing string modes are unchanged.
if __name__ == "__main__":
    if "--hash" in sys.argv:
        from hash_order import main as hash_main
        raise SystemExit(hash_main([a for a in sys.argv[1:] if a != "--hash"]))
    main()
