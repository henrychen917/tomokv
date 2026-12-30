#!/usr/bin/env python3
"""Shared client, geometry and reporting helpers for tests/*.py.

`import _lib` works from any battery because python3 puts the script's own directory (tests/)
first on sys.path. Nothing here starts a server. Readiness takes an endpoint and,
optionally, the already launched child; command helpers take a live connection.

House rules this module encodes:

  * DETERMINISTIC hooks over timing luck. `armed()` arms a DEBUG window hook and ALWAYS disarms
    it, and refuses to proceed if the arm did not answer OK (an unarmed "deterministic" arm is a
    timing arm in disguise).
  * A geometry claim is PROVED on this boot. `shard_of()` and `topology()` ask the server; nothing
    is inferred from key names or from the default shard-home map (the hash seed is drawn from the
    kernel at every boot, and the balancer can move shards).
  * "Owner" means the thread that owns a shard -- the `shard <sid> <owner_tid>` rows of DEBUG
    LBSIGNALS. Every worker serves clients. A worker can have no shards.
  * A skip is visible and carries a reason. `Report.skip(..., strict=True)` marks a skip that
    means "the mechanism could not be armed" (a DEBUG hook denied, a knob absent); under
    TOMO_GATE_STRICT=1 -- exported by tests/gate.sh -- such a skip fails the battery, so a gate row
    can never turn green by silently skipping the arm it exists for. A probabilistic discovery arm
    that found no window is `strict=False`: it is reported, never a failure.
  * `skip_all(reason)` exits 3 when a battery cannot apply to this boot. The gate counts exit 3
    as a failed row.
"""

import contextlib
import errno
import json
import os
import socket
import sys
import time
from collections import namedtuple

# ------------------------------------------------------------------------------------------------
# RESP client
# ------------------------------------------------------------------------------------------------


class RespError(Exception):
    """A `-ERR ...` reply. Returned by Conn.read(), never raised by it, so a reader thread keeps
    the server's exact text instead of a generic exception."""

    def __init__(self, message):
        if isinstance(message, str):
            message = message.encode()
        super().__init__(message)
        self.message = message

    def __eq__(self, other):
        return isinstance(other, RespError) and self.message == other.message

    def __hash__(self):
        return hash(self.message)

    def __repr__(self):
        return "RespError(%r)" % self.message

    def __str__(self):
        return self.message.decode("utf-8", "replace")


def encode(*args):
    """One RESP command frame. str -> utf-8, bytes as-is, everything else via str()."""
    parts = [b"*%d\r\n" % len(args)]
    for arg in args:
        if isinstance(arg, str):
            arg = arg.encode()
        elif not isinstance(arg, (bytes, bytearray)):
            arg = str(arg).encode()
        parts.append(b"$%d\r\n%s\r\n" % (len(arg), arg))
    return b"".join(parts)


def own_port(port):
    """A test of the gate stays on the ports of its slot: another one of the gate's belongs to a server of a
    neighbour. Two tests that stepped too far found its data there, and it their load."""
    first, last, mine, count = (int(os.environ.get('GATE_' + name) or 0) for name in ('PORT_FIRST', 'PORT_LAST', 'PORT', 'SLOT_PORTS'))
    if count and first <= port <= last and not mine <= port < mine + count:
        raise AssertionError(f'port {port} belongs to another slot of the gate: this one has {mine}-{mine + count - 1}')
    return port


