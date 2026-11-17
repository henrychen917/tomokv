#!/usr/bin/env python3
"""evict11 capacity battery: what a store under maxmemory and an allkeys policy keeps.

The defect it pins (1.1 lane embedfit): with maxmemory on, every shard owns an OBJECT IDLETIME
clock, a radix tree indexed by object address whose 2,048-byte leaves are charged to the shard's
eviction budget and are never freed while the limit stays on. When strings of 193..1,024 bytes
are built as one block, the clock indexes blocks of up to 1 KiB on pages shared by the shards
of one thread, its leaves outgrow the shard's share, eviction empties the shard and writes are
refused: split 6:2 kept 31-43 keys of 1,000 B under a 3,000,000-byte limit and refused thousands
of SETs, where v1.0 kept 2,272 and refused none (v11-wave/evict-rootcause.md, sections 1-6).

Every cell runs on a FRESH boot (history between cells moves the numbers) and writes N unique
fixed-width keys in pipelines of 500, N = max(20,000, 8 x limit / (value + 64)), so the store
turns over its contents several times. Then INFO at the limit, an OBJECT ENCODING census of
every survivor, CONFIG SET maxmemory 0 (frees the clock; what is left is exactly the live
objects), the same limit again (a fresh clock), a second burst of the same size, and the
measurements once more.

  retained = (dataset after maxmemory 0 + 12 x keys) / limit      [share of the limit kept as data]

Per cell and burst. Every threshold is taken from v1.0 (3c74a9db59, bins/tomokv-v1-082a2caf)
running this battery, with the margin stated where it is defined below; none is fitted to the
fixed build. v1.0 itself refuses a few writes and keeps under 55% in some cells (20-byte keys,
the armed lane, 64 shards), so the capacity bounds are per cell against v1.0 (table V10):
  C1  refusals under an allkeys policy: refused <= C1_MAX_REFUSED x offered.
  C2  retained >= C2_FACTOR x v1.0's retained for the same cell. For values up to 192 B the
      target "retained >= 0.55" is printed as a non-gating TARGET line: the clock's per-key cost
      there is a v1.0 residual that stays until the clock is redesigned.
  C3  retained(v) >= C3_RATIO x retained(1,025 B) for v in 193..1,024, same mode, atomic mode and
      key width (self-calibrating against the size whose layout never changed).
  C4  no collapse: keys at the end of a burst >= C4_RATIO x the peak key count sampled during it.
  C5  exactness: the dataset after maxmemory 0 equals the census (count x object bytes for each
      encoding), and (dataset at the limit - dataset after maxmemory 0 - 8 x shards) is a whole
      number of 2,048-byte clock units: the only charge that survives is clock nodes.
  C6  bounded residue: clock / limit <= v1.0's for the same cell + C6_MARGIN, for 193 B and up
      (reported for <= 192 B).
  C7  re-enable: after maxmemory 0 and the same limit again, the dataset is the live objects plus
      a fresh clock (whole units, no key lost), and the second burst passes C1-C6 and C8 again.
  C8  premise witness: with maxmemory on, every survivor of 193..1,024 B is `raw` (the v1.0
      layout); <= 192 B is `embstr`; > 1,024 B is `raw`.
Non-vacuity, required in every cell or the cell fails: evicted_keys > 0; N >= 6 x the keys kept;
the store ended within NV_SLACK of the limit; INFO agreed with DBSIZE NOW and stopped changing.

Sections (one fresh boot per cell, mode and atomic mode; --modes split fused armed fused64):
  capacity  the cells above (default). fused64 = fused with 64 shards and 4 x the limit
            (the same 187,500 bytes per shard, 8 shards per thread), 300 and 1,000 B.
  paths     every string construction path while maxmemory is on: SET and its options, MSET(NX)
            on one and across shards (atomic candidates at --atomic 1), GETSET, the TTL re-headers
            (EXPIRE, PEXPIREAT, GETEX), PERSIST, SETRANGE, APPEND, INCR/INCRBYFLOAT, SETBIT, BITOP,
            BITFIELD, PFADD/PFMERGE, COPY and RENAME on one and across shards, MOVE, RESTORE,
            MULTI/EXEC, EVAL, FCALL, DEBUG RELOAD and DEBUG LOADAOF. A result of 193..1,024 B
            must be `raw` with its exact bytes.
  bootload  (audit C1) write the 200, 512 or 1,000 B keys that take 60% / 90% of the limit in
            the v1.0 layout, at maxmemory 0; persist (AOF or SAVE), restart with --maxmemory and
            load. With no client write: keys kept (RESTART_KEEP), loaded strings `raw`, the first
            write admitted; then a burst must keep C2_FACTOR x what v1.0 keeps after the same
            restart (V10_BOOT), refusing at most C1_MAX_REFUSED.
  enable    (audit C2) populate 2,000,000 value bytes of 200, 512 or 1,000 B at maxmemory 0, then
            CONFIG SET maxmemory 1.5 x / 2 x used_memory: keys kept (ENABLE_KEEP), the first write
            and 1,000 more admitted.
  runtime   the limit enabled at runtime on a populated store, 2 x and 8 x the dataset, then a
            burst: keys left, the clock, refusals, recovery. Report only (no assertion).
"""
import argparse
import contextlib
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

LIMIT = 3_000_000
SHARDS = 16
SIZES = [64, 192, 193, 300, 512, 1000, 1024, 1025, 4096]
FUSED_EXTRA = [8192, 8193]            # 1.1's IO-side prebuild boundary (fused only)
POLICY_SIZES = [300, 1000]
KEYS = {'k8': ('e:%06d', 'x:%06d'), 'k20': ('k:%018d', 'y:%018d')}   # fixed width: 8 / 20 bytes
PIPELINE = 500
OOM = b"-OOM command not allowed when used memory > 'maxmemory'."

# ---- thresholds, all from v1.0 (runs listed in `git show ba4d702dec4bd889b27beadc034c4c8b3fa25054:MEASURE-REQUEST-evict11.md`) --------------------
C1_MAX_REFUSED = 0.01  # v1.0 worst 0.31% (61 of 20,000 at 4,096 B split): x3.2 for its run spread
C2_FACTOR = 0.90       # 10% below v1.0's lowest retained share for the same cell
TARGET_RETAINED = 0.55  # v1.0's floor for 193 B and up with 8-byte keys and 16 shards
C3_RATIO = 0.62        # v1.0 minimum 0.688 (split, 20-byte key, 193 B vs 1,025 B) x 0.9
C4_RATIO = 0.67        # v1.0 minimum 0.747 (armed, 20-byte key, 8,192 B, first burst) x 0.9
C6_MARGIN = 0.10       # clock share at most 0.10 above v1.0's highest for the same cell
NV_SLACK = 4 * 4096 + 2048   # one object plus a new clock path (4 branches + a leaf) per shard

