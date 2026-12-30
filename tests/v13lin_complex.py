"""Extend the integer test with checked pivots and two populated shards.

Run with the same three images in order. MODE is direct, exec, script, log, wait or
save. ARGS passes configuration through to each server. Each sample in save
mode must overlap BGSAVE. Log mode seeds all data before enabling AOF. A missed window invalidates that attempt.
"""
import contextlib
import os
import shlex
import socket
import statistics
import subprocess
import sys
import tempfile
import time

PORT = int(os.getenv("PORT", "26992"))
N = int(os.getenv("N", "21"))
MODE = os.getenv("MODE", "direct")
SIZES = (1000, 100000)
CASES = {
    "h": ["HSET K f1 # f2 #", "HMSET K f1 # f1 #", "HINCRBY K count 1",
          "HEXPIRE K 600 FIELDS 1 f2", "HPERSIST K FIELDS 1 f2"],
    "s": ["SADD K a# b#", "SMOVE K D m#", "SMOVE D K m#"],
    "z": ["ZADD K # m1 # m2", "ZADD K CH # m1 # m1", "GEOADD K 13.3 38.1 a 15 37.5 b"],
    "l": ["LSET K 5 pivot", "LSET K -5 v#", "LPOS K pivot", "LINSERT K BEFORE pivot z",
          "LTRIM K 1 -2", "LMOVE K K LEFT RIGHT", "LMOVE K D LEFT RIGHT", "RPOPLPUSH D K"],
    "v": ["SETBIT K 77 BIT", "SETBIT K 77 1", "BITFIELD K SET u8 8 BYTE"],
    "x": ["XADD K * f v", "XADD K MAXLEN ~ 100000000 * f v", "XADD K MAXLEN = SIZE * f v"],
}


def encode(*args):
    parts = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b"*%d\r\n" % len(parts) + b"".join(b"$%d\r\n%s\r\n" % (len(p), p) for p in parts)


class Connection:
    def __init__(self):
        self.sock = socket.create_connection(("127.0.0.1", PORT), timeout=30)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.stream = self.sock.makefile("rb", 1 << 20)

    def close(self):
        self.stream.close()
        self.sock.close()

    def read(self):
        line = self.stream.readline()
        if not line.endswith(b"\r\n") or line.startswith(b"-"):
            raise RuntimeError(line)
        kind, value = line[:1], line[1:-2]
        if kind == b"+":
            return value
        n = int(value)
        if kind == b":":
            return n
        if n < 0:
            return None
        if kind == b"$":
            data = self.stream.read(n + 2)
            if not data.endswith(b"\r\n"):
                raise EOFError
            return data[:-2]
        if kind == b"*":
            return [self.read() for _ in range(n)]
        raise RuntimeError(line)

    def do(self, *args):
        self.sock.sendall(encode(*args))
        return self.read()


@contextlib.contextmanager
def server(image):
    flags = shlex.split(os.getenv("ARGS", ""))
    with tempfile.TemporaryDirectory(dir="build", prefix="complex.") as directory:
        cmd = ["taskset", "-c", os.getenv("SRV", "40-43"), image, "--port", str(PORT),
               "--bind", "127.0.0.1", "--dir", os.path.abspath(directory), "--save", "",
               "--enable-debug-command", "yes", "--shards", "16", *flags]
        with open(directory + "/log", "w+") as log:
            p = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
            try:
                for _ in range(100):
                    if p.poll() is not None:
                        log.seek(0)
                        raise RuntimeError(log.read()[-2000:])
                    try:
                        c = Connection()
                        break
                    except OSError:
                        time.sleep(0.1)
                else:
                    raise TimeoutError(image)
                with contextlib.closing(c):
                    yield c
            finally:
                p.terminate()
                p.wait()


def fill(c, family, k, n, prefix="m"):
    if family == "v":
        c.do("SET", k, b"x" * (10000 if n == 1000 else 10000000))
        return
    for i in range(0, n, 500):
        group = range(i, i + 500)
        if family == "h":
            c.do("HSET", k, *(x for j in group for x in (f"f{j}", j)))
        if family == "s":
            c.do("SADD", k, *(f"{prefix}{j}" for j in group))
        if family == "z":
            c.do("ZADD", k, *(x for j in group for x in (j, f"m{j}")))
        if family == "l":
            c.do("RPUSH", k, *(f"{prefix}{j}" for j in group))
        if family == "x":
            c.sock.sendall(b"".join(encode("XADD", k, "*", "f", j) for j in group))
            for _ in group:
                c.read()


def destination(c, key):
    shard = c.do("DEBUG", "SHARD", key)
    for j in range(256):
        other = f"dst:{key}:{j}"
        if c.do("DEBUG", "SHARD", other) != shard:
            return other
    raise AssertionError("could not put the destination on another shard")