class Conn:
    """A blocking RESP2/RESP3 connection with a complete reader.

    read() returns: simple strings and verbatim/bulk strings as bytes, integers as int, nulls as
    None, arrays/sets/pushes as lists, maps as FLAT [k, v, k, v] lists (order preserved, duplicate
    keys kept), doubles/big numbers/booleans as their raw bytes (`,1.5` -> b"1.5", `#t` -> b"t"),
    attributes (`|`) are consumed and discarded, and errors as RespError instances.
    """

    _read_deadline = None

    def __init__(self, host, port, timeout=30.0, nodelay=True, rcvbuf=None, buffering=1 << 20):
        self.host, self.port = host, own_port(int(port))
        self.sock = socket.create_connection((host, self.port), timeout=timeout)
        self.sock.settimeout(timeout)
        if nodelay:
            self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        if rcvbuf:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
            if hasattr(socket, "TCP_WINDOW_CLAMP"):
                self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_WINDOW_CLAMP, rcvbuf)
        self.file = self.sock.makefile("rb", buffering=buffering)
        self._read_deadline = None

    # -- transport ----------------------------------------------------------------------------
    def raw(self, payload):
        self.sock.sendall(payload)

    def send(self, *args):
        self.sock.sendall(encode(*args))

    def close(self, reset=False):
        if self.sock is None:
            return
        try:
            if reset:
                import struct
                self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            self.file.close()
            self.sock.close()
        except OSError:
            pass
        self.sock = None

    # -- reader ---------------------------------------------------------------------------------
    def _read(self, size):
        if self._read_deadline is None:
            return self.file.read(size)
        # BufferedReader.read() can perform many recv calls. Bound each one by
        # the SAME readiness deadline, even if a peer drips an incomplete reply.
        result = bytearray()
        while len(result) < size:
            left = self._read_deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("readiness deadline expired during reply")
            self.sock.settimeout(min(.5, left))
            data = self.file.read1(size - len(result))
            if not data:
                raise EOFError("server closed the connection during readiness")
            result.extend(data)
        return bytes(result)

    def _line(self):
        if getattr(self, "_read_deadline", None) is None:
            line = self.file.readline()
        else:
            line = bytearray()
            while not line.endswith(b"\n"):
                byte = self._read(1)
                if not byte:
                    raise EOFError("server closed the connection")
                line.extend(byte)
            line = bytes(line)
        if not line:
            raise EOFError("server closed the connection")
        if not line.endswith(b"\r\n"):
            raise AssertionError("bad RESP line (no CRLF): %r" % line[:40])
        return line[:-2]

    def read(self):
        # Serverless wire fakes implement the public reader without inheriting
        # Conn's private readiness transport.
        read = getattr(self, "_read", self.file.read)
        while True:
            head = read(1)
            if not head:
                raise EOFError("server closed the connection")
            body = self._line()
            if head == b"+":
                return body
            if head == b"-":
                return RespError(body)
            if head == b":":
                return int(body)
            if head in (b"$", b"="):
                size = int(body)
                if size < 0:
                    return None
                data = read(size)
                if len(data) != size or read(2) != b"\r\n":
                    raise AssertionError("bad bulk trailer for %d-byte reply" % size)
                return data
            if head in (b"*", b"~", b">"):
                count = int(body)
                if count < 0:
                    return None
                return [self.read() for _ in range(count)]
            if head == b"%":
                count = int(body)
                if count < 0:
                    return None
                return [self.read() for _ in range(2 * count)]
            if head == b"|":                      # attribute: consume and read the real reply
                for _ in range(2 * int(body)):
                    self.read()
                continue
            if head == b"_":
                return None
            if head in (b",", b"#", b"("):
                return body
            raise AssertionError("unknown RESP marker %r" % (head + body[:20]))

    def cmd(self, *args):
        self.send(*args)
        return self.read()

    def must(self, *args):
        reply = self.cmd(*args)
        if isinstance(reply, RespError):
            raise reply
        return reply


LOADING_REPLY = b"LOADING Redis is loading the dataset in memory"


