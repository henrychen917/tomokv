#!/usr/bin/env python3
"""Live litmus campaign for the strict executable, with default-mode controls.

Every row is a free-running RESP workload with its own oracle. Writers pipeline
their writes; readers that "wait" send the next command only after the previous
reply arrived. Each check (one reader observation, one round key-tuple, one
post-hoc pair) is one iteration. FORBID rows must show zero forbidden outcomes in
strict mode; their default-mode controls must show the outcome wherever default
allows it. ALLOW rows must occur in strict where the configuration can reach them.

Slow owners: EVAL_RO busy scripts keep the owners of the earlier-written keys
busy, so a pipeline's earlier write lags its later write in default mode. MVCC
rows write their earlier key through a multi-owner MSET while DEBUG
ATOMIC-COMMIT-DELAY rivals keep the committed prefix behind the drawn tickets.
Servers: LC_ALL=C, CPU-pinned, stopped by their owned PID.
"""
import argparse
import array
import json
import multiprocessing as mp
import os
from pathlib import Path
import random
import subprocess
import sys
import time
import traceback
import _lib
from strict_boot import launch

ROOT = Path(__file__).resolve().parents[1]
ENC = _lib.encode
BUSY = 'local t=0 for i=1,tonumber(ARGV[1]) do t=t+i end return t'


def conn(port):
    """Keep one of 1-4 fresh connections, so IO-thread placement (and therefore the order
    in which an owner drains its per-producer lanes) varies between workers and bursts."""
    spare = [_lib.Conn('127.0.0.1', port, timeout=30) for _ in range(random.randint(0, 3))]
    c = _lib.Conn('127.0.0.1', port, timeout=30)
    spare.append(c); random.shuffle(spare); keep = spare.pop()
    for x in spare: x.close()
    return keep


def rd(c):
    v = c.read()
    if isinstance(v, Exception): raise v
    return v


def num(v):
    return 0 if v is None else int(v)


# ---------------------------------------------------------------- geometry
def owner_pools(c, tag, per_owner=48):
    """{owner: [keys]} for fresh keys of this tag (DEBUG SHARDS placement)."""
    pools = {}
    for batch in range(64):
        keys = [f'{tag}:{batch}:{i}' for i in range(512)]
        for key, (_, owner) in zip(keys, _lib.shards_of(c, keys)):
            pools.setdefault(owner, []).append(key)
        if len(pools) >= 2 and all(len(v) >= per_owner for v in pools.values()): break
    owners = sorted(pools)
    assert len(owners) >= 4, ('NOT-ARMED: need four owners', owners)
    return {o: pools[o] for o in owners}