# v1.0's capacity per cell: (mode, key, size, policy, shards) -> (lowest retained share, highest
# clock share) over both atomic modes, both bursts and two complete runs of this battery on
# bins/tomokv-v1-082a2caf. The command-line cell uses the CONFIG SET cell of the same shape.
V10 = {
    ('split', 'k20', 300, 'allkeys-lfu', 16): (0.594, 0.403),
    ('split', 'k20', 1000, 'allkeys-lfu', 16): (0.768, 0.229),
    ('split', 'k20', 64, 'allkeys-lru', 16): (0.191, 0.808),
    ('split', 'k20', 192, 'allkeys-lru', 16): (0.127, 0.871),
    ('split', 'k20', 193, 'allkeys-lru', 16): (0.540, 0.458),
    ('split', 'k20', 300, 'allkeys-lru', 16): (0.593, 0.404),
    ('split', 'k20', 512, 'allkeys-lru', 16): (0.680, 0.316),
    ('split', 'k20', 1000, 'allkeys-lru', 16): (0.768, 0.229),
    ('split', 'k20', 1024, 'allkeys-lru', 16): (0.768, 0.229),
    ('split', 'k20', 1025, 'allkeys-lru', 16): (0.786, 0.207),
    ('split', 'k20', 4096, 'allkeys-lru', 16): (0.864, 0.131),
    ('split', 'k20', 300, 'allkeys-random', 16): (0.594, 0.403),
    ('split', 'k20', 1000, 'allkeys-random', 16): (0.768, 0.229),
    ('split', 'k8', 300, 'allkeys-lfu', 16): (0.671, 0.327),
    ('split', 'k8', 1000, 'allkeys-lfu', 16): (0.808, 0.185),
    ('split', 'k8', 64, 'allkeys-lru', 16): (0.196, 0.803),
    ('split', 'k8', 192, 'allkeys-lru', 16): (0.135, 0.862),
    ('split', 'k8', 193, 'allkeys-lru', 16): (0.606, 0.392),
    ('split', 'k8', 300, 'allkeys-lru', 16): (0.671, 0.327),
    ('split', 'k8', 512, 'allkeys-lru', 16): (0.735, 0.262),
    ('split', 'k8', 1000, 'allkeys-lru', 16): (0.808, 0.185),
    ('split', 'k8', 1024, 'allkeys-lru', 16): (0.808, 0.185),
    ('split', 'k8', 1025, 'allkeys-lru', 16): (0.819, 0.174),
    ('split', 'k8', 4096, 'allkeys-lru', 16): (0.861, 0.120),
    ('split', 'k8', 300, 'allkeys-random', 16): (0.671, 0.327),
    ('split', 'k8', 1000, 'allkeys-random', 16): (0.808, 0.185),
    ('fused', 'k20', 300, 'allkeys-lfu', 16): (0.802, 0.196),
    ('fused', 'k20', 1000, 'allkeys-lfu', 16): (0.502, 0.491),
    ('fused', 'k20', 64, 'allkeys-lru', 16): (0.475, 0.524),
    ('fused', 'k20', 192, 'allkeys-lru', 16): (0.464, 0.535),
    ('fused', 'k20', 193, 'allkeys-lru', 16): (0.769, 0.229),
    ('fused', 'k20', 300, 'allkeys-lru', 16): (0.802, 0.196),
    ('fused', 'k20', 512, 'allkeys-lru', 16): (0.835, 0.163),
    ('fused', 'k20', 1000, 'allkeys-lru', 16): (0.502, 0.491),
    ('fused', 'k20', 1024, 'allkeys-lru', 16): (0.502, 0.491),
    ('fused', 'k20', 1025, 'allkeys-lru', 16): (0.507, 0.491),
    ('fused', 'k20', 4096, 'allkeys-lru', 16): (0.631, 0.354),
    ('fused', 'k20', 8192, 'allkeys-lru', 16): (0.572, 0.425),
    ('fused', 'k20', 8193, 'allkeys-lru', 16): (0.604, 0.393),
    ('fused', 'k20', 300, 'allkeys-random', 16): (0.802, 0.196),
    ('fused', 'k20', 1000, 'allkeys-random', 16): (0.502, 0.491),
    ('fused', 'k8', 300, 'allkeys-lfu', 16): (0.833, 0.165),
    ('fused', 'k8', 1000, 'allkeys-lfu', 16): (0.577, 0.418),
    ('fused', 'k8', 64, 'allkeys-lru', 16): (0.486, 0.513),
    ('fused', 'k8', 192, 'allkeys-lru', 16): (0.464, 0.535),
    ('fused', 'k8', 193, 'allkeys-lru', 16): (0.812, 0.187),
    ('fused', 'k8', 300, 'allkeys-lru', 16): (0.833, 0.165),
    ('fused', 'k8', 512, 'allkeys-lru', 16): (0.856, 0.142),
    ('fused', 'k8', 1000, 'allkeys-lru', 16): (0.592, 0.404),
    ('fused', 'k8', 1024, 'allkeys-lru', 16): (0.592, 0.404),
    ('fused', 'k8', 1025, 'allkeys-lru', 16): (0.614, 0.382),
    ('fused', 'k8', 4096, 'allkeys-lru', 16): (0.662, 0.316),
    ('fused', 'k8', 8192, 'allkeys-lru', 16): (0.658, 0.305),
    ('fused', 'k8', 8193, 'allkeys-lru', 16): (0.658, 0.301),
    ('fused', 'k8', 300, 'allkeys-random', 16): (0.833, 0.165),
    ('fused', 'k8', 1000, 'allkeys-random', 16): (0.592, 0.404),
    ('armed', 'k20', 300, 'allkeys-lfu', 16): (0.802, 0.196),
    ('armed', 'k20', 1000, 'allkeys-lfu', 16): (0.502, 0.491),
    ('armed', 'k20', 64, 'allkeys-lru', 16): (0.475, 0.524),
    ('armed', 'k20', 192, 'allkeys-lru', 16): (0.453, 0.546),
    ('armed', 'k20', 193, 'allkeys-lru', 16): (0.769, 0.229),
    ('armed', 'k20', 300, 'allkeys-lru', 16): (0.802, 0.196),
    ('armed', 'k20', 512, 'allkeys-lru', 16): (0.835, 0.163),
    ('armed', 'k20', 1000, 'allkeys-lru', 16): (0.502, 0.491),
    ('armed', 'k20', 1024, 'allkeys-lru', 16): (0.502, 0.491),
    ('armed', 'k20', 1025, 'allkeys-lru', 16): (0.493, 0.502),
    ('armed', 'k20', 4096, 'allkeys-lru', 16): (0.576, 0.404),
    ('armed', 'k20', 8192, 'allkeys-lru', 16): (0.528, 0.436),
    ('armed', 'k20', 8193, 'allkeys-lru', 16): (0.604, 0.359),
    ('armed', 'k20', 300, 'allkeys-random', 16): (0.802, 0.196),
    ('armed', 'k20', 1000, 'allkeys-random', 16): (0.502, 0.491),
    ('armed', 'k8', 300, 'allkeys-lfu', 16): (0.778, 0.219),
    ('armed', 'k8', 1000, 'allkeys-lfu', 16): (0.588, 0.408),
    ('armed', 'k8', 64, 'allkeys-lru', 16): (0.475, 0.524),
    ('armed', 'k8', 192, 'allkeys-lru', 16): (0.453, 0.546),
    ('armed', 'k8', 193, 'allkeys-lru', 16): (0.756, 0.242),
    ('armed', 'k8', 300, 'allkeys-lru', 16): (0.800, 0.198),
    ('armed', 'k8', 512, 'allkeys-lru', 16): (0.800, 0.196),
    ('armed', 'k8', 1000, 'allkeys-lru', 16): (0.585, 0.411),
    ('armed', 'k8', 1024, 'allkeys-lru', 16): (0.588, 0.408),
    ('armed', 'k8', 1025, 'allkeys-lru', 16): (0.614, 0.382),
    ('armed', 'k8', 4096, 'allkeys-lru', 16): (0.659, 0.320),
    ('armed', 'k8', 8192, 'allkeys-lru', 16): (0.658, 0.309),
    ('armed', 'k8', 8193, 'allkeys-lru', 16): (0.706, 0.288),
    ('armed', 'k8', 300, 'allkeys-random', 16): (0.800, 0.198),
    ('armed', 'k8', 1000, 'allkeys-random', 16): (0.592, 0.404),
    ('fused64', 'k8', 300, 'allkeys-lru', 64): (0.671, 0.327),
    ('fused64', 'k8', 1000, 'allkeys-lru', 64): (0.338, 0.658),
}


def objbytes(encoding, key_len, size):
    """FlatStore's exact accounting for one string object: allocator class of the block, plus
    the class of the external value block (kvobj_size, src/store/kvobj.h)."""
    if encoding == 'embstr':
        return good_size(8 + key_len + size)
    if encoding == 'raw':
        return good_size(8 + key_len + 8) + good_size(size)
    raise AssertionError('unexpected encoding %r' % encoding)


def good_size(n):
    """jemalloc size classes as src/base/alloc.h good_size computes them."""
    if n == 0:
        return 0
    if n <= 8:
        return 8
    if n <= 128:
        return (n + 15) & ~15
    k = (n - 1).bit_length() - 1
    step = 1 << (k - 2)
    return (n + step - 1) & ~(step - 1)


def expected_encoding(size):
    return 'embstr' if size <= 192 else 'raw'