def wait_ready(host, port, *, timeout=30.0, process=None, log_path=None, pid=None):
    """Return a PING-verified connection, bounded by one monotonic deadline.

    A supplied fresh child log must contain its exact ready banner before the
    first connect. Callers create/truncate that log before spawning the child.
    The server loads before listening; exact LOADING is accepted only as a retry
    for compatible peers, never as readiness. No application command is retried.
    An owned child must identify itself. Shell callers may supply their $! as pid.
    """
    from pathlib import Path
    deadline = time.monotonic() + timeout
    owned_pid = process.pid if process is not None else pid
    if owned_pid is not None and (not isinstance(owned_pid, int) or owned_pid <= 0):
        raise ValueError("readiness requires a positive child PID")
    if process is not None and pid is not None and pid != process.pid:
        raise ValueError("conflicting readiness child PIDs")

    def exited(message):
        # Refusal tests require the child's actual diagnostic, not merely its
        # exit status. Keep it attached to the failure of this owned boot.
        if log_path is not None:
            try:
                message += "\n" + Path(log_path).read_text(errors="replace")[-2000:]
            except OSError:
                pass
        return RuntimeError(message)

    def check_process():
        if process is not None:
            status = process.poll()
            if status is not None:
                raise exited("server exited during boot (status %s)" % status)
        elif owned_pid is not None:
            try:
                os.kill(owned_pid, 0)
            except ProcessLookupError as error:
                raise exited("server exited during boot (pid %s)" % owned_pid) from error

    def remaining():
        left = deadline - time.monotonic()
        if left <= 0:
            raise TimeoutError("readiness deadline expired during handshake")
        return min(.5, left)

    last = "no connection"
    banner = "listening on %s:%d" % (host, int(port))
    while time.monotonic() < deadline:
        check_process()
        if log_path is not None:
            try:
                announced = banner + "\n" in Path(log_path).read_text(
                    errors="replace").splitlines(keepends=True)
            except FileNotFoundError:
                announced = False
            if not announced:
                last = "ready banner absent"
                time.sleep(min(.02, max(0, deadline - time.monotonic())))
                continue
        conn = None
        try:
            conn = Conn(host, port, timeout=remaining())
            conn._read_deadline = deadline
            conn.sock.settimeout(remaining())
            answer = conn.cmd("PING")
            if isinstance(answer, RespError) and answer.message == LOADING_REPLY:
                last = str(answer)
            elif answer != b"PONG":
                raise AssertionError("readiness PING returned %r" % (answer,))
            else:
                if owned_pid is not None:
                    conn.sock.settimeout(remaining())
                    actual = info(conn, "SERVER")
                    if actual.get("process_id") != str(owned_pid):
                        raise AssertionError("readiness peer PID mismatch: expected %s, got %r" %
                                             (owned_pid, actual.get("process_id")))
                check_process()
                if time.monotonic() >= deadline:
                    raise TimeoutError("readiness deadline expired during handshake")
                conn._read_deadline = None
                conn.sock.settimeout(timeout)
                ready, conn = conn, None
                return ready
        except (OSError, EOFError) as error:
            if isinstance(error, OSError) and not isinstance(error, (
                    ConnectionRefusedError, ConnectionResetError, ConnectionAbortedError,
                    BrokenPipeError, TimeoutError)) and error.errno not in (
                        errno.ECONNREFUSED, errno.ECONNRESET, errno.ECONNABORTED,
                        errno.EPIPE, errno.ETIMEDOUT, errno.ENETUNREACH, errno.EHOSTUNREACH):
                raise
            last = repr(error)
        finally:
            if conn is not None:
                conn.close()
        time.sleep(min(.02, max(0, deadline - time.monotonic())))
    raise TimeoutError("server readiness timed out after %.3fs: %s" % (timeout, last))


_PORT_OWNERS = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                            'build', 'port-release')


def note_port_owner(port, label):
    """Record which owned server last held `port` (the next boot's wait names it)."""
    try:
        os.makedirs(_PORT_OWNERS, exist_ok=True)
        with open(os.path.join(_PORT_OWNERS, f'{port}.json'), 'w') as f:
            json.dump(dict(label=label, stopped=time.time()), f)
    except OSError:
        pass