class Keys:
    """Slow owners hold the earlier-written keys; the rest are fast."""
    def __init__(self, c, tag):
        self.pools = owner_pools(c, tag)
        owners = list(self.pools)
        self.slow = owners[:max(1, len(owners) // 4)]
        self.fast = owners[len(self.slow):]
        self.used = {o: 0 for o in owners}

    def take(self, slow, i):
        group = self.slow if slow else self.fast
        o = group[i % len(group)]
        k = self.pools[o][self.used[o]]; self.used[o] += 1
        return k

    def tuples(self, n, width=2, slow_first=True):
        out = []
        for i in range(n):
            row = [self.take(slow_first, i)]
            for j in range(1, width): row.append(self.take(False, i * width + j))
            out.append(row)
        return out

    def slow_anchor(self):
        return [self.pools[o][-1] for o in self.slow]

    def fast_anchor(self, n):
        return [self.pools[self.fast[i % len(self.fast)]][-1 - i // len(self.fast) - 1] for i in range(n)]


# ---------------------------------------------------------------- workers
def first_write(row, g, mvcc):
    """Earlier write of a pipeline: in place, or versioned through a multi-owner MSET."""
    return ENC('MSET', row[0], g, row[-1], g) if mvcc else ENC('SET', row[0], g)


def skew_worker(stop, port, keys, n):
    c = conn(port); count = 0; frame = b''.join(ENC('EVAL_RO', BUSY, 1, k, n) for k in keys)
    try:
        while not stop.is_set():
            c.raw(frame)
            for _ in keys: rd(c)
            count += 1
        return dict(skew_rounds=count)
    finally: c.close()


def rival_worker(stop, port, k1, k2):
    c = conn(port); n = 0
    try:
        while not stop.is_set():
            n += 1
            c.raw(ENC('MULTI') + ENC('SET', k1, n) + ENC('SET', k2, n) + ENC('EXEC'))
            for _ in range(4): c.read()
        return dict(rival_rounds=n)
    finally: c.close()


def pair_writer(stop, port, groups, depth, mvcc, second='SET', b_shift=0):
    """Pipelines first(a)=g ; SET b g for `depth` groups per frame."""
    c = conn(port); g = 0; writes = 0
    try:
        while not stop.is_set():
            g += 1; parts = []
            for row in groups[:depth] if depth < len(groups) else groups:
                parts.append(first_write(row, g, mvcc))
                parts.append(ENC('SET', row[1], g << b_shift if b_shift else g))
            c.raw(b''.join(parts))
            for _ in parts: rd(c)
            writes += len(parts)
            random.shuffle(groups)
        return dict(writes=writes)
    finally: c.close()


def mp_reader(stop, port, groups, how, seed):
    """how: wait | xconn | piped | mget. Hit when b is newer than a."""
    c = conn(port); c2 = conn(port) if how == 'xconn' else c
    rnd = random.Random(seed); checks = armed = hits = 0; ex = []
    try:
        while not stop.is_set():
            a, b = groups[rnd.randrange(len(groups))][:2]
            if how == 'mget':
                vb, va = map(num, c.must('MGET', b, a))
            elif how == 'piped':
                c.raw(ENC('GET', b) + ENC('GET', a)); vb = num(rd(c)); va = num(rd(c))
            else:
                vb = num(c.must('GET', b)); va = num(c2.must('GET', a))
            checks += 1; armed += vb > 0
            if vb > va:
                hits += 1
                if len(ex) < 4: ex.append(dict(a=a, b=b, va=va, vb=vb))
        return dict(checks=checks, armed=armed, hits=hits, examples=ex)
    finally:
        c.close()
        if c2 is not c: c2.close()


def relay_worker(stop, port, groups, src, dst, rmw):
    """Reads src ⇒ writes the observed value to dst (WRC/ISA2 middle pipeline)."""
    c = conn(port); n = 0
    try:
        while not stop.is_set():
            for row in groups:
                v = num(c.must('INCRBY', row[src], 0)) if rmw else num(c.must('GET', row[src]))
                c.must('SET', row[dst], v); n += 1
                if stop.is_set(): break
        return dict(relays=n)
    finally: c.close()


def relay_reader(stop, port, groups, last, earlier, seed):
    """GET last ⇒ GET earlier; hit when earlier < relayed value."""
    c = conn(port); rnd = random.Random(seed); checks = armed = hits = 0; ex = []
    try:
        while not stop.is_set():
            row = groups[rnd.randrange(len(groups))]
            v = num(c.must('GET', row[last])); e = num(c.must('GET', row[earlier]))
            checks += 1; armed += v > 0
            if e < v:
                hits += 1
                if len(ex) < 4: ex.append(dict(row=row, relayed=v, earlier=e))
        return dict(checks=checks, armed=armed, hits=hits, examples=ex)
    finally: c.close()


def single_writer(stop, port, groups, mvcc, depth=16):
    c = conn(port); g = 0; writes = 0
    try:
        while not stop.is_set():
            g += 1; parts = [first_write(row, g, mvcc) for row in groups[:depth]]
            c.raw(b''.join(parts))
            for _ in parts: rd(c)
            writes += len(parts); random.shuffle(groups)
        return dict(writes=writes)
    finally: c.close()


def handoff_writer(stop, port, rows, shared, mvcc):
    """Writes ⇒ OK ⇒ publishes the acknowledged generation out of band."""
    c = conn(port); g = 0
    try:
        while not stop.is_set():
            g += 1
            for i, row in enumerate(rows):
                c.raw(first_write(row, g, mvcc)); rd(c); shared[i] = g
        return dict(writes=g * len(rows))
    finally: c.close()


def handoff_reader(stop, port, rows, shared, seed):
    c = conn(port); rnd = random.Random(seed); checks = armed = hits = 0; ex = []
    try:
        while not stop.is_set():
            i = rnd.randrange(len(rows)); told = shared[i]
            v = num(c.must('GET', rows[i][0]))
            checks += 1; armed += told > 0
            if v < told:
                hits += 1
                if len(ex) < 4: ex.append(dict(key=rows[i][0], acknowledged=told, read=v))
        return dict(checks=checks, armed=armed, hits=hits, examples=ex)
    finally: c.close()


def ryow_worker(stop, port, rows, mvcc, how):
    """xconn: SET on c1 ⇒ GET on c2. same: SET; GET pipelined on one connection."""
    c = conn(port); c2 = conn(port) if how == 'xconn' else c; g = 0; checks = hits = 0; ex = []
    try:
        while not stop.is_set():
            g += 1
            for row in rows:
                if how == 'same':
                    c.raw(first_write(row, g, mvcc) + ENC('GET', row[0])); rd(c); v = num(rd(c))
                else:
                    c.raw(first_write(row, g, mvcc)); rd(c); v = num(c2.must('GET', row[0]))
                checks += 1
                if v < g:
                    hits += 1
                    if len(ex) < 4: ex.append(dict(key=row[0], wrote=g, read=v))
        return dict(checks=checks, armed=checks, hits=hits, examples=ex)
    finally:
        c.close()
        if c2 is not c: c2.close()


def corr_reader(stop, port, rows, seed):
    c1 = conn(port); c2 = conn(port); rnd = random.Random(seed); checks = armed = hits = 0; ex = []
    try:
        while not stop.is_set():
            k = rows[rnd.randrange(len(rows))][0]
            v1 = num(c1.must('GET', k)); v2 = num(c2.must('GET', k))
            checks += 1; armed += v1 > 0
            if v2 < v1:
                hits += 1
                if len(ex) < 4: ex.append(dict(key=k, first=v1, second=v2))
        return dict(checks=checks, armed=armed, hits=hits, examples=ex)
    finally: c1.close(); c2.close()


def incr_reveal_reader(stop, port, groups, seed):
    c = conn(port); rnd = random.Random(seed); checks = armed = hits = 0; ex = []
    try:
        while not stop.is_set():
            a, b = groups[rnd.randrange(len(groups))][:2]
            g = num(c.must('INCR', b)) >> 20; va = num(c.must('GET', a))
            checks += 1; armed += g > 0
            if va < g:
                hits += 1
                if len(ex) < 4: ex.append(dict(a=a, revealed=g, va=va))
        return dict(checks=checks, armed=armed, hits=hits, examples=ex)
    finally: c.close()


def mset_writer(stop, port, rows, depth=8):
    c = conn(port); g = 0; writes = 0
    try:
        while not stop.is_set():
            g += 1; parts = [ENC('MSET', r[0], g, r[1], g) for r in rows[:depth]]
            c.raw(b''.join(parts))
            for _ in parts: rd(c)
            writes += len(parts); random.shuffle(rows)
        return dict(writes=writes)
    finally: c.close()


def torn_reader(stop, port, rows, seed):
    c = conn(port); rnd = random.Random(seed); checks = armed = hits = 0; ex = []
    try:
        while not stop.is_set():
            r = rows[rnd.randrange(len(rows))]
            va, vb = map(num, c.must('MGET', r[0], r[1]))
            checks += 1; armed += va > 0 or vb > 0
            if va != vb:
                hits += 1
                if len(ex) < 4: ex.append(dict(keys=r[:2], values=[va, vb]))
        return dict(checks=checks, armed=armed, hits=hits, examples=ex)
    finally: c.close()


def gap_owner(stop, port, rows):
    """P0: MGET(a,b); SET a=g. Hit when b already carries a value >= g."""
    c = conn(port); g = 0; checks = armed = hits = 0; ex = []
    try:
        while not stop.is_set():
            g += 1
            for a, b in (r[:2] for r in rows):
                c.raw(ENC('MGET', a, b) + ENC('SET', a, g)); va, vb = map(num, rd(c)); rd(c)
                checks += 1; armed += vb > 0
                if vb >= g:
                    hits += 1
                    if len(ex) < 4: ex.append(dict(iteration=g, va=va, vb=vb))
        return dict(checks=checks, armed=armed, hits=hits, examples=ex, writes=checks)
    finally: c.close()


def gap_relay(stop, port, rows):
    c = conn(port); n = 0
    try:
        while not stop.is_set():
            for a, b in (r[:2] for r in rows):
                v = num(c.must('GET', a)); c.must('SET', b, v); n += 1
        return dict(relays=n)
    finally: c.close()


def retry_corr_reader(stop, port, rows, seed):
    """MGET a b ; GET a pipelined: the queued GET must not return an older a."""
    c = conn(port); rnd = random.Random(seed); checks = armed = hits = 0; ex = []
    try:
        while not stop.is_set():
            r = rows[rnd.randrange(len(rows))]
            c.raw(ENC('MGET', r[0], r[1]) + ENC('GET', r[0]))
            m = num(rd(c)[0]); v = num(rd(c))
            checks += 1; armed += m > 0
            if v < m:
                hits += 1
                if len(ex) < 4: ex.append(dict(key=r[0], mget=m, get=v))
        return dict(checks=checks, armed=armed, hits=hits, examples=ex)
    finally: c.close()


def log_worker(stop, port, mine, other, mvcc, shape, other2=None, tag=None):
    """Logged loops for SB/LB/IRIW. shape: sbwait | sbpipe | lbpipe | iriwW | iriwR.
    Returns the observed value per iteration (index = own generation - 1)."""
    c = conn(port); g = 0; log = array.array('q')
    try:
        while not stop.is_set():
            g += 1
            if shape == 'sbwait':
                c.raw(first_write([mine, other2], g, mvcc)); rd(c); log.append(num(c.must('GET', other)))
            elif shape == 'sbpipe':
                c.raw(first_write([mine, other2], g, mvcc) + ENC('GET', other)); rd(c); log.append(num(rd(c)))
            elif shape == 'lbpipe':
                c.raw(ENC('GET', other) + first_write([mine, other2], g, mvcc)); log.append(num(rd(c))); rd(c)
            elif shape == 'iriwW':
                c.raw(first_write([mine, other2], g, mvcc)); rd(c)
            else:
                x = num(c.must('GET', mine)); y = num(c.must('GET', other)); log.append(x); log.append(y)
        return dict(log=log.tobytes(), writes=g, tag=tag)
    finally: c.close()


def round_worker(stop, port, role, rows, barrier, shared, kind, deadline):
    """Round kernels for blind co: 2+2W, INCR-2+2W, R, S, MP+overwrite.
    Rows are (x, y) or (a, b); every round r writes values tagged with r. The later
    pipelines work in chunks with staggered delays, so different chunks of one round
    sample different phases of the first pipeline's (possibly gated) writes."""
    c = conn(port); r = 0; checks = armed = hits = 0; ex = []
    K = len(rows); CH = 6
    chunks = [list(range(i, min(K, i + CH))) for i in range(0, K, CH)]
    def pipe(cmds):
        c.raw(b''.join(cmds)); return [rd(c) for _ in cmds]
    def stagger(j, base):
        time.sleep(j * base + random.random() * base)
    try:
        while True:
            idx = barrier.wait(timeout=60)
            if idx == 0: shared['stop'].value = int(time.monotonic() >= deadline or stop.is_set())
            barrier.wait(timeout=60)
            if shared['stop'].value: break
            r += 1; A = f'{r}:A'.encode(); B = f'{r}:B'.encode(); O = f'{r}:O'.encode()
            mine = [None] * K
            if kind == '2+2W':
                if role == 0: pipe([ENC('SET', x, A) for x, y in rows] + [ENC('SET', y, A) for x, y in rows])
                else:
                    time.sleep(random.random() * 3e-4)
                    pipe([ENC('SET', y, B) for x, y in rows] + [ENC('SET', x, B) for x, y in rows])
            elif kind == 'INCR-2+2W':
                if role == 0:
                    rep = pipe([ENC('INCR', x) for x, y in rows] + [ENC('INCR', y) for x, y in rows])
                    mine = [v == 2 * r for v in rep[:K]]
                else:
                    time.sleep(random.random() * 3e-4)
                    rep = pipe([ENC('INCR', y) for x, y in rows] + [ENC('INCR', x) for x, y in rows])
                    for i, v in enumerate(rep[:K]): shared['bits'][i] = int(v == 2 * r)
            elif kind in ('R', 'S'):
                if role == 0: pipe([ENC('SET', x, A) for x, y in rows] + [ENC('SET', y, A) for x, y in rows])
                else:
                    for j, ch in enumerate(chunks):
                        stagger(j, 1e-4)
                        if kind == 'R':
                            pipe([ENC('SET', rows[i][1], B) for i in ch])
                            for i, v in zip(ch, pipe([ENC('GET', rows[i][0]) for i in ch])): mine[i] = v
                        else:
                            for i, v in zip(ch, pipe([ENC('GET', rows[i][1]) for i in ch])): mine[i] = v == A
                            pipe([ENC('SET', rows[i][0], B) for i in ch])
            elif kind == 'MP+overwrite':
                if role == 0: pipe([ENC('SET', a, A) for a, b in rows] + [ENC('SET', b, A) for a, b in rows])
                elif role == 1:
                    for j, ch in enumerate(chunks):
                        stagger(j, 1e-4); pipe([ENC('SET', rows[i][1], O) for i in ch])
                else:
                    for j, ch in enumerate(chunks):
                        stagger(j, 1.2e-4)
                        vb = pipe([ENC('GET', rows[i][1]) for i in ch]); va = pipe([ENC('GET', rows[i][0]) for i in ch])
                        for i, x, y in zip(ch, vb, va): mine[i] = (x, y)
            barrier.wait(timeout=60)
            # Quiescent: every write of round r has been acknowledged.
            if kind == '2+2W' and role == 0:
                fin = pipe([ENC('GET', x) for x, y in rows] + [ENC('GET', y) for x, y in rows])
                for i in range(K):
                    checks += 1; bad = fin[i] == A and fin[K + i] == B; hits += bad; armed += 1
                    if bad and len(ex) < 4: ex.append(dict(round=r, x=fin[i], y=fin[K + i]))
            elif kind == 'INCR-2+2W' and role == 0:
                for i in range(K):
                    checks += 1; armed += 1; bad = bool(mine[i] and shared['bits'][i]); hits += bad
                    if bad and len(ex) < 4: ex.append(dict(round=r, pair=i))
            elif kind == 'R' and role == 1:
                fy = pipe([ENC('GET', y) for x, y in rows])
                for i in range(K):
                    checks += 1; co = fy[i] == B; armed += co
                    bad = co and mine[i] != A; hits += bad
                    if bad and len(ex) < 4: ex.append(dict(round=r, x_read=mine[i]))
            elif kind == 'S' and role == 1:
                fx = pipe([ENC('GET', x) for x, y in rows])
                for i in range(K):
                    checks += 1; armed += bool(mine[i]); bad = bool(mine[i]) and fx[i] == A; hits += bad
                    if bad and len(ex) < 4: ex.append(dict(round=r, final_x=fx[i]))
            elif kind == 'MP+overwrite' and role == 2:
                fb = pipe([ENC('GET', b) for a, b in rows])
                for i in range(K):
                    checks += 1; ok = fb[i] == O and mine[i][0] == O; armed += ok
                    bad = ok and mine[i][1] != A; hits += bad
                    if bad and len(ex) < 4: ex.append(dict(round=r, a_read=mine[i][1]))
            barrier.wait(timeout=60)   # INCR bits are reused only after role 0 consumed them
        return dict(checks=checks, armed=armed, hits=hits, examples=ex, rounds=r)
    finally: c.close()


def child(fn, args, q, stop):
    random.seed(os.getpid() ^ time.time_ns())   # forked children must not share one PRNG stream
    try: q.put(fn(stop, *args))
    except BaseException: q.put(dict(error=traceback.format_exc())); stop.set()


def run_workers(jobs, seconds):
    stop = mp.Event(); q = mp.Queue()
    procs = [mp.Process(target=child, args=(fn, args, q, stop)) for fn, args in jobs]
    rows = []
    try:
        for p in procs: p.start()
        stop.wait(seconds); stop.set()
        for _ in procs: rows.append(q.get(timeout=60))
        for p in procs:
            p.join(timeout=10)
    finally:
        stop.set()
        for p in procs:
            if p.is_alive(): p.terminate(); p.join(5)
    errors = [r['error'] for r in rows if 'error' in r]
    assert not errors, '\n'.join(errors)
    return rows


def run_rounds(port, kind, groups, roles, seconds):
    """Independent round groups (own barrier, connections and keys), each autonomous:
    the barrier's index-0 party decides the deadline for every party of its group."""
    stop = mp.Event(); q = mp.Queue(); procs = []
    deadline = time.monotonic() + seconds
    for rows in groups:
        barrier = mp.Barrier(roles)
        shared = dict(stop=mp.Value('b', 0, lock=False), bits=mp.Array('b', len(rows), lock=False))
        procs += [mp.Process(target=child, args=(round_worker, (port, role, rows, barrier, shared, kind, deadline), q, stop))
                  for role in range(roles)]
    for p in procs: p.start()
    out = [q.get(timeout=seconds + 120) for _ in procs]
    for p in procs:
        p.join(10)
        if p.is_alive(): p.terminate(); p.join(5)
    errors = [r['error'] for r in out if 'error' in r]
    assert not errors, '\n'.join(errors)
    return out


# ---------------------------------------------------------------- post-hoc oracles
def sb_hits(r0, r1):
    """SB cycle: exists i with r0[i] < j and r1[j-1] < i+1 for j = r0[i]+1 (r1 monotone)."""
    hits = armed = 0; ex = []
    for i, seen in enumerate(r0):
        j = seen + 1                     # the first write of P1 that P0's read missed
        if j - 1 < len(r1):
            armed += 1
            if r1[j - 1] < i + 1:
                hits += 1
                if len(ex) < 4: ex.append(dict(p0_iter=i + 1, p0_read=seen, p1_iter=j, p1_read=r1[j - 1]))
    return hits, armed, ex


def lb_hits(r0, r1):
    """LB cycle: P0's read in iteration i saw P1's write j = r0[i], whose read r1[j-1] >= i+1."""
    hits = armed = 0; ex = []
    for i, j in enumerate(r0):
        if 1 <= j <= len(r1):
            armed += 1
            if r1[j - 1] >= i + 1:
                hits += 1
                if len(ex) < 4: ex.append(dict(p0_iter=i + 1, p0_read=j, p1_read=r1[j - 1]))
    return hits, armed, ex


def iriw_hits(p2, p3):
    """p2: (x, y) pairs from GET x ⇒ GET y; p3: (y, x) pairs. Cycle: x2 > x3 and y3 > y2."""
    import bisect
    hits = 0; ex = []
    obs = sorted((x, y) for y, x in p3)  # P3 observations ordered by their x read
    d = [x for x, _ in obs]
    cmax = []; best = -1
    for _, y in obs: best = max(best, y); cmax.append(best)
    for x2, y2 in p2:
        m = bisect.bisect_left(d, x2)      # P3 observations whose x read is older than x2
        if m and cmax[m - 1] > y2:
            hits += 1
            if len(ex) < 4: ex.append(dict(p2=(x2, y2), p3_y=cmax[m - 1]))
    return hits, len(p2), ex


def unpack(b):
    a = array.array('q'); a.frombytes(b); return a


# ---------------------------------------------------------------- rows
# name: (kind, default expectation, mvcc, runner)
#   default expectation: 'control' = default must show the outcome; 'forbid' = default also
#   forbids it (no control); 'allow' = ALLOW row (strict must reach it where reachable).
ROWS = {}


def row(name, kind, default, mvcc=False):
    def deco(fn):
        ROWS[name] = dict(kind=kind, default=default, mvcc=mvcc, fn=fn); return fn
    return deco


def skew_jobs(port, keys, n=2):
    return [(skew_worker, (port, keys.slow_anchor(), 6000)) for _ in range(n)]


def rival_jobs(port, keys, n=2):
    anchor = keys.fast_anchor(2 * n)
    return [(rival_worker, (port, anchor[2 * i], anchor[2 * i + 1])) for i in range(n)]


def common(port, keys, mvcc):
    return skew_jobs(port, keys) + (rival_jobs(port, keys) if mvcc else [])


def mp_family(how, mvcc=False, b_versioned=False):
    def run(port, keys, seconds):
        groups = keys.tuples(48, 3)
        if b_versioned:      # MODEL-4: the first-read key b is versioned, a stays in place
            groups = [[r[1], r[0], r[2]] for r in groups]
        jobs = common(port, keys, mvcc or b_versioned)
        for w in range(4):
            mine = groups[w::4]
            jobs.append((bversion_writer if b_versioned else pair_writer,
                         (port, mine, 12, mvcc) if not b_versioned else (port, mine, 12)))
        jobs += [(mp_reader, (port, groups, how, 100 + i)) for i in range(12)]
        return merge(run_workers(jobs, seconds))
    return run


def bversion_writer(stop, port, groups, depth):
    """SET a g ; MSET b g b' g: the later write b is versioned (MODEL-4 MP-pipelined-MVCC-b)."""
    c = conn(port); g = 0; writes = 0
    try:
        while not stop.is_set():
            g += 1; parts = []
            for row in groups[:depth]:
                parts += [ENC('SET', row[0], g), ENC('MSET', row[1], g, row[2], g)]
            c.raw(b''.join(parts))
            for _ in parts: rd(c)
            writes += len(parts); random.shuffle(groups)
        return dict(writes=writes)
    finally: c.close()


def merge(rows):
    out = dict(iterations=0, armed=0, hits=0, examples=[], writes=0)
    for r in rows:
        out['iterations'] += r.get('checks', 0); out['armed'] += r.get('armed', 0)
        out['hits'] += r.get('hits', 0); out['writes'] += r.get('writes', 0) + r.get('relays', 0)
        out['examples'] += r.get('examples', [])
        for k in ('skew_rounds', 'rival_rounds'):
            if k in r: out[k] = out.get(k, 0) + r[k]
    out['examples'] = out['examples'][:4]
    return out


row('MP', 'FORBID', 'control')(mp_family('wait'))
row('MP-xconn', 'FORBID', 'control')(mp_family('xconn'))
row('MP-MVCC', 'FORBID', 'control', True)(mp_family('wait', mvcc=True))
row('MGET-b-a', 'FORBID', 'control')(mp_family('mget'))
row('MGET-b-a-MVCC', 'FORBID', 'control', True)(mp_family('mget', mvcc=True))
row('MP-pipelined', 'ALLOW', 'allow')(mp_family('piped'))
row('MP-pipelined-MVCC-b', 'ALLOW', 'allow', True)(mp_family('piped', b_versioned=True))


def relay_family(isa2, rmw=False, versioned=False):
    def run(port, keys, seconds):
        groups = keys.tuples(32, 4)   # x (slow), y, z, x' (mvcc partner)
        mvcc = rmw or versioned
        jobs = common(port, keys, mvcc)
        if isa2:
            jobs += [(pair_writer, (port, groups[w::2], 16, False)) for w in range(2)]
            jobs += [(relay_worker, (port, groups[w::2], 1, 2, False)) for w in range(2)]
            jobs += [(relay_reader, (port, groups, 2, 0, 200 + i)) for i in range(12)]
        else:
            wgroups = [[r[0], r[3]] for r in groups]
            jobs += [(single_writer, (port, wgroups[w::2], mvcc)) for w in range(2)]
            jobs += [(relay_worker, (port, groups[w::4], 0, 1, rmw)) for w in range(4)]
            jobs += [(relay_reader, (port, groups, 1, 0, 300 + i)) for i in range(12)]
        return merge(run_workers(jobs, seconds))
    return run


row('ISA2', 'FORBID', 'control')(relay_family(True))
row('WRC', 'FORBID', 'forbid')(relay_family(False))
row('WRC-RMW-MVCC', 'FORBID', 'control', True)(relay_family(False, rmw=True))
row('WRC-MVCC', 'FORBID', 'forbid', True)(relay_family(False, versioned=True))


def handoff_family(mvcc):
    def run(port, keys, seconds):
        rows_ = keys.tuples(16, 2)
        jobs = common(port, keys, mvcc)
        shared = [mp.Array('q', 4, lock=False) for _ in range(4)]
        for w in range(4):
            mine = rows_[w * 4:(w + 1) * 4]
            jobs.append((handoff_writer, (port, mine, shared[w], mvcc)))
            jobs += [(handoff_reader, (port, mine, shared[w], 400 + 2 * w + i)) for i in range(2)]
        return merge(run_workers(jobs, seconds))
    return run


row('out-of-band', 'FORBID', 'forbid')(handoff_family(False))
row('out-of-band-MVCC', 'FORBID', 'control', True)(handoff_family(True))


def ryow_family(how, mvcc):
    def run(port, keys, seconds):
        rows_ = keys.tuples(32, 2)
        jobs = common(port, keys, mvcc) + [(ryow_worker, (port, rows_[w::8], mvcc, how)) for w in range(8)]
        return merge(run_workers(jobs, seconds))
    return run


row('xconn-RYOW', 'FORBID', 'forbid')(ryow_family('xconn', False))
row('xconn-RYOW-MVCC', 'FORBID', 'control', True)(ryow_family('xconn', True))
row('same-conn-RYOW', 'FORBID', 'forbid')(ryow_family('same', False))
row('same-conn-RYOW-MVCC', 'FORBID', 'forbid', True)(ryow_family('same', True))


def corr_family(mvcc):
    def run(port, keys, seconds):
        rows_ = keys.tuples(16, 2)
        jobs = common(port, keys, mvcc) + [(single_writer, (port, rows_[w::2], mvcc)) for w in range(2)]
        jobs += [(corr_reader, (port, rows_, 500 + i)) for i in range(12)]
        return merge(run_workers(jobs, seconds))
    return run


row('xconn-CoRR', 'FORBID', 'forbid')(corr_family(False))
row('xconn-CoRR-MVCC', 'FORBID', 'forbid', True)(corr_family(True))


def incr_reveal(mvcc):
    def run(port, keys, seconds):
        groups = keys.tuples(32, 3)
        jobs = common(port, keys, mvcc)
        jobs += [(pair_writer, (port, groups[w::4], 8, mvcc, 'SET', 20)) for w in range(4)]
        jobs += [(incr_reveal_reader, (port, groups, 600 + i)) for i in range(12)]
        return merge(run_workers(jobs, seconds))
    return run


row('INCR-reveal', 'FORBID', 'control')(incr_reveal(False))
row('INCR-reveal-MVCC', 'FORBID', 'control', True)(incr_reveal(True))


def torn(mvcc):
    def run(port, keys, seconds):
        rows_ = keys.tuples(32, 2)
        jobs = common(port, keys, mvcc) + [(mset_writer, (port, rows_[w::4])) for w in range(4)]
        jobs += [(torn_reader, (port, rows_, 700 + i)) for i in range(12)]
        return merge(run_workers(jobs, seconds))
    return run


row('torn-MSET', 'FORBID', 'forbid')(torn(False))
row('torn-MSET-MVCC', 'FORBID', 'forbid', True)(torn(True))


@row('MGET-one-instant-gap', 'FORBID', 'control')
def gap(port, keys, seconds):
    rows_ = keys.tuples(32, 2, slow_first=False)
    rows_ = [[r[1], keys.take(True, i)] for i, r in enumerate(rows_)]   # b on a slow owner
    jobs = skew_jobs(port, keys)
    for w in range(8):
        mine = rows_[w * 4:(w + 1) * 4]
        jobs += [(gap_owner, (port, mine)), (gap_relay, (port, mine))]
    return merge(run_workers(jobs, seconds))


@row('MGET-retry-CoRR-MVCC', 'FORBID', 'forbid', True)
def retry_corr(port, keys, seconds):
    rows_ = keys.tuples(16, 3)
    jobs = common(port, keys, True) + [(single_writer, (port, rows_[w::2], True)) for w in range(2)]
    jobs += [(retry_corr_reader, (port, [[r[0], r[1]] for r in rows_], 800 + i)) for i in range(12)]
    return merge(run_workers(jobs, seconds))


def logged(shape, mvcc=False):
    """Two pipelines per key pair; SB/LB oracles are evaluated after the burst."""
    def run(port, keys, seconds):
        pairs = keys.tuples(8, 4)
        jobs = common(port, keys, mvcc)
        for n, (x, y, x2, y2) in enumerate(pairs):
            # x lives on a slow owner. SB: write own key, then read the other key.
            # LB: read the other key, then write own key.
            jobs += [(log_worker, (port, x, y, mvcc, shape, x2, f'{n}:0')),
                     (log_worker, (port, y, x, mvcc, shape, y2, f'{n}:1'))]
        res = run_workers(jobs, seconds)
        logs = {r['tag']: unpack(r['log']) for r in res if r.get('tag')}
        out = dict(iterations=0, armed=0, hits=0, examples=[], writes=sum(r.get('writes', 0) for r in res))
        oracle = sb_hits if shape.startswith('sb') else lb_hits
        for n in range(len(pairs)):
            l0, l1 = logs[f'{n}:0'], logs[f'{n}:1']
            h, a, ex = oracle(l0, l1)
            h2, a2, ex2 = oracle(l1, l0)
            out['iterations'] += len(l0) + len(l1); out['armed'] += a + a2
            out['hits'] += h + h2; out['examples'] += ex + ex2
        out['examples'] = out['examples'][:4]
        return out
    return run


row('SB-waits', 'FORBID', 'forbid')(logged('sbwait'))
row('SB-waits-MVCC', 'FORBID', 'control', True)(logged('sbwait', True))
row('SB-pipelined', 'ALLOW', 'allow')(logged('sbpipe'))
row('SB-pipelined-MVCC', 'ALLOW', 'allow', True)(logged('sbpipe', True))
row('LB-pipelined', 'ALLOW', 'allow')(logged('lbpipe'))
row('LB-pipelined-MVCC', 'ALLOW', 'allow', True)(logged('lbpipe', True))


@row('IRIW-waits', 'FORBID', 'forbid')
def iriw_row(port, keys, seconds, mvcc=False):
    quads = keys.tuples(6, 4)
    jobs = common(port, keys, mvcc)
    for n, (x, y, x2, y2) in enumerate(quads):
        jobs += [(log_worker, (port, x, None, mvcc, 'iriwW', x2)), (log_worker, (port, y, None, mvcc, 'iriwW', y2)),
                 (tagged_log, (port, x, y, f'{n}:xy')), (tagged_log, (port, y, x, f'{n}:yx'))]
    res = run_workers(jobs, seconds)
    tagged = {r['tag']: unpack(r['log']) for r in res if 'tag' in r}
    out = dict(iterations=0, armed=0, hits=0, examples=[], writes=sum(r.get('writes', 0) for r in res))
    for n in range(len(quads)):
        a, b = tagged[f'{n}:xy'], tagged[f'{n}:yx']
        p2 = list(zip(a[0::2], a[1::2])); p3 = list(zip(b[0::2], b[1::2]))
        h, it, ex = iriw_hits(p2, p3); h2, it2, ex2 = iriw_hits(p3, p2)
        out['iterations'] += it + it2; out['armed'] += it + it2; out['hits'] += h + h2
        out['examples'] += ex + ex2
    out['examples'] = out['examples'][:4]
    return out


@row('IRIW-waits-MVCC', 'FORBID', 'forbid', True)
def iriw_mvcc_row(port, keys, seconds):
    return iriw_row(port, keys, seconds, mvcc=True)


def tagged_log(stop, port, mine, other, tag):
    c = conn(port); log = array.array('q')
    try:
        while not stop.is_set():
            log.append(num(c.must('GET', mine))); log.append(num(c.must('GET', other)))
        return dict(log=log.tobytes(), tag=tag)
    finally: c.close()


def rounds_family(kind, roles):
    def run(port, keys, seconds):
        rows_ = [r[:2] for r in keys.tuples(96, 2)]
        groups = [rows_[i::3] for i in range(3)]
        if kind == 'INCR-2+2W':
            c = conn(port); c.raw(b''.join(ENC('SET', k, 0) for r in rows_ for k in r))
            for _ in range(2 * len(rows_)): rd(c)
            c.close()
        stop = mp.Event(); skew = skew_jobs(port, keys)
        q = mp.Queue(); procs = [mp.Process(target=child, args=(fn, args, q, stop)) for fn, args in skew]
        for p in procs: p.start()
        try:
            out = run_rounds(port, kind, groups, roles, seconds)
        finally:
            stop.set()
            for _ in procs: q.get(timeout=30)
            for p in procs: p.join(10)
        res = merge(out)
        res['rounds'] = max(r.get('rounds', 0) for r in out)
        return res
    return run


row('2+2W', 'FORBID', 'control')(rounds_family('2+2W', 2))
row('INCR-2+2W', 'FORBID', 'control')(rounds_family('INCR-2+2W', 2))
row('R', 'FORBID', 'control')(rounds_family('R', 2))
row('S', 'FORBID', 'control')(rounds_family('S', 2))
row('MP+overwrite', 'FORBID', 'control')(rounds_family('MP+overwrite', 3))


# ---------------------------------------------------------------- cells
def server_args(port, cfg, strict):
    return ['--port', port, '--shards', 16, '--thread-mode', '1s', '--strict-order', int(strict),
            '--atomic', 1, '--read-local', cfg['rl'], '--reorder', cfg['ro'], '--net-io', cfg['net'],
            '--key-lb', 0, '--client-lb', 0, '--save', '', '--enable-debug-command', 'yes']


def cfg_name(cfg):
    return f"rl{cfg['rl']}-ro{cfg['ro']}-{cfg['net']}"


def run_cell(a):
    cfg = dict(rl=a.read_local, ro=a.reorder, net=a.net)
    out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    names = a.rows or list(ROWS)
    results = []
    for strict in (1, 0):
        if strict not in a.modes: continue
        mode_dir = out / ('strict' if strict else 'default')
        with launch(Path(a.binary).resolve(), server_args(a.port, cfg, strict), a.cores, mode_dir, a.port) as proc:
            admin = conn(a.port)
            assert admin.must('CONFIG', 'GET', 'strict-order')[1] == str(strict).encode()
            # strict6single: one executable; the engine is selected in-process at boot.
            exe = os.path.realpath(f'/proc/{proc.pid}/exe')
            assert exe == str(Path(a.binary).resolve()), exe
            info0 = _lib.info(admin, 'server')
            assert (info0.get('tomokv_engine') == 'strict') == bool(strict), info0.get('tomokv_engine')
            for name in names:
                spec = ROWS[name]
                if spec['kind'] == 'FORBID' and strict: target, cap, stop_on_hit = a.iterations, a.cap, False
                elif spec['kind'] == 'FORBID': target, cap, stop_on_hit = (None, a.control_cap, spec['default'] == 'control')
                else: target, cap, stop_on_hit = None, a.allow_cap, True
                total = dict(iterations=0, armed=0, hits=0, examples=[], writes=0, bursts=0)
                started = time.monotonic(); burst = 0
                if spec['mvcc']: admin.must('DEBUG', 'ATOMIC-COMMIT-DELAY', a.commit_delay)
                try:
                    while True:
                        burst += 1
                        keys = Keys(admin, f'lit:{name}:{strict}:{burst}:{os.getpid()}')
                        r = spec['fn'](a.port, keys, a.burst)
                        for k in ('iterations', 'armed', 'hits', 'writes'): total[k] += r.get(k, 0)
                        total['examples'] = (total['examples'] + r.get('examples', []))[:4]
                        for k in ('skew_rounds', 'rival_rounds', 'rounds'):
                            if k in r: total[k] = total.get(k, 0) + r[k]
                        total['bursts'] = burst
                        elapsed = time.monotonic() - started
                        if stop_on_hit and total['hits'] > 0: break
                        if target and total['iterations'] >= target: break
                        if elapsed >= cap: break
                        if not target and not stop_on_hit: break
                        admin.must('FLUSHALL')
                finally:
                    if spec['mvcc']: admin.must('DEBUG', 'ATOMIC-COMMIT-DELAY', 0)
                admin.must('FLUSHALL')
                total.update(row=name, kind=spec['kind'], default=spec['default'], mvcc=spec['mvcc'],
                             mode='strict' if strict else 'default', config=cfg_name(cfg),
                             seconds=round(time.monotonic() - started, 2))
                total['verdict'] = verdict(total, a)
                results.append(total)
                print(jdump({k: v for k, v in total.items() if k != 'examples'}), flush=True)
                (out / 'rows.jsonl').open('a').write(jdump(total) + '\n')
            info1 = _lib.info(admin, 'server')
            assert info1.get('process_id') == info0.get('process_id')
            admin.close()
    gate = gate_verdict(results, bool(a.read_local)) if a.gate else None
    (out / 'result.json').write_text(jdump(dict(config=cfg_name(cfg), rows=results, gate=gate), indent=1) + '\n')
    if gate is not None:
        print(jdump(dict(gate=gate)), flush=True)
        return 0 if gate['status'] == 'PASS' else 1
    bad = [r for r in results if r['verdict'].startswith('FAIL')]
    return 1 if bad else 0


# Gate rows use short budgets, so per-configuration sensitivity is required only for
# controls and allowed outcomes that the full campaign observed in every configuration;
# everything else is reported. Every strict FORBID row must be armed and zero.
GATE_CONTROLS = {'MP-MVCC', 'MGET-b-a-MVCC', 'out-of-band-MVCC', 'xconn-RYOW-MVCC', 'INCR-reveal-MVCC',
                 'SB-waits-MVCC'}
# With local reads a connection's read covers its own writes in the default order too (docs/design/session-reads.md). Two
# writes t0, t1 and the cuts c0, c1 of the reads behind them: both reads miss only if t0 <= c0 < t1 <= c1 < t0.
# So this control cannot show there. SB-pipelined-MVCC, which the gate demands, has the same oracle and does.
NO_CONTROL_WITH_LOCAL_READS = {'SB-waits-MVCC'}
GATE_ALLOW = {'SB-pipelined', 'SB-pipelined-MVCC'}


def gate_verdict(results, local_reads):
    failures = []
    controls = GATE_CONTROLS - NO_CONTROL_WITH_LOCAL_READS if local_reads else GATE_CONTROLS
    for r in results:
        if r['kind'] == 'FORBID' and r['mode'] == 'strict' and (r['hits'] or r['armed'] <= 0):
            failures.append(f"{r['row']}: strict {r['verdict']}")
        if r['kind'] == 'FORBID' and r['mode'] == 'default' and r['row'] in controls and not r['hits']:
            failures.append(f"{r['row']}: default control not observed")
        if r['kind'] == 'ALLOW' and r['mode'] == 'strict' and r['row'] in GATE_ALLOW and not r['hits']:
            failures.append(f"{r['row']}: allowed outcome not reached in strict")
    strict_forbid = [r for r in results if r['kind'] == 'FORBID' and r['mode'] == 'strict']
    return dict(status='FAIL' if failures else 'PASS', failures=failures,
                strict_forbid_rows=len(strict_forbid), strict_iterations=sum(r['iterations'] for r in strict_forbid),
                controls_observed=sorted(r['row'] for r in results if r['mode'] == 'default' and r['kind'] == 'FORBID' and r['hits']),
                allow_reached=sorted(r['row'] for r in results if r['mode'] == 'strict' and r['kind'] == 'ALLOW' and r['hits']))


def jdump(obj, **kw):
    return json.dumps(obj, default=lambda o: o.decode('latin-1') if isinstance(o, (bytes, bytearray)) else repr(o), **kw)


def verdict(t, a):
    if t['kind'] == 'FORBID' and t['mode'] == 'strict':
        if t['hits']: return 'FAIL: forbidden outcome observed'
        if t['armed'] <= 0: return 'FAIL: NOT-ARMED'
        if t['iterations'] < a.iterations: return 'SHORT: zero but below the iteration target'
        return 'PASS: zero'
    if t['kind'] == 'FORBID':
        if t['default'] == 'control':
            return 'PASS: control sensitive' if t['hits'] else 'MISSED: default control not observed'
        return 'PASS: default also zero' if not t['hits'] else 'NOTE: default showed the outcome'
    return 'PASS: allowed outcome occurred' if t['hits'] else 'NOT-REACHED'


def campaign(a):
    out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    cfgs = [dict(rl=rl, ro=ro, net=net) for rl in (0, 1) for ro in (0, 1) for net in ('uring', 'epoll')]
    procs = []
    for i, cfg in enumerate(cfgs):
        cores = f'{i * a.cell_cores}-{i * a.cell_cores + a.cell_cores - 1}'
        clients = f'{128 + i * a.cell_clients}-{128 + i * a.cell_clients + a.cell_clients - 1}'
        cell_out = out / cfg_name(cfg)
        cmd = ['taskset', '-c', clients, sys.executable, str(Path(__file__).resolve()), '--cell',
               '--binary', a.binary, '--output', str(cell_out), '--cores', cores, '--port', str(a.port + 10 * i),
               '--read-local', str(cfg['rl']), '--reorder', str(cfg['ro']), '--net', cfg['net'],
               '--iterations', str(a.iterations), '--cap', str(a.cap), '--control-cap', str(a.control_cap),
               '--allow-cap', str(a.allow_cap), '--burst', str(a.burst), '--commit-delay', str(a.commit_delay),
               '--modes', *map(str, a.modes)]
        for r in a.rows or []: cmd += ['--rows', r]
        cell_out.mkdir(parents=True, exist_ok=True)
        log = (cell_out / 'cell.log').open('w')
        procs.append((cfg, subprocess.Popen(cmd, cwd=ROOT / 'tests', stdout=log, stderr=subprocess.STDOUT,
                                            env={**os.environ, 'LC_ALL': 'C'})))
    rc = 0
    for cfg, p in procs:
        rc |= p.wait() != 0
    rows = []
    for cfg, _ in procs:
        f = out / cfg_name(cfg) / 'rows.jsonl'
        if f.exists(): rows += [json.loads(line) for line in f.read_text().splitlines()]
    (out / 'campaign.json').write_text(json.dumps(dict(rows=rows, returncode=int(rc)), indent=1) + '\n')
    return int(rc)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True, help='tomokv (one executable; --strict-order 1 selects the strict engine)')
    p.add_argument('--output', required=True)
    p.add_argument('--cell', action='store_true')
    p.add_argument('--cores', default='0-7'); p.add_argument('--port', type=int, default=22000)
    p.add_argument('--read-local', type=int, default=0); p.add_argument('--reorder', type=int, default=0)
    p.add_argument('--net', choices=('uring', 'epoll'), default='epoll')
    p.add_argument('--rows', action='append', choices=sorted(ROWS))
    p.add_argument('--modes', type=int, nargs='+', default=[1, 0])
    p.add_argument('--iterations', type=int, default=1000000)
    p.add_argument('--cap', type=float, default=120, help='seconds per strict FORBID row')
    p.add_argument('--control-cap', type=float, default=60)
    p.add_argument('--allow-cap', type=float, default=20)
    p.add_argument('--burst', type=float, default=4)
    p.add_argument('--commit-delay', type=int, default=150)
    p.add_argument('--cell-cores', type=int, default=8)
    p.add_argument('--cell-clients', type=int, default=12, help='SMT client CPUs per cell, from 128')
    p.add_argument('--client-cores', default='', help='pin this process and its workers (servers are pinned separately)')
    p.add_argument('--gate', action='store_true', help='gate row: short budgets and the gate verdict')
    a = p.parse_args()
    if a.client_cores:
        cpus = set()
        for part in a.client_cores.split(','):
            lo, _, hi = part.partition('-'); cpus |= set(range(int(lo), int(hi or lo) + 1))
        os.sched_setaffinity(0, cpus)
    return run_cell(a) if a.cell else campaign(a)


if __name__ == '__main__':
    raise SystemExit(main())