def burst_count(limit, size):
    return max(20000, -(-8 * limit // (size + 64)))


# ---- wire ---------------------------------------------------------------------------------------
def enc(*args):
    out = [b'*%d\r\n' % len(args)]
    for a in args:
        a = a if isinstance(a, bytes) else str(a).encode()
        out.append(b'$%d\r\n%s\r\n' % (len(a), a))
    return b''.join(out)


class Conn:
    def __init__(self, port, timeout=60):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = b''
        self.pos = 0

    def close(self):
        with contextlib.suppress(OSError):
            self.sock.close()

    def _fill(self):
        data = self.sock.recv(1 << 20)
        if not data:
            raise EOFError('server closed the connection')
        if self.pos:
            self.buf = self.buf[self.pos:]
            self.pos = 0
        self.buf += data

    def _line(self):
        while True:
            i = self.buf.find(b'\r\n', self.pos)
            if i >= 0:
                line = self.buf[self.pos:i]
                self.pos = i + 2
                return line
            self._fill()

    def read(self):
        line = self._line()
        t = line[:1]
        if t in (b'+', b'-'):
            return line
        if t == b':':
            return int(line[1:])
        if t == b'$':
            n = int(line[1:])
            if n < 0:
                return None
            while len(self.buf) - self.pos < n + 2:
                self._fill()
            v = self.buf[self.pos:self.pos + n]
            self.pos += n + 2
            return v
        if t == b'*':
            n = int(line[1:])
            return None if n < 0 else [self.read() for _ in range(n)]
        if t == b'_':
            return None
        raise ValueError(line)

    def cmd(self, *args):
        self.sock.sendall(enc(*args))
        return self.read()

    def must(self, *args):
        r = self.cmd(*args)
        assert not (isinstance(r, bytes) and r.startswith(b'-')), (args, r)
        return r

    def simple_replies(self, n):
        """Read n simple-string/error replies; return (ok, oom, other_errors, first_other)."""
        ok = oom = other = 0
        first = None
        for _ in range(n):
            line = self._line()
            if line == b'+OK':
                ok += 1
            elif line == OOM:
                oom += 1
            else:
                other += 1
                first = first or line
        return ok, oom, other, first


def info(c):
    d = {}
    for section in ('memory', 'stats'):
        text = c.cmd('INFO', section).decode(errors='replace')
        for ln in text.splitlines():
            if ':' in ln:
                k, v = ln.split(':', 1)
                d[k] = v.strip()
    return d


def settled(c, expect_dataset=None, timeout=10.0):
    """INFO/DBSIZE are published by each owner at the end of its batch. Drive every owner with
    DBSIZE NOW (an exact census) and read until the published values agree with it and stop
    changing; with expect_dataset, until the dataset equals it (armed boots free the clock only
    after a QSBR grace period)."""
    deadline = time.monotonic() + timeout
    last = None
    while True:
        now_keys = c.cmd('DBSIZE', 'NOW')
        d = info(c)
        keys = c.cmd('DBSIZE')
        snap = dict(keys=now_keys, published_keys=keys,
                    dataset=int(d['used_memory_dataset']), used=int(d['used_memory']),
                    evicted=int(d.get('evicted_keys', 0)),
                    allocated=int(d.get('allocator_allocated', 0) or 0))
        stable = last is not None and all(snap[k] == last[k] for k in
                                          ('keys', 'published_keys', 'dataset', 'evicted'))
        target = expect_dataset is None or snap['dataset'] == expect_dataset
        if stable and snap['keys'] == snap['published_keys'] and target:
            return snap
        if time.monotonic() > deadline:
            snap['unsettled'] = True
            return snap
        last = snap
        time.sleep(0.05)


def census(c):
    """OBJECT ENCODING of every key; returns {encoding: count}."""
    keys = c.cmd('KEYS', '*') or []
    counts = {}
    for i in range(0, len(keys), 1000):
        part = keys[i:i + 1000]
        c.sock.sendall(b''.join(enc('OBJECT', 'ENCODING', k) for k in part))
        for _ in part:
            r = c.read()
            e = r.decode() if isinstance(r, bytes) else repr(r)
            counts[e] = counts.get(e, 0) + 1
    return counts, len(keys)


def burst(c, fmt, size, n, limit, sample_points):
    """n unique SETs of `size` bytes in pipelines of PIPELINE; samples at sample_points."""
    value = b'v' * size
    head = b'*3\r\n$3\r\nSET\r\n'
    tail = b'\r\n$%d\r\n%s\r\n' % (size, value)
    klen = len(fmt % 0)
    khead = b'$%d\r\n' % klen
    points = sorted(set(p for p in sample_points if 0 < p <= n))
    samples = []
    ok = oom = other = 0
    first_other = None
    done = 0
    pi = 0
    while done < n:
        stop = min(done + PIPELINE, n)
        if pi < len(points) and points[pi] < stop:
            stop = points[pi]
        c.sock.sendall(b''.join(head + khead + (fmt % j).encode() + tail
                                for j in range(done, stop)))
        a, b, o, f = c.simple_replies(stop - done)
        ok, oom, other = ok + a, oom + b, other + o
        first_other = first_other or f
        done = stop
        if pi < len(points) and done == points[pi]:
            d = info(c)
            samples.append(dict(offered=done, keys=c.cmd('DBSIZE'),
                                dataset=int(d['used_memory_dataset']), refused=oom))
            pi += 1
    return dict(offered=n, ok=ok, refused=oom, other=other, first_other=first_other,
                samples=samples)


# ---- servers ------------------------------------------------------------------------------------
def port_open(port):
    try:
        with socket.create_connection(('127.0.0.1', port), timeout=0.2):
            return True
    except OSError:
        return False


@contextlib.contextmanager
def server(args, argv, directory):
    assert not port_open(args.port), 'port %d already accepts connections' % args.port
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'argv.json').write_text(json.dumps(argv) + '\n')
    env = dict(os.environ, LC_ALL='C')
    with (directory / 'server.log').open('w') as log:
        proc = subprocess.Popen(['taskset', '-c', args.cores, *argv], stdout=log,
                                stderr=subprocess.STDOUT, env=env, cwd=directory)
    try:
        deadline = time.monotonic() + 60
        while not port_open(args.port):
            if proc.poll() is not None:
                raise AssertionError('server exited before it listened: ' +
                                     (directory / 'server.log').read_text()[-2000:])
            if time.monotonic() > deadline:
                raise AssertionError('server never listened on %d' % args.port)
            time.sleep(0.01)
        yield proc
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        deadline = time.monotonic() + 10
        while port_open(args.port) and time.monotonic() < deadline:
            time.sleep(0.01)


def mode_args(args, mode):
    if mode == 'split':
        return ['--ratio', args.ratio]
    if mode in ('fused', 'fused64'):
        return ['--thread-mode', 'fused', '--read-local', '0']
    if mode == 'armed':
        return ['--thread-mode', 'fused', '--read-local', '1']
    raise SystemExit('unknown mode ' + mode)


def base_argv(args, mode, atomic, shards, directory, extra=(), fresh=True):
    """Server argv with an EMPTY persistence directory unless fresh=False (a restart that
    must load what the previous boot left there)."""
    if fresh and directory.exists():
        shutil.rmtree(directory)
    directory.mkdir(parents=True, exist_ok=True)
    return [str(Path(args.binary).resolve()), '--port', str(args.port), '--bind', '127.0.0.1',
            '--shards', str(shards), '--dir', str(directory.resolve()), '--save', '', '--databases', '1',
            '--atomic', str(atomic), *mode_args(args, mode), *extra]


# ---- the capacity cells -------------------------------------------------------------------------
def cells(args):
    out = []
    for mode in args.modes:
        for atomic in args.atomics:
            if mode == 'fused64':
                for size in (300, 1000):
                    out.append(dict(mode=mode, atomic=atomic, key='k8', size=size,
                                    policy='allkeys-lru', by='config', shards=64,
                                    limit=4 * LIMIT))
                continue
            sizes = SIZES + (FUSED_EXTRA if mode != 'split' else [])
            for key in args.keys:
                for size in sizes:
                    out.append(dict(mode=mode, atomic=atomic, key=key, size=size,
                                    policy='allkeys-lru', by='config', shards=SHARDS,
                                    limit=LIMIT))
                for size in POLICY_SIZES:
                    for policy in ('allkeys-lfu', 'allkeys-random'):
                        out.append(dict(mode=mode, atomic=atomic, key=key, size=size,
                                        policy=policy, by='config', shards=SHARDS, limit=LIMIT))
            # The limit from the command line, the first write arriving as soon as the port does.
            out.append(dict(mode=mode, atomic=atomic, key='k8', size=1000, policy='allkeys-lru',
                            by='cmdline', shards=SHARDS, limit=LIMIT))
    if args.sizes:
        out = [c for c in out if c['size'] in args.sizes]
    if args.policies:
        out = [c for c in out if c['policy'] in args.policies]
    return out


def cell_name(cell):
    return '%s-a%d-%s-%d-%s-%s-s%d' % (cell['mode'], cell['atomic'], cell['key'], cell['size'],
                                       cell['policy'].split('-')[1], cell['by'], cell['shards'])


def measure_phase(c, cell, fmt, n, limit, shards):
    size = cell['size']
    cap = limit / (size + 64)
    points = [round(n * i / 10) for i in range(1, 11)] + [round(3 * cap)]
    b = burst(c, fmt, size, n, limit, points)
    at_limit = settled(c)
    counts, listed = census(c)
    klen = len(fmt % 0)
    census_bytes = sum(cnt * objbytes(e, klen, size) for e, cnt in counts.items()
                       if e in ('embstr', 'raw'))
    c.must('CONFIG', 'SET', 'maxmemory', '0')
    freed = settled(c, expect_dataset=census_bytes)
    keys = freed['keys']
    clock = at_limit['dataset'] - freed['dataset']
    return dict(burst=b, at_limit=at_limit, census=counts, listed=listed,
                census_bytes=census_bytes, after_limit0=freed, keys=keys, clock=clock,
                clock_units=(clock - 8 * shards) / 2048.0,
                retained=(freed['dataset'] + 12 * keys) / limit,
                clock_share=clock / limit,
                peak=max([s['keys'] for s in b['samples']] + [at_limit['keys']]),
                obj_max=max([objbytes(e, klen, size) for e in ('embstr', 'raw')]))


def run_cell(args, cell, root):
    mode, atomic, size, limit, shards = (cell['mode'], cell['atomic'], cell['size'],
                                         cell['limit'], cell['shards'])
    fmt0, fmt1 = KEYS[cell['key']]
    n = burst_count(limit, size)
    directory = root / cell_name(cell)
    extra = []
    if cell['by'] == 'cmdline':
        extra = ['--maxmemory', str(limit), '--maxmemory-policy', cell['policy']]
    argv = base_argv(args, mode, atomic, shards, directory / 'data', extra)
    t0 = time.monotonic()
    with server(args, argv, directory):
        c = Conn(args.port)
        try:
            if cell['by'] == 'config':
                c.must('CONFIG', 'SET', 'maxmemory-policy', cell['policy'])
                c.must('CONFIG', 'SET', 'maxmemory', str(limit))
            first = measure_phase(c, cell, fmt0, n, limit, shards)
            # C7: the same limit again builds a fresh clock over the live objects only.
            c.must('CONFIG', 'SET', 'maxmemory', str(limit))
            reenabled = settled(c)
            second = measure_phase(c, cell, fmt1, n, limit, shards)
        finally:
            c.close()
    return dict(cell=cell, n=n, first=first, reenabled=reenabled, second=second,
                seconds=round(time.monotonic() - t0, 2))


def v10_key(cell):
    return (cell['mode'], cell['key'], cell['size'], cell['policy'], cell['shards'])


def judge_phase(r, phase, cell, v10):
    """Yield (assertion id, gating, passed, detail) for one burst."""
    p = r[phase]
    size, limit, shards = cell['size'], cell['limit'], cell['shards']
    b = p['burst']
    big = size >= 193
    ref = v10.get(v10_key(cell))
    yield ('NV evicted', True, p['at_limit']['evicted'] > 0,
           'evicted_keys=%d' % p['at_limit']['evicted'])
    yield ('NV offered', True, r['n'] >= 6 * max(1, p['keys']),
           'offered %d vs keys %d' % (r['n'], p['keys']))
    used = p['at_limit']['used']
    slack = shards * (p['obj_max'] + 12 + NV_SLACK)
    yield ('NV at-limit', True, limit - slack <= used <= limit,
           'used_memory %d, limit %d, slack %d' % (used, limit, slack))
    yield ('NV settled', True, not p['at_limit'].get('unsettled') and
           not p['after_limit0'].get('unsettled'), 'INFO/DBSIZE NOW agreed and stopped changing')
    yield ('C1', True, b['refused'] <= C1_MAX_REFUSED * b['offered'] and b['other'] == 0,
           'refused %d of %d (bound %d)%s' % (
               b['refused'], b['offered'], int(C1_MAX_REFUSED * b['offered']),
               ', other error %r' % b['first_other'] if b['other'] else ''))
    if ref is None:
        yield ('C2', True, False, 'retained %.3f: no v1.0 reference for this cell' % p['retained'])
    else:
        yield ('C2', True, p['retained'] >= C2_FACTOR * ref[0],
               'retained %.3f (floor %.3f = %.2f x v1.0 %.3f)' % (
                   p['retained'], C2_FACTOR * ref[0], C2_FACTOR, ref[0]))
    if not big:
        yield ('TARGET', False, p['retained'] >= TARGET_RETAINED,
               'retained %.3f vs %.2f (v1.0 residual until the clock is redesigned)' % (
                   p['retained'], TARGET_RETAINED))
    yield ('C4', True, p['keys'] >= C4_RATIO * p['peak'],
           'keys %d at the end, peak %d (series %s)' % (
               p['keys'], p['peak'], [s['keys'] for s in b['samples']]))
    exact = p['after_limit0']['dataset'] == p['census_bytes'] and \
        sum(p['census'].values()) == p['keys'] == p['listed']
    units = p['clock_units']
    yield ('C5', True, exact and units >= 0 and units == int(units),
           'dataset after limit 0 %d, census %s = %d bytes, keys %d; clock %d = 8x%d + %.2f x 2048' % (
               p['after_limit0']['dataset'], p['census'], p['census_bytes'], p['keys'],
               p['clock'], shards, units))
    if ref is None:
        yield ('C6', big, not big, 'clock %.3f: no v1.0 reference for this cell' % p['clock_share'])
    else:
        yield ('C6', big, (p['clock_share'] <= ref[1] + C6_MARGIN) if big else True,
               'clock %.3f of the limit (ceiling %.3f = v1.0 %.3f + %.2f%s)' % (
                   p['clock_share'], ref[1] + C6_MARGIN, ref[1], C6_MARGIN,
                   '' if big else ', reported only'))
    want = expected_encoding(size)
    seen = p['census']
    yield ('C8', True, set(seen) == {want},
           'census %s, expected all %s' % (seen, want))


def judge(results, v10):
    """Per-cell assertions plus the cross-cell C3; returns (rows, failures)."""
    rows, failures = [], 0
    ref1025 = {}
    for r in results:
        c = r['cell']
        if c['size'] == 1025 and c['policy'] == 'allkeys-lru' and c['by'] == 'config':
            ref1025[(c['mode'], c['atomic'], c['key'], c['shards'])] = (
                r['first']['retained'], r['second']['retained'])
    for r in results:
        c = r['cell']
        name = cell_name(c)
        checks = []
        for phase, tag in (('first', 'b1'), ('second', 'b2')):
            for aid, gating, passed, detail in judge_phase(r, phase, c, v10):
                checks.append(('%s %s' % (aid, tag), gating, passed, detail))
            if 193 <= c['size'] <= 1024:
                ref = ref1025.get((c['mode'], c['atomic'], c['key'], c['shards']))
                if ref is not None:
                    base = ref[0 if phase == 'first' else 1]
                    ratio = r[phase]['retained'] / base if base else 0.0
                    checks.append(('C3 %s' % tag, True, ratio >= C3_RATIO,
                                   'retained %.3f / %.3f at 1,025 B = %.2f (floor %.2f)' % (
                                       r[phase]['retained'], base, ratio, C3_RATIO)))
        re = r['reenabled']
        fresh = re['dataset'] - r['first']['after_limit0']['dataset']
        fresh_units = (fresh - 8 * c['shards']) / 2048.0
        checks.append(('C7 fresh clock', True,
                       re['keys'] == r['first']['keys'] and fresh_units >= 0 and
                       fresh_units == int(fresh_units) and not re.get('unsettled'),
                       'keys %d -> %d; fresh clock %d = 8x%d + %.2f x 2048' % (
                           r['first']['keys'], re['keys'], fresh, c['shards'], fresh_units)))
        cell_failed = False
        for aid, gating, passed, detail in checks:
            verdict = 'ok' if passed else ('FAIL' if gating else 'note')
            if gating and not passed:
                cell_failed = True
            rows.append('  %-46s %-16s %-4s %s' % (name, aid, verdict, detail))
        failures += cell_failed
        rows.append('  %-46s %-16s %s' % (
            name, 'summary', 'keys %d/%d retained %.3f/%.3f clock %.3f/%.3f refused %d/%d '
            'census %s/%s %.1fs' % (
                r['first']['keys'], r['second']['keys'], r['first']['retained'],
                r['second']['retained'], r['first']['clock_share'], r['second']['clock_share'],
                r['first']['burst']['refused'], r['second']['burst']['refused'],
                r['first']['census'], r['second']['census'], r['seconds'])))
    return rows, failures


def section_capacity(args):
    root = args.output / 'capacity'
    results = []
    plan = cells(args)
    print('capacity: %d cells, binary %s' % (len(plan), args.binary), flush=True)
    for cell in plan:
        try:
            r = run_cell(args, cell, root)
        except Exception as exc:  # a cell that cannot complete is a failure, never a skip
            print('  %-46s ERROR %r' % (cell_name(cell), exc), flush=True)
            results.append(dict(cell=cell, error=repr(exc)))
            continue
        results.append(r)
        f, s = r['first'], r['second']
        print('  %-46s keys %5d/%5d retained %.3f/%.3f clock %.3f/%.3f refused %d/%d census %s %.1fs'
              % (cell_name(cell), f['keys'], s['keys'], f['retained'], s['retained'],
                 f['clock_share'], s['clock_share'], f['burst']['refused'],
                 s['burst']['refused'], f['census'], r['seconds']), flush=True)
    (args.output / 'capacity.json').write_text(json.dumps(results, indent=1) + '\n')
    ok_results = [r for r in results if 'error' not in r]
    rows, failures = judge(ok_results, V10)
    print('\n'.join(rows))
    errors = len(results) - len(ok_results)
    print('capacity: %d cells, %d failed, %d errors' % (len(results), failures, errors))
    return failures + errors == 0 and bool(results)


# ---- every string construction path under maxmemory -----------------------------------------
PATH_LIMIT = 1 << 30      # roomy: the rule is "maxmemory is on", never "memory is short"
V300 = b'p' * 300         # a free fit with the short keys below (one block <= header + value)
V1000 = b'q' * 1000


class Paths:
    """One boot: build every string-producing path's result while maxmemory is on and require
    OBJECT ENCODING `raw` (and the exact bytes) for results of 193..1,024 bytes. Objects built
    BEFORE the limit was enabled keep their layout until something rebuilds them; the rebuild
    paths (TTL re-header, RENAME, MOVE, COPY, DEBUG RELOAD/LOADAOF) start from such objects."""

    def __init__(self, c, mode, atomic):
        self.c, self.mode, self.atomic = c, mode, atomic
        self.rows, self.failed = [], 0

    def check(self, case, ok, detail):
        self.rows.append('  %-8s a%d %-40s %-4s %s' % (self.mode, self.atomic, case,
                                                       'ok' if ok else 'FAIL', detail))
        self.failed += not ok

    def encoding(self, key, db=0):
        if db:
            self.c.must('SELECT', str(db))
        e = self.c.cmd('OBJECT', 'ENCODING', key)
        v = self.c.cmd('GET', key)
        if db:
            self.c.must('SELECT', '0')
        return (e.decode() if isinstance(e, bytes) else repr(e)), v

    def expect(self, case, key, value, db=0):
        e, v = self.encoding(key, db)
        want = expected_encoding(len(value))
        self.check(case, e == want and v == value,
                   'OBJECT ENCODING %s (want %s), %s' % (
                       e, want, 'bytes ok' if v == value else 'BYTES DIFFER (%r...)' % (v or b'')[:16]))

    def shard_of(self, keys):
        return [row[0] for row in self.c.cmd('DEBUG', 'SHARDS', *keys)]

    def pair(self, prefix, same):
        """Two key names on the same shard or on different shards (the hash is boot-random).
        Among SHARDS + 1 names two always share a shard (pigeonhole); a cross-shard partner of
        the first name is missed only if 4,095 names all hash to its shard."""
        names = ['%s:%d' % (prefix, i) for i in range(4096 if not same else SHARDS + 1)]
        sids = self.shard_of(names)
        seen = {}
        for name, sid in zip(names, sids):
            if same and sid in seen:
                return seen[sid], name
            if not same and sid != sids[0]:
                return names[0], name
            seen.setdefault(sid, name)
        raise AssertionError('no %s-shard pair among %d names' % ('same' if same else 'cross',
                                                                  len(names)))

    def partner(self, src, prefix, same):
        """A key name on src's shard (same) or on another shard, from up to 4,096 names."""
        home = self.shard_of([src])[0]
        names = ['%s:%d' % (prefix, i) for i in range(4096)]
        for name, sid in zip(names, self.shard_of(names)):
            if (sid == home) == same:
                return name
        raise AssertionError('no %s-shard partner for %s' % ('same' if same else 'cross', src))


def run_paths(args, mode, atomic, root):
    directory = root / ('%s-a%d' % (mode, atomic))
    argv = base_argv(args, mode, atomic, SHARDS, directory / 'data',
                     ['--enable-debug-command', 'yes', '--appendonly', 'yes'])
    argv[argv.index('--databases') + 1] = '16'          # MOVE needs a second database
    with server(args, argv, directory):
        c = Conn(args.port)
        try:
            t = Paths(c, mode, atomic)
            c.must('CONFIG', 'SET', 'maxmemory', '0')
            # Objects built while the limit is off: the 1.1 fit rule embeds these (free fits).
            pre = {}
            for name in ('expire', 'pexpireat', 'getex', 'copy-same', 'copy-cross',
                         'rename-same', 'rename-cross', 'move', 'reload', 'loadaof', 'getex-persist',
                         'overwrite-same', 'overwrite-class'):
                key = 'pre:' + name
                if name == 'getex-persist':
                    c.must('SET', key, V300, 'EX', '100000')
                else:
                    c.must('SET', key, V300)
                pre[name] = key
            before = t.encoding('pre:expire')[0]
            c.must('CONFIG', 'SET', 'maxmemory-policy', 'allkeys-lru')
            c.must('CONFIG', 'SET', 'maxmemory', str(PATH_LIMIT))
            t.check('premise: limit on', c.cmd('CONFIG', 'GET', 'maxmemory')[1] ==
                    str(PATH_LIMIT).encode(), 'CONFIG GET maxmemory')
            now = int(time.time())
            # SET and its options.
            c.must('SET', 'p:set', V300); t.expect('SET', 'p:set', V300)
            c.must('SET', 'p:set1000', V1000); t.expect('SET 1000 B', 'p:set1000', V1000)
            c.must('SET', 'p:ex', V300, 'EX', '1000'); t.expect('SET EX', 'p:ex', V300)
            c.must('SET', 'p:px', V300, 'PX', '1000000'); t.expect('SET PX', 'p:px', V300)
            c.must('SET', 'p:exat', V300, 'EXAT', str(now + 1000)); t.expect('SET EXAT', 'p:exat', V300)
            c.must('SET', 'p:pxat', V300, 'PXAT', str((now + 1000) * 1000))
            t.expect('SET PXAT', 'p:pxat', V300)
            c.must('SET', 'p:keep', 'a', 'EX', '1000'); c.must('SET', 'p:keep', V300, 'KEEPTTL')
            t.expect('SET KEEPTTL', 'p:keep', V300)
            c.must('SET', 'p:get', 'a'); c.must('SET', 'p:get', V300, 'GET')
            t.expect('SET GET', 'p:get', V300)
            c.must('SET', 'p:nx', V300, 'NX'); t.expect('SET NX', 'p:nx', V300)
            c.must('SET', 'p:xx', 'a'); c.must('SET', 'p:xx', V300, 'XX'); t.expect('SET XX', 'p:xx', V300)
            c.must('SETEX', 'p:setex', '1000', V300); t.expect('SETEX', 'p:setex', V300)
            c.must('PSETEX', 'p:psetex', '1000000', V300); t.expect('PSETEX', 'p:psetex', V300)
            c.must('SETNX', 'p:setnx', V300); t.expect('SETNX', 'p:setnx', V300)
            c.must('GETSET', 'p:getset', V300); c.must('GETSET', 'p:getset', V1000)
            t.expect('GETSET', 'p:getset', V1000)
            # Multi-key writes, on one shard and across shards (atomic candidates at --atomic 1).
            a, b = t.pair('ms', True)
            c.must('MSET', a, V300, b, V1000); t.expect('MSET one shard', a, V300)
            t.expect('MSET one shard (2nd key)', b, V1000)
            a, b = t.pair('mx', False)
            c.must('MSET', a, V300, b, V1000); t.expect('MSET cross-shard', a, V300)
            t.expect('MSET cross-shard (2nd key)', b, V1000)
            a, b = t.pair('mn', False)
            t.check('MSETNX cross-shard reply', c.cmd('MSETNX', a, V300, b, V300) == 1, 'reply 1')
            t.expect('MSETNX cross-shard', a, V300); t.expect('MSETNX cross-shard (2nd key)', b, V300)
            # Re-headers of objects built before the limit: TTL changes rebuild the header.
            c.must('EXPIRE', pre['expire'], '100000'); t.expect('EXPIRE re-header', pre['expire'], V300)
            c.must('PEXPIREAT', pre['pexpireat'], str((now + 100000) * 1000))
            t.expect('PEXPIREAT re-header', pre['pexpireat'], V300)
            t.check('GETEX EX reply', c.cmd('GETEX', pre['getex'], 'EX', '100000') == V300, 'value')
            t.expect('GETEX EX re-header', pre['getex'], V300)
            c.must('SET', 'p:persist', V300, 'EX', '1000'); c.must('PERSIST', 'p:persist')
            t.expect('PERSIST', 'p:persist', V300)
            t.check('GETEX PERSIST reply', c.cmd('GETEX', 'p:ex', 'PERSIST') == V300, 'value')
            t.expect('GETEX PERSIST', 'p:ex', V300)
            # In-place deadline changes keep an existing object's layout (no rebuild): reported.
            c.cmd('GETEX', pre['getex-persist'], 'PERSIST')
            e, _ = t.encoding(pre['getex-persist'])
            t.rows.append('  %-8s a%d %-40s note OBJECT ENCODING %s (built before the limit, '
                          'built %s; no rebuild)' % (mode, atomic, 'GETEX PERSIST of an older object',
                                                     e, before))
            # In-place overwrite (FlatStore::try_overwrite, unarmed only) keeps an older object's
            # allocation when the size class is unchanged: reported, not a rebuild. A write that
            # changes the class rebuilds, and the rebuild follows the rule.
            c.must('SET', pre['overwrite-same'], b'o' * 300)
            e, v = t.encoding(pre['overwrite-same'])
            t.rows.append('  %-8s a%d %-40s note OBJECT ENCODING %s (same-class SET on an older '
                          'object built %s; in place, no rebuild)%s' % (
                              mode, atomic, 'SET in place on an older object', e, before,
                              '' if v == b'o' * 300 else ' BYTES DIFFER'))
            t.failed += v != b'o' * 300
            c.must('SET', pre['overwrite-class'], V1000)
            t.expect('SET class change on an older object', pre['overwrite-class'], V1000)
            # Value rebuilds.
            c.must('SETRANGE', 'p:setrange', '0', V300); t.expect('SETRANGE new', 'p:setrange', V300)
            c.must('SET', 'p:grow', 'p' * 100); c.must('SETRANGE', 'p:grow', '100', 'p' * 200)
            t.expect('SETRANGE growth', 'p:grow', V300)
            c.must('SET', 'p:append', 'p' * 192); c.must('APPEND', 'p:append', 'p' * 108)
            t.expect('APPEND', 'p:append', V300)
            c.must('SET', 'p:appint', '12345'); c.must('APPEND', 'p:appint', V300)
            t.expect('APPEND to an integer', 'p:appint', b'12345' + V300)
            c.must('SET', 'p:incr', '41'); c.must('INCR', 'p:incr')
            e, v = t.encoding('p:incr')
            t.check('INCR stays an integer', e == 'int' and v == b'42', 'OBJECT ENCODING %s' % e)
            c.must('SET', 'p:float', '1.5'); c.must('INCRBYFLOAT', 'p:float', '2')
            t.expect('INCRBYFLOAT (short result)', 'p:float', b'3.5')
            c.must('SETBIT', 'p:bits', '2399', '1')
            bits = b'\x00' * 299 + b'\x01'
            t.expect('SETBIT', 'p:bits', bits)
            c.must('BITOP', 'OR', 'p:bitop', 'p:bits', 'p:bits'); t.expect('BITOP', 'p:bitop', bits)
            c.must('BITFIELD', 'p:bf', 'SET', 'u8', '2392', '255')
            t.expect('BITFIELD', 'p:bf', b'\x00' * 299 + b'\xff')
            c.must('PFADD', 'p:hll', *['e%d' % i for i in range(200)])
            hll = c.cmd('GET', 'p:hll')
            t.expect('PFADD (%d-byte HLL)' % len(hll), 'p:hll', hll)
            c.must('PFMERGE', 'p:hll2', 'p:hll')
            t.expect('PFMERGE (%d-byte HLL)' % len(c.cmd('GET', 'p:hll2')), 'p:hll2',
                     c.cmd('GET', 'p:hll2'))
            # Copies and moves of objects built before the limit.
            for same, name in ((True, 'copy-same'), (False, 'copy-cross')):
                src = pre[name]
                dst = t.partner(src, name + ':dst', same)
                t.check('COPY %s reply' % ('same shard' if same else 'cross-shard'),
                        c.cmd('COPY', src, dst) == 1, 'reply 1')
                t.expect('COPY %s' % ('same shard' if same else 'cross-shard'), dst, V300)
            for same, name in ((True, 'rename-same'), (False, 'rename-cross')):
                src = pre[name]
                dst = t.partner(src, name + ':dst', same)
                c.must('RENAME', src, dst)
                t.expect('RENAME %s' % ('same shard' if same else 'cross-shard'), dst, V300)
            t.check('MOVE reply', c.cmd('MOVE', pre['move'], '1') == 1, 'reply 1')
            t.expect('MOVE to db 1', pre['move'], V300, db=1)
            dump = c.cmd('DUMP', 'p:set')
            c.must('RESTORE', 'p:restore', '0', dump); t.expect('RESTORE', 'p:restore', V300)
            # Transactions and scripts.
            c.must('MULTI'); c.cmd('SET', 'p:multi', V300); c.cmd('APPEND', 'p:multi2', V300)
            t.check('MULTI/EXEC reply', isinstance(c.cmd('EXEC'), list), 'EXEC array')
            t.expect('MULTI/EXEC SET', 'p:multi', V300); t.expect('MULTI/EXEC APPEND', 'p:multi2', V300)
            c.must('EVAL', "return redis.call('SET', KEYS[1], ARGV[1])", '1', 'p:eval', V300)
            t.expect('EVAL SET', 'p:eval', V300)
            c.must('FUNCTION', 'LOAD', 'REPLACE', "#!lua name=evict11\n"
                   "redis.register_function('setv', function(k, a) return redis.call('SET', k[1], a[1]) end)")
            c.must('FCALL', 'setv', '1', 'p:fcall', V300); t.expect('FCALL SET', 'p:fcall', V300)
            # Reloads while the limit is on: objects are rebuilt by the load paths.
            c.must('DEBUG', 'RELOAD'); t.expect('DEBUG RELOAD (snapshot load)', pre['reload'], V300)
            t.expect('DEBUG RELOAD (SET result)', 'p:set', V300)
            c.must('DEBUG', 'LOADAOF'); t.expect('DEBUG LOADAOF (AOF load)', pre['loadaof'], V300)
            t.expect('DEBUG LOADAOF (SET result)', 'p:set1000', V1000)
        finally:
            c.close()
    return t


def section_paths(args):
    root = args.output / 'paths'
    rows, failed = [], 0
    for mode in [m for m in args.modes if m != 'fused64']:
        for atomic in args.atomics:
            try:
                t = run_paths(args, mode, atomic, root)
            except Exception as exc:
                rows.append('  %-8s a%d ERROR %r' % (mode, atomic, exc))
                failed += 1
                continue
            rows += t.rows
            failed += t.failed
    print('\n'.join(rows))
    print('paths: %d failed' % failed)
    return failed == 0 and bool(rows)


# ---- C1: a restart that loads strings while --maxmemory is configured --------------------------
RESTART_SIZES = (200, 512, 1000)
RESTART_LEVELS = (0.6, 0.9)    # used_memory before the restart, as a share of the limit
# Keys a restart with no client write must keep, per fill level. v1.0 (two runs, 36 restarts per
# level) keeps every key at 60% (its boot-time clock is at most 16% of the limit) and at least
# 0.936 at 90% (split, snapshot, 200 B): 60% keeps all, 90% keeps 0.9 x 0.936.
RESTART_KEEP = {0.6: 1.0, 0.9: 0.84}
# What a burst after the restart keeps, per (mode, source, size, level): v1.0's lowest over the
# same two runs; the floor is C2_FACTOR times it (a restart keeps the boot-time clock, so v1.0
# keeps less than on a fresh boot, e.g. 0.47 at 200 B split from 90%).
V10_BOOT = {
    ('split', 'aof', 200, 0.6): 0.540,
    ('split', 'aof', 200, 0.9): 0.474,
    ('split', 'aof', 512, 0.6): 0.726,
    ('split', 'aof', 512, 0.9): 0.698,
    ('split', 'aof', 1000, 0.6): 0.806,
    ('split', 'aof', 1000, 0.9): 0.797,
    ('split', 'snapshot', 200, 0.6): 0.540,
    ('split', 'snapshot', 200, 0.9): 0.474,
    ('split', 'snapshot', 512, 0.6): 0.720,
    ('split', 'snapshot', 512, 0.9): 0.698,
    ('split', 'snapshot', 1000, 0.6): 0.803,
    ('split', 'snapshot', 1000, 0.9): 0.797,
    ('fused', 'aof', 200, 0.6): 0.803,
    ('fused', 'aof', 200, 0.9): 0.798,
    ('fused', 'aof', 512, 0.6): 0.856,
    ('fused', 'aof', 512, 0.9): 0.855,
    ('fused', 'aof', 1000, 0.6): 0.580,
    ('fused', 'aof', 1000, 0.9): 0.585,
    ('fused', 'snapshot', 200, 0.6): 0.803,
    ('fused', 'snapshot', 200, 0.9): 0.800,
    ('fused', 'snapshot', 512, 0.6): 0.856,
    ('fused', 'snapshot', 512, 0.9): 0.855,
    ('fused', 'snapshot', 1000, 0.6): 0.568,
    ('fused', 'snapshot', 1000, 0.9): 0.563,
    ('armed', 'aof', 200, 0.6): 0.770,
    ('armed', 'aof', 200, 0.9): 0.769,
    ('armed', 'aof', 512, 0.6): 0.824,
    ('armed', 'aof', 512, 0.9): 0.824,
    ('armed', 'aof', 1000, 0.6): 0.576,
    ('armed', 'aof', 1000, 0.9): 0.573,
    ('armed', 'snapshot', 200, 0.6): 0.767,
    ('armed', 'snapshot', 200, 0.9): 0.767,
    ('armed', 'snapshot', 512, 0.6): 0.824,
    ('armed', 'snapshot', 512, 0.9): 0.822,
    ('armed', 'snapshot', 1000, 0.6): 0.565,
    ('armed', 'snapshot', 1000, 0.9): 0.557,
}


def restart_keys(size, level):
    """The dataset every build restarts with: as many 8-byte keys as take `level` of the limit
    in the v1.0 layout, which is the layout a store builds under maxmemory. (Filling to a share
    of the limit in each build's own layout would hand 1.1, whose maxmemory-0 layout packs
    200-byte values 14% tighter, a larger dataset to reload.)"""
    return int(level * LIMIT / (objbytes(expected_encoding(size), 8, size) + 12))


def first_write(c, size):
    r = c.cmd('SET', 'w:000000', b'w' * size)
    return r.decode(errors='replace') if isinstance(r, bytes) else repr(r)


def run_bootload(args, mode, source, size, level, root):
    """Fill at maxmemory 0 to `level` of the limit, persist (AOF or SAVE), restart with
    --maxmemory on the command line and load. No client write until the readings are taken."""
    name = '%s-%s-%d-%d' % (mode, source, size, round(level * 100))
    directory = root / name
    data = directory / 'data'
    persist = ['--appendonly', 'yes'] if source == 'aof' else []
    with server(args, base_argv(args, mode, 1, SHARDS, data, persist), directory / 'fill'):
        c = Conn(args.port)
        try:
            n0 = restart_keys(size, level)
            b0 = burst(c, 'e:%06d', size, n0, LIMIT, [])
            assert b0['ok'] == n0, ('fill refused', b0)
            if source == 'snapshot':
                c.must('SAVE')
            before = settled(c)
        finally:
            c.close()
    load_argv = base_argv(args, mode, 1, SHARDS, data, persist + [
        '--maxmemory', str(LIMIT), '--maxmemory-policy', 'allkeys-lru'], fresh=False)
    with server(args, load_argv, directory / 'load'):
        c = Conn(args.port)
        try:
            after = settled(c, timeout=5.0)
            counts, listed = census(c)
            obj = sum(n * objbytes(e, 8, size) for e, n in counts.items() if e in ('embstr', 'raw'))
            reply = first_write(c, size)
            cell = dict(mode=mode, atomic=1, key='k8', size=size, policy='allkeys-lru',
                        by='bootload', shards=SHARDS, limit=LIMIT)
            n = burst_count(LIMIT, size)
            burst_after = measure_phase(c, cell, 'x:%06d', n, LIMIT, SHARDS)
        finally:
            c.close()
    return dict(name=name, mode=mode, source=source, size=size, level=level, before=before,
                after=after, census=counts, listed=listed, clock_at_boot=after['dataset'] - obj,
                first_write=reply, burst=burst_after, n=n)


def section_bootload(args):
    root = args.output / 'bootload'
    rows, failed, results = [], 0, []
    for mode in [m for m in args.modes if m in ('split', 'fused', 'armed')]:
        for source in ('aof', 'snapshot'):
            for size in [s for s in RESTART_SIZES if not args.sizes or s in args.sizes]:
                for level in RESTART_LEVELS:
                    try:
                        r = run_bootload(args, mode, source, size, level, root)
                    except Exception as exc:
                        rows.append('  %-26s ERROR %r' % ('%s-%s-%d-%d' % (
                            mode, source, size, round(level * 100)), exc))
                        failed += 1
                        continue
                    results.append(r)
                    b, a, p = r['before'], r['after'], r['burst']
                    ref = V10_BOOT.get((mode, source, size, level))
                    checks = [
                        ('no loss at restart', a['keys'] >= RESTART_KEEP[level] * b['keys'],
                         'keys %d before, %d after (evicted_keys %d); used_memory %d before '
                         '(%.2f of the limit), %d after (%.2f), clock at boot %d (%.3f)' % (
                             b['keys'], a['keys'], a['evicted'], b['used'], b['used'] / LIMIT,
                             a['used'], a['used'] / LIMIT, r['clock_at_boot'],
                             r['clock_at_boot'] / LIMIT)),
                        ('loaded layout', set(r['census']) <= {expected_encoding(size)},
                         'census %s' % r['census']),
                        ('first write', r['first_write'] == '+OK', 'reply %s' % r['first_write']),
                        ('burst refusals', p['burst']['refused'] <= C1_MAX_REFUSED * p['burst']['offered'],
                         'refused %d of %d' % (p['burst']['refused'], p['burst']['offered'])),
                        ('burst capacity', ref is not None and p['retained'] >= C2_FACTOR * ref,
                         'retained %.3f (floor %.3f = %.2f x v1.0 after the same restart %.3f), '
                         'keys %d, clock %.3f' % (p['retained'], C2_FACTOR * ref if ref else -1,
                                                  C2_FACTOR, ref if ref else -1, p['keys'],
                                                  p['clock_share'])),
                    ]
                    for case, ok, detail in checks:
                        rows.append('  %-26s %-18s %-4s %s' % (r['name'], case, 'ok' if ok else 'FAIL',
                                                                detail))
                        failed += not ok
    (args.output / 'bootload.json').write_text(json.dumps(results, indent=1) + '\n')
    print('\n'.join(rows))
    print('bootload: %d failed' % failed)
    return failed == 0 and bool(results)


# ---- C2: CONFIG SET maxmemory on a server populated without a limit ---------------------------
ENABLE_SIZES = (200, 512, 1000)
ENABLE_FACTORS = (1.5, 2.0)    # the limit, as a multiple of used_memory at the moment it is set
# Keys the enable must keep. v1.0 (two runs, 18 enables per factor) keeps every key at 2x (its
# clock is at most 0.65 x the data) and at least 0.883 at 1.5x (split, 200 B): 2x keeps all,
# 1.5x keeps 0.9 x 0.883.
ENABLE_KEEP = {1.5: 0.79, 2.0: 1.0}
ENABLE_DATA = 2_000_000        # bytes of values written before the limit exists
ENABLE_WRITES = 1000


def run_enable(args, mode, size, factor, root):
    name = '%s-%d-x%.1f' % (mode, size, factor)
    directory = root / name
    with server(args, base_argv(args, mode, 1, SHARDS, directory / 'data'), directory):
        c = Conn(args.port)
        try:
            n = ENABLE_DATA // (size + 64)
            b = burst(c, 'e:%06d', size, n, LIMIT, [])
            assert b['ok'] == n, b
            before = settled(c)
            counts0, _ = census(c)
            limit = int(factor * before['used'])
            c.must('CONFIG', 'SET', 'maxmemory-policy', 'allkeys-lru')
            c.must('CONFIG', 'SET', 'maxmemory', str(limit))
            after = settled(c, timeout=5.0)
            counts1, _ = census(c)
            obj = sum(k * objbytes(e, 8, size) for e, k in counts1.items() if e in ('embstr', 'raw'))
            reply = first_write(c, size)
            writes = burst(c, 'x:%06d', size, ENABLE_WRITES, limit, [])
            end = settled(c)
        finally:
            c.close()
    return dict(name=name, mode=mode, size=size, factor=factor, limit=limit, before=before,
                census_before=counts0, after=after, census_after=counts1,
                clock=after['dataset'] - obj, first_write=reply, writes=writes, end=end)


def section_enable(args):
    root = args.output / 'enable'
    rows, failed, results = [], 0, []
    for mode in [m for m in args.modes if m in ('split', 'fused', 'armed')]:
        for size in [s for s in ENABLE_SIZES if not args.sizes or s in args.sizes]:
            for factor in ENABLE_FACTORS:
                try:
                    r = run_enable(args, mode, size, factor, root)
                except Exception as exc:
                    rows.append('  %-18s ERROR %r' % ('%s-%d-x%.1f' % (mode, size, factor), exc))
                    failed += 1
                    continue
                results.append(r)
                b, a, w = r['before'], r['after'], r['writes']
                checks = [
                    ('no loss at enable', a['keys'] >= ENABLE_KEEP[factor] * b['keys'],
                     'keys %d before, %d after (evicted_keys %d); used_memory %d before, %d after '
                     'vs limit %d; clock %d (%.2f x the data); census %s -> %s' % (
                         b['keys'], a['keys'], a['evicted'], b['used'], a['used'], r['limit'],
                         r['clock'], r['clock'] / max(1, b['dataset']), r['census_before'],
                         r['census_after'])),
                    ('first write', r['first_write'] == '+OK', 'reply %s' % r['first_write']),
                    ('writes refused', w['refused'] <= C1_MAX_REFUSED * w['offered'],
                     'refused %d of %d; keys %d at the end' % (w['refused'], w['offered'],
                                                              r['end']['keys'])),
                ]
                for case, ok, detail in checks:
                    rows.append('  %-18s %-18s %-4s %s' % (r['name'], case, 'ok' if ok else 'FAIL',
                                                            detail))
                    failed += not ok
    (args.output / 'enable.json').write_text(json.dumps(results, indent=1) + '\n')
    print('\n'.join(rows))
    print('enable: %d failed' % failed)
    return failed == 0 and bool(results)


# ---- the limit enabled at runtime on a populated store (task 7a): report only -----------------
RUNTIME_KEYS = {100: 20000, 1000: 5000}


def run_runtime(args, mode, size, factor, root):
    name = '%s-%d-x%d' % (mode, size, factor)
    directory = root / name
    argv = base_argv(args, mode, 1, SHARDS, directory / 'data')
    k = RUNTIME_KEYS[size]
    with server(args, argv, directory):
        c = Conn(args.port)
        try:
            b = burst(c, 'e:%06d', size, k, LIMIT, [])
            assert b['ok'] == k, b
            filled = settled(c)
            counts0, _ = census(c)
            limit = factor * filled['dataset']
            c.must('CONFIG', 'SET', 'maxmemory-policy', 'allkeys-lru')
            c.must('CONFIG', 'SET', 'maxmemory', str(limit))
            enabled = settled(c)
            # Keys may already be evicted here, so the clock is the dataset minus the census.
            counts1, _ = census(c)
            enabled['census'] = counts1
            enabled['clock'] = enabled['dataset'] - sum(
                n * objbytes(e, 8, size) for e, n in counts1.items() if e in ('embstr', 'raw'))
            cell = dict(mode=mode, atomic=1, key='k8', size=size, policy='allkeys-lru',
                        by='runtime', shards=SHARDS, limit=limit)
            n = burst_count(limit, size)
            after = measure_phase(c, cell, 'x:%06d', n, limit, SHARDS)
        finally:
            c.close()
    return dict(name=name, mode=mode, size=size, factor=factor, filled=filled, census=counts0,
                limit=limit, enabled=enabled, clock_at_enable=enabled['clock'], after=after, n=n)


def section_runtime(args):
    root = args.output / 'runtime'
    results, rows = [], []
    for mode in [m for m in args.modes if m in ('split', 'fused', 'armed')]:
        for size in (100, 1000):
            for factor in (2, 8):
                try:
                    r = run_runtime(args, mode, size, factor, root)
                except Exception as exc:
                    rows.append('  %-18s ERROR %r' % ('%s-%d-x%d' % (mode, size, factor), exc))
                    continue
                results.append(r)
                a = r['after']
                rows.append('  %-18s filled %6d keys dataset %8d census %s | limit %9d: clock at '
                            'enable %8d (%.3f of the limit, %.2f x the dataset), keys left %6d | '
                            'burst %d: refused %d, keys peak %d end %d, retained %.3f, clock %.3f, '
                            'census %s' % (
                                r['name'], r['filled']['keys'], r['filled']['dataset'], r['census'],
                                r['limit'], r['clock_at_enable'], r['clock_at_enable'] / r['limit'],
                                r['clock_at_enable'] / r['filled']['dataset'],
                                r['enabled']['keys'], r['n'], a['burst']['refused'], a['peak'],
                                a['keys'], a['retained'], a['clock_share'], a['census']))
    (args.output / 'runtime.json').write_text(json.dumps(results, indent=1) + '\n')
    print('\n'.join(rows))
    return bool(results)


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('--binary', required=True)
    p.add_argument('--cores', required=True, help='server CPUs (the client inherits its own)')
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--ratio', default='6:2')
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--section', default='capacity',
                   choices=('capacity', 'paths', 'bootload', 'enable', 'runtime'))
    p.add_argument('--modes', nargs='+', default=['split', 'fused', 'armed', 'fused64'])
    p.add_argument('--atomics', nargs='+', type=int, default=[0, 1])
    p.add_argument('--keys', nargs='+', default=['k8', 'k20'], choices=sorted(KEYS))
    p.add_argument('--sizes', nargs='+', type=int)
    p.add_argument('--policies', nargs='+')
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    passed = {'capacity': section_capacity, 'paths': section_paths, 'bootload': section_bootload,
              'enable': section_enable, 'runtime': section_runtime}[args.section](args)
    print('evict_capacity %s: %s' % (args.section, 'PASS' if passed else 'FAIL'))
    return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