def wait_port_bindable(port, timeout=10.0, host='127.0.0.1'):
    """Bounded wait until a test listener on host:port succeeds exactly as the server's boot probe
    does (SO_REUSEADDR, bind, listen: TIME_WAIT never blocks it, a live or lingering listener does). After a forced exit io_uring
    can hold an exited server's listener until its asynchronous ring teardown, and the next
    leg's boot on the same port fails with EADDRINUSE. Returns None when the port was free at
    once; otherwise prints and returns the wait, naming the port's previous owner."""
    started, wall, attempts = time.monotonic(), time.time(), 0
    while True:
        attempts += 1
        with socket.socket() as probe:
            probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:  # the server's own boot probe: SO_REUSEADDR, bind, listen (boot_support.h)
                probe.bind((host, port))
                probe.listen(1)
                bound = True
            except OSError:
                bound = False
        elapsed = time.monotonic() - started
        if bound and attempts == 1:
            return None
        if bound or elapsed >= timeout:
            break
        time.sleep(0.01)
    after = 'an unknown previous owner'
    try:
        with open(os.path.join(_PORT_OWNERS, f'{port}.json')) as f:
            owner = json.load(f)
        after = f"{owner['label']} (it exited {wall - owner['stopped']:.1f} s before the wait began)"
    except (OSError, ValueError, KeyError):
        pass
    record = dict(ms=round(elapsed * 1000), port=port, after=after, released=bound)
    print(f"waited {record['ms']} ms for port {port} release after {after}"
          + ('' if bound else f'; still not bindable after {timeout:g} s'), flush=True)
    return record


def host_port(argv=None, default_port=6379):
    argv = sys.argv if argv is None else argv
    host = argv[1] if len(argv) > 1 else "127.0.0.1"
    port = int(argv[2]) if len(argv) > 2 else default_port
    return host, port


# ------------------------------------------------------------------------------------------------
# INFO / topology
# ------------------------------------------------------------------------------------------------


def call(conn, *args):
    """Send one command on any test's connection object: _lib.Conn (`cmd`) or the per-battery
    classes that predate it (`cmd` or `command`). Lets the geometry helpers below serve every
    battery before its client is migrated."""
    fn = getattr(conn, "cmd", None) or getattr(conn, "command", None)
    if fn is None:
        raise TypeError("connection object needs a cmd()/command() method: %r" % (conn,))
    return fn(*args)


def info(conn, section=None, *sections):
    """INFO [section ...] as {field: str}. Section headers are dropped."""
    raw = call(conn, "INFO", section, *sections) if section else call(conn, "INFO")
    if not isinstance(raw, bytes):
        raise AssertionError("INFO %s returned %r" % (section or "", raw))
    out = {}
    for line in raw.decode("utf-8", "replace").splitlines():
        if not line or line.startswith("#") or ":" not in line:
            continue
        key, value = line.split(":", 1)
        out[key] = value
    return out


def info_int(conn, section, key):
    """A counter the battery rests on. Absent is a FAILURE, never 0 (vacuous-validation rule)."""
    table = info(conn, section)
    if key not in table:
        raise AssertionError("INFO %s has no %s; the battery cannot prove its mechanism fired"
                             % (section, key))
    return int(table[key])


def thread_mode(conn):
    """'1s' (fused), from INFO server."""
    mode = info(conn, "server").get("thread_mode")
    if mode != "1s":
        raise AssertionError("INFO server has no thread_mode field (got %r)" % (mode,))
    return mode


LbThread = namedtuple("LbThread", "tid role domain clients iterations ops busy_ns idle_ns cpu_ns "
                                  "depth_sum depth_samples full_events wakes_sent wakes_recv spins "
                                  "queue_delay_samples queue_delay_ewma_us oldest_age_us "
                                  "oldest_age_samples oldest_age_ewma_us oldest_age_min_us "
                                  "oldest_age_max_us")
LbShard = namedtuple("LbShard", "sid owner domain ops foreign migrations size obj_bytes")
LbSnapshot = namedtuple("LbSnapshot", "threads shards rollups derived raw")
Topology = namedtuple("Topology", "roles shard_owner owners mode")