def sample(c, spec, k, d, i, n):
    tokens = spec.split()
    # Seed bytes are 'x' (120), with bit 77 clear. Change both targets
    # every time so an unchanged SETBIT cannot hide a payload copy.
    values = {"K": k, "D": d, "SIZE": n, "BIT": 1 - i % 2, "BYTE": i + 1}
    args = [values.get(x, x.replace("#", str(i))) for x in tokens]
    if MODE == "exec":
        request = encode("MULTI") + encode(*args) + encode("EXEC")
    elif MODE == "script":
        keys = [key for key in (k, d) if key in args]
        script = "return redis.call(" + ",".join(f"ARGV[{j+1}]" for j in range(len(args))) + ")"
        request = encode("EVAL", script, len(keys), *keys, *args)
    else:
        request = encode(*args)
    mover = tokens[0] in ("LMOVE", "RPOPLPUSH") and MODE != "script"
    if mover:
        pop_left = tokens[0] == "LMOVE" and tokens[3] == "LEFT"
        expected = c.do("LINDEX", args[1], 0 if pop_left else -1)
    if MODE == "save":
        wait_for(c, "persistence", b"rdb_bgsave_in_progress:0")
        c.do("BGSAVE")
    start = time.perf_counter_ns()
    c.sock.sendall(request)
    result = c.read()
    if MODE == "exec":
        if result != b"OK" or c.read() != b"QUEUED":
            raise AssertionError(spec)
        result, = c.read()
    elapsed = (time.perf_counter_ns() - start) / 1000
    if MODE == "save" and b"rdb_bgsave_in_progress:1" not in c.do("INFO", "persistence"):
        raise WindowMiss()
    if mover:
        push_left = tokens[0] == "RPOPLPUSH" or tokens[4] == "LEFT"
        if expected is None or expected != result or c.do("LINDEX", args[2], 0 if push_left else -1) != expected:
            raise AssertionError((spec, expected, result))
    if ((tokens[0] == "SETBIT" and result != (i % 2 if tokens[-1] == "BIT" else int(i > 0 or N % 2))) or
        (tokens[0] == "BITFIELD" and result != [i or 120]) or
        (tokens[0] == "LPOS" and result != 5) or
        (tokens[0] == "LINSERT" and result != n + i + 1) or
        (tokens[0] == "SMOVE" and result != 1) or
        (tokens[0] in ("LMOVE", "RPOPLPUSH") and result is None)):
        raise AssertionError((spec, result))
    return elapsed


class WindowMiss(Exception):
    pass


def wait_for(c, section, state):
    for _ in range(1000):
        if state in c.do("INFO", section):
            return
        time.sleep(0.01)
    raise AssertionError(state)


def run(image):
    rows = {}
    with server(image) as c, contextlib.closing(Connection()) as waiter:
        if MODE == "wait":
            waiter.sock.sendall(encode("BZPOPMIN", "waiting", 0))
            wait_for(c, "clients", b"blocked_clients:1")
        if MODE == "save":
            c.do("SET", "ballast", os.urandom(16 << 20))
        if MODE == "log":
            # Seeding with full after-images would write the growing stream
            # 100,000 times before the first measured command.
            for family in CASES:
                for n in SIZES:
                    k = f"{family}:{n}:0"
                    fill(c, family, k, n)
                    if family in ("l", "s"):
                        fill(c, family, destination(c, k), n, "d")
            if c.do("CONFIG", "SET", "appendonly", "yes") != b"OK":
                raise AssertionError("could not enable appendonly")
            if c.do("CONFIG", "GET", "appendonly")[1] != b"yes":
                raise AssertionError("appendonly is off")
        for family, cases in CASES.items():
            if MODE == "wait" and family != "z":
                continue
            for n in SIZES:
                for attempt in range(3):
                    k = f"{family}:{n}:{attempt}"
                    d = destination(c, k)
                    if MODE != "log":
                        fill(c, family, k, n)
                        if family in ("l", "s"):
                            fill(c, family, d, n, "d")
                    try:
                        for spec in cases:
                            if MODE == "script" and spec.split()[0] in ("SMOVE", "LMOVE", "RPOPLPUSH"):
                                try:
                                    # Exercise the allowlist before any large
                                    # cross-shard script copy could exhaust its budget.
                                    sample(c, spec, "empty-src", "empty-dst", 0, n)
                                except RuntimeError as exc:
                                    if "is not allowed from scripts" not in str(exc):
                                        raise
                                    rows[spec, n] = None
                                    continue
                                raise AssertionError(("script allowlist changed", spec))
                            costs = [sample(c, spec, k, d, i, n) for i in range(N)]
                            rows[spec, n] = statistics.median(costs)
                        break
                    except WindowMiss:
                        if attempt == 2:
                            raise AssertionError(("save did not overlap", family, n))
                if family == "l":
                    if c.do("LLEN", d) != n or c.do("LLEN", k) != n - N:
                        raise AssertionError("list cardinality")
                if family == "s":
                    if c.do("SCARD", d) != n or c.do("SCARD", k) != n + 2*N:
                        raise AssertionError("set cardinality")
        if MODE == "wait":
            c.do("ZADD", "waiting", 1, "first", 2, "second")
            if waiter.read() != [b"waiting", b"first", b"1"]:
                raise AssertionError("waiter missed publication")
    return rows


if __name__ == "__main__":
    if MODE not in ("direct", "exec", "script", "save", "wait", "log") or not 1 <= N < 100:
        raise ValueError("MODE or N")
    images = sys.argv[1:]
    if len(images) < 3 or not 26900 <= PORT <= 26999:
        raise ValueError("expected T0 BASE POST and a lane port")
    print(MODE, os.getenv("ARGS", ""), "small/large median microseconds", *images, flush=True)
    results = [run(image) for image in images]
    worse = 0
    for spec, n in results[0]:
        if n != SIZES[0]:
            continue
        pairs = [[r[spec, size] for size in SIZES] for r in results]
        if all(pair == [None, None] for pair in pairs):
            print(spec.ljust(40), "refused by the script allowlist on all images")
            continue
        a, b = pairs[-1]
        bad = max(a / pairs[0][0], b / pairs[0][1]) > 2.5 and b - pairs[0][1] > 30
        worse += bad
        print(spec.ljust(40), *(f"{x:8.1f}/{y:8.1f}" for x, y in pairs),
              "WORSE" if bad else "GROWS" if b > max(100, 4*a) else "")
    sys.exit(bool(worse))