def lbsignals(conn):
    """Parse DEBUG LBSIGNALS (grammar: src/core/lbsignals.h:154-166, src/cmd/lbsignals.cc:147)."""
    raw = call(conn, "DEBUG", "LBSIGNALS")
    if not isinstance(raw, bytes):
        raise AssertionError(
            "DEBUG LBSIGNALS unavailable; boot with --enable-debug-command yes: %r" % (raw,))
    text = raw.decode("utf-8", "replace")
    if not text.startswith("lbver 1"):
        raise AssertionError("DEBUG LBSIGNALS: missing 'lbver 1' header: %r" % text[:80])
    threads, shards, rollups, derived = [], [], {}, {}
    for line in text.splitlines():
        f = line.split()
        if not f:
            continue
        if f[0] == "thread":
            threads.append(LbThread(
                int(f[1]), f[2], int(f[3]), int(f[4]), int(f[5]), int(f[6]), int(f[7]), int(f[8]),
                int(f[9]), int(f[10]), int(f[11]), int(f[12]), int(f[13]), int(f[14]), int(f[15]),
                int(f[16]), float(f[17]), int(f[18]), int(f[19]), float(f[20]), int(f[21]),
                int(f[22])))
        elif f[0] == "shard":
            shards.append(LbShard(int(f[1]), int(f[2]), int(f[3]), int(f[4]), int(f[5]),
                                  int(f[6]), int(f[7]), int(f[8])))
        elif f[0] == "rollup":
            rollups[f[1]] = {
                "threads": int(f[2]), "ops": int(f[3]), "busy_ns": int(f[4]), "idle_ns": int(f[5]),
                "cpu_ns": int(f[6]), "busy_frac": float(f[7]), "ns_per_op": float(f[8]),
                "avg_depth": float(f[9]), "full_events": int(f[10]),
                "queue_delay_samples": int(f[11]), "queue_delay_ewma_us": float(f[12]),
                "oldest_age_min_us": int(f[13]), "oldest_age_max_us": int(f[14]),
                "oldest_age_ewma_us": float(f[15])}
        elif f[0] == "derived":
            derived = {f[i]: f[i + 1] for i in range(1, len(f) - 1, 2)}
    return LbSnapshot(threads, shards, rollups, derived, text)


def topology(conn):
    """Who owns which shard, from the SHARD rows (true on fused workers).

    roles:       {tid: 'io'|'ex'|'fused'} -- informational; never select owners by it
    shard_owner: {sid: owner_tid}
    owners:      sorted distinct owner tids (the concurrency units for cross-owner races)
    mode:        '1s'
    """
    snap = lbsignals(conn)
    if not snap.shards:
        raise AssertionError("DEBUG LBSIGNALS reported no shard rows")
    roles = {t.tid: t.role for t in snap.threads}
    shard_owner = {s.sid: s.owner for s in snap.shards}
    mode = snap.derived.get("thread_mode")
    if mode != "1s":
        raise AssertionError("DEBUG LBSIGNALS has no derived thread_mode (got %r)" % (mode,))
    return Topology(roles, shard_owner, sorted(set(shard_owner.values())), mode)


def landed(connect, thread, wanted, count=1, limit=None):
    """`count` connections from connect() whose thread(conn) is `wanted`, a value or a predicate.

    The worker with the fewest connections gets the next one, so the others stay open until all are
    found. Closing each at once would bring back the same worker forever. And a connection prefers the
    worker on whose core its packets arrive (core/accept_place.h), over loopback the core that this
    thread runs on: so it goes round the CPUs it may use. A list for count > 1.
    """
    hit = wanted if callable(wanted) else lambda tid: tid == wanted
    found, others = [], []
    cpus = sorted(os.sched_getaffinity(0))
    try:
        for attempt in range(limit or 512 + 64 * count):
            os.sched_setaffinity(0, {cpus[attempt % len(cpus)]})
            conn = connect()
            (found if hit(thread(conn)) else others).append(conn)
            if len(found) == count:
                return found if count > 1 else found[0]
    finally:
        os.sched_setaffinity(0, cpus)
        for conn in others:
            conn.close()
    raise AssertionError(f'{len(found)} of {count} connections found their worker in '
                         f'{len(found) + len(others)} attempts')


def shard_of(conn, key):
    reply = call(conn, "DEBUG", "SHARD", key)
    if not isinstance(reply, int):
        raise AssertionError(
            "DEBUG SHARD unavailable; boot with --enable-debug-command yes: %r" % (reply,))
    return reply


def shards_of(conn, keys):
    """[(shard, owner_tid), ...] for keys, preserving input order in one DEBUG reply.

    A shard move can overlap the command. Each row gives its owner at the instant of the read.
    For a coherent topology, wait for key balancing to settle and compare owners against a fresh
    LBSIGNALS shard-row map.
    """
    keys = list(keys)
    if not keys:
        return []
    reply = call(conn, "DEBUG", "SHARDS", *keys)
    if not isinstance(reply, list) or len(reply) != len(keys):
        raise AssertionError(
            "DEBUG SHARDS unavailable or malformed for %d keys: %r" % (len(keys), reply))
    rows = []
    for index, pair in enumerate(reply):
        if (not isinstance(pair, list) or len(pair) != 2 or
                not isinstance(pair[0], int) or not isinstance(pair[1], int)):
            raise AssertionError("DEBUG SHARDS row %d is not [sid, owner_tid]: %r"
                                 % (index, pair))
        rows.append((pair[0], pair[1]))
    return rows


class PlacementChanged(AssertionError):
    """A truthful key probe disagrees with the earlier owner snapshot."""


def stable_key_placement(conn, keys, topo=None, attempts=4, batch_size=256):
    """Read a bounded, coherent placement before publishing any selected keys.

    A discovery pass has no writers or holds. Re-read both observations after a
    move; malformed replies fail immediately. Never combine keys from different
    placements or accept perpetual movement as a passing geometry witness.
    """
    if attempts <= 0 or batch_size <= 0:
        raise ValueError("placement attempts and batch_size must be positive")
    keys = list(keys)
    original = topo
    before = topo or topology(conn)
    for attempt in range(attempts):
        rows = []
        for first in range(0, len(keys), batch_size):
            rows.extend(shards_of(conn, keys[first:first + batch_size]))
        if any(shard not in before.shard_owner for shard, _ in rows):
            raise AssertionError("DEBUG SHARDS returned a shard that LBSIGNALS did not report")
        after = topology(conn)
        if (before.shard_owner == after.shard_owner and
                all(owner == before.shard_owner[shard] for shard, owner in rows)):
            if original is not None and original is not after:
                # Existing callers retain these containers while choosing peers.
                original.shard_owner.clear()
                original.shard_owner.update(after.shard_owner)
                original.owners[:] = after.owners
                original.roles.clear()
                original.roles.update(after.roles)
            return after, rows
        before = after
    raise PlacementChanged("placement did not stabilize across DEBUG SHARDS/LBSIGNALS "
                           "after %d complete probes" % attempts)


def probe_keys(conn, prefix, topo, limit=8000, width=4, batch_size=256):
    """Yield candidates only after their entire discovery placement is stable."""
    if batch_size <= 0:
        raise ValueError("batch_size must be positive")
    fmt = "%s:%0" + str(width) + "d"
    keys = [fmt % (prefix, index) for index in range(limit)]
    _, rows = stable_key_placement(conn, keys, topo, batch_size=batch_size)
    yield from ((key, shard, owner) for key, (shard, owner) in zip(keys, rows))


def owner_buckets(conn, prefix, want_owners=2, per_owner=1, limit=8000, topo=None):
    """{owner_tid: [keys]} with at least `want_owners` distinct OWNERS holding >= `per_owner` keys
    each. Owners, not shards: two shards on one executor are one concurrency unit."""
    topo = topo or topology(conn)
    if len(topo.owners) < want_owners:
        raise AssertionError(
            "geometry needs %d distinct shard owners; this boot has %d (%s, thread-mode %s)"
            % (want_owners, len(topo.owners), topo.owners, topo.mode))
    by_owner = {}
    for key, _shard, owner in probe_keys(conn, prefix, topo, limit):
        by_owner.setdefault(owner, []).append(key)
        if sum(1 for keys in by_owner.values() if len(keys) >= per_owner) >= want_owners:
            return by_owner
    counts = {owner: len(keys) for owner, keys in by_owner.items()}
    raise AssertionError("could not find %d owners x %d keys in %d probes: %r"
                         % (want_owners, per_owner, limit, counts))


def cross_owner_pair(conn, prefix, topo=None):
    """(key_a, key_b, owner_a, owner_b) proven to live on two different OWNERS."""
    buckets = owner_buckets(conn, prefix, want_owners=2, per_owner=1, topo=topo)
    owners = sorted(owner for owner, keys in buckets.items() if keys)[:2]
    return buckets[owners[0]][0], buckets[owners[1]][0], owners[0], owners[1]


def same_shard_pair(conn, prefix, limit=8000, topo=None):
    """(key_a, key_b, shard): two keys on ONE physical shard (the localfast geometry)."""
    topo = topo or topology(conn)
    by_shard = {}
    for key, shard, _owner in probe_keys(conn, prefix, topo, limit):
        by_shard.setdefault(shard, []).append(key)
        if len(by_shard[shard]) == 2:
            return by_shard[shard][0], by_shard[shard][1], shard
    raise AssertionError("no same-shard key pair in %d probes" % limit)


# ------------------------------------------------------------------------------------------------
# timing helpers
# ------------------------------------------------------------------------------------------------


def wait_placement_idle(conn, timeout=30.0):
    """Require a real idle LB stage. Dispatch of the probe also passes the DB barrier."""
    deadline = time.monotonic() + timeout
    original_timeout = conn.sock.gettimeout()
    last = {}

    def remaining():
        left = deadline - time.monotonic()
        if left <= 0:
            raise AssertionError("placement did not become idle within %.3fs: %r" %
                                 (timeout, last))
        return left

    try:
        while True:
            left = remaining()
            conn.sock.settimeout(left if original_timeout is None else min(left, original_timeout))
            fields = info(conn, "SERVER", "LB")
            last = {key: fields.get(key) for key in ('thread_mode', 'tomokv_keylb_stage')}
            if last['thread_mode'] != '1s':
                raise AssertionError('missing fused INFO witness: %r' % last)
            lb_stage = last['tomokv_keylb_stage']
            if lb_stage is None or not lb_stage.isdecimal():
                raise AssertionError("INFO cannot establish key-LB state: %r" % last)
            left = remaining()
            if lb_stage == "0":
                return
            time.sleep(min(0.05, left))
    finally:
        conn.sock.settimeout(original_timeout)


def debug_load(conn, subcommand="RELOAD", timeout=30.0):
    """Require DEBUG RELOAD/LOADAOF to succeed; retry one exact placement-race refusal once.

    Both idle waits share one deadline. The observation is not an admission lock: a transition
    can start before DEBUG reaches loading_begin(). A second refusal, every other error, and any
    non-OK reply fail the battery. Accept the str/bytes OK forms of the existing battery clients.
    """
    if subcommand not in ("RELOAD", "LOADAOF"):
        raise ValueError("debug_load only accepts RELOAD or LOADAOF")
    deadline = time.monotonic() + timeout
    for attempt in range(2):
        wait_placement_idle(conn, max(0.0, deadline - time.monotonic()))
        reply = call(conn, "DEBUG", subcommand)
        if (attempt == 0 and isinstance(reply, Exception) and
                str(reply) == "ERR loading is not allowed during a placement transition"):
            continue
        if reply not in (b"OK", "OK"):
            raise AssertionError("DEBUG %s required for persistence round-trip: %r" %
                                 (subcommand, reply))
        return reply


def wait_until(predicate, timeout, interval=0.02):
    """Poll `predicate()` until true or `timeout` seconds pass. Returns the last predicate value."""
    deadline = time.monotonic() + timeout
    result = predicate()
    while not result and time.monotonic() < deadline:
        time.sleep(interval)
        result = predicate()
    return result


def pipelined_rate(conn, frame, reply, ops, depth):
    """ops/s for `frame` sent `depth`-deep; every reply must equal `reply` byte-for-byte."""
    batch = frame * depth
    want = reply * depth
    rounds = ops // depth
    t0 = time.perf_counter()
    for _ in range(rounds):
        conn.sock.sendall(batch)
        got = conn.file.read(len(want))
        if got != want:
            raise AssertionError("reply mismatch %r" % got[:64])
    return (rounds * depth) / (time.perf_counter() - t0)


@contextlib.contextmanager
def armed(conn, name, value):
    """Arm `DEBUG <name> <value>`, yield, always disarm with 0. Both replies must be OK."""
    reply = call(conn, "DEBUG", name, str(value))
    if reply != b"OK":
        raise AssertionError("could not arm DEBUG %s %s: %r" % (name, value, reply))
    try:
        yield
    finally:
        reply = call(conn, "DEBUG", name, "0")
        if reply != b"OK":
            raise AssertionError("could not disarm DEBUG %s: %r" % (name, reply))


# ------------------------------------------------------------------------------------------------
# reporting
# ------------------------------------------------------------------------------------------------


def strict_mode():
    return os.environ.get("TOMO_GATE_STRICT", "") == "1"


def skip_all(reason):
    """The whole battery does not apply to this boot. Exit 3 (the gate paints it red)."""
    print("SKIP-ALL: %s" % reason, flush=True)
    sys.exit(3)


class Report:
    """ok/bad/skip lines in the house format plus the final `TAG PASS|FAIL n` line."""

    def __init__(self, tag):
        self.tag = tag
        self.checks = 0
        self.failures = []
        self.skips = []
        self.strict_skips = []

    def ok(self, name, detail=""):
        self.checks += 1
        print("  %-52s ok %s" % (name, detail), flush=True)

    def bad(self, name, detail=""):
        self.checks += 1
        self.failures.append("%s %s" % (name, detail))
        print("  %-52s FAIL %s" % (name, detail), flush=True)

    def check(self, name, cond, detail=""):
        (self.ok if cond else self.bad)(name, detail)
        return bool(cond)

    def skip(self, name, reason, strict=False):
        """strict=True: 'the mechanism could not be armed' (hook denied, knob absent) -- a failure
        under TOMO_GATE_STRICT=1. strict=False: a probabilistic window that did not open."""
        (self.strict_skips if strict else self.skips).append("%s -- %s" % (name, reason))
        print("  %-52s SKIP %s" % (name, reason), flush=True)

    def finish(self):
        if self.strict_skips and strict_mode():
            for entry in self.strict_skips:
                self.failures.append("strict: skipped arm would have been vacuous: " + entry)
                print("  FAIL (TOMO_GATE_STRICT) %s" % entry, flush=True)
        verdict = "PASS" if not self.failures else "FAIL %d" % len(self.failures)
        print("%s %s (checks=%d skips=%d%s)" % (
            self.tag, verdict, self.checks, len(self.skips) + len(self.strict_skips),
            " strict" if strict_mode() else ""), flush=True)
        sys.exit(1 if self.failures else 0)


# What still holds the worker of a key from its first to its last moment. Long commands (SORT, big ranges) make
# room for others in between, a script does not.
HOLD = "local x = 0 for i = 1, tonumber(ARGV[1]) do x = x + i % 7 end return redis.call('EXISTS', KEYS[1])"


def hold_loops(conn, key, seconds):
    """How many rounds of HOLD take so long here: EVAL HOLD 1 key rounds."""
    began = time.monotonic()
    conn.must('EVAL', HOLD, 1, key, 4000000)
    return int(4000000 * seconds / (time.monotonic() - began))
