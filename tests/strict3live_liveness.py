#!/usr/bin/env python3
"""Strict liveness under load: every row completes after its hold is released, the
server stays near idle while a hold lasts, and no stall exceeds 100 ms except the
intended hold. Each row runs twice: unloaded and with one busy process per server
core (background CPU load). A prober issues owner GETs every 2 ms throughout.
Servers: LC_ALL=C, CPU-pinned, stopped by their owned PID; burners stopped by PID.
"""
import argparse
import json
import multiprocessing as mp
import os
from pathlib import Path
import random
import signal
import socket
import subprocess
import sys
import time
import traceback
import _lib

ENC = _lib.encode
STALL_MS = 100.0
BUSY = 'local t=0 for i=1,tonumber(ARGV[1]) do t=t+i end return t'


def conn(port, timeout=30):
    return _lib.Conn('127.0.0.1', port, timeout=timeout)


def rd(c):
    v = c.read()
    if isinstance(v, Exception): raise v
    return v


def cpu_list(spec):
    out = []
    for part in spec.split(','):
        lo, _, hi = part.partition('-'); out += list(range(int(lo), int(hi or lo) + 1))
    return out


class Server:
    def __init__(self, binary, port, cores, out, extra=(), strict=1):
        self.port, self.out = port, out
        out.mkdir(parents=True, exist_ok=True)
        args = ['--port', port, '--shards', 16, '--thread-mode', '1s', '--strict-order', strict, '--atomic', 1,
                '--read-local', 0, '--reorder', 0, '--net-io', 'epoll', '--key-lb', 0, '--client-lb', 0,
                '--save', '', '--enable-debug-command', 'yes', *extra]
        self.argv = ['taskset', '-c', cores, str(binary), *map(str, args)]
        self.log = (out / 'server.log').open('w')
        self.proc = subprocess.Popen(self.argv, cwd=out, env={**os.environ, 'LC_ALL': 'C'},
                                     stdout=self.log, stderr=subprocess.STDOUT)
        (out / 'boot.json').write_text(json.dumps(dict(argv=self.argv, pid=self.proc.pid, LC_ALL='C')))
        _lib.wait_ready('127.0.0.1', port, process=self.proc, log_path=out / 'server.log', timeout=30).close()
        # strict6single: one executable; INFO names the engine selected in-process at boot.
        exe = os.path.realpath(f'/proc/{self.proc.pid}/exe')
        assert exe == str(Path(binary).resolve()), ('unexpected executable', strict, exe)
        c = _lib.Conn('127.0.0.1', port)
        engine = _lib.info(c, 'server').get('tomokv_engine'); c.close()
        assert (engine == 'strict') == bool(strict), ('unexpected engine', strict, engine)

    def cpu(self):
        f = Path(f'/proc/{self.proc.pid}/stat').read_text().rsplit(')', 1)[1].split()
        return (int(f[11]) + int(f[12])) / os.sysconf('SC_CLK_TCK')

    def thread_cpu(self):
        out = {}
        for t in Path(f'/proc/{self.proc.pid}/task').iterdir():
            try:
                raw = (t / 'stat').read_text(); name = raw.split('(', 1)[1].split(')', 1)[0]
                f = raw.rsplit(')', 1)[1].split()
                out[f'{t.name}:{name}'] = (int(f[11]) + int(f[12])) / os.sysconf('SC_CLK_TCK')
            except OSError: pass
        return out

    def stop(self, timeout=30):
        started = time.monotonic()
        if self.proc.poll() is None: self.proc.send_signal(signal.SIGTERM)
        try: self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired: self.proc.kill(); self.proc.wait()
        self.log.close()
        took = time.monotonic() - started
        (self.out / 'exit.json').write_text(json.dumps(dict(pid=self.proc.pid, returncode=self.proc.returncode,
                                                            stop_seconds=took)))
        return self.proc.returncode, took


def order(c):
    text = c.must('DEBUG', 'ORDER').decode()
    return {k: (v if k == 'strict_stall_cmd' else int(v)) for k, v in (l.split(':', 1) for l in text.splitlines())}


def wait_for(pred, label, timeout=15):
    deadline = time.monotonic() + timeout
    while True:
        v = pred()
        if v: return v
        assert time.monotonic() < deadline, label + ' never ARMED'
        time.sleep(.002)


def by_owner(c, tag, per_owner=128):
    pools = {}
    for batch in range(64):
        keys = [f'{tag}:{batch}:{i}' for i in range(512)]
        for key, (shard, owner) in zip(keys, _lib.shards_of(c, keys)):
            pools.setdefault(owner, []).append((key, shard))
        if all(len(v) >= per_owner for v in pools.values()) and len(pools) >= 4: break
    return pools


def tail(pools, n, skip_owner=None, offset=0):
    """Keys from the end of each owner's pool (never used by spread() or the probe)."""
    owners = [o for o in sorted(pools) if o != skip_owner]
    return [pools[owners[i % len(owners)]][-2 - offset - i // len(owners)][0] for i in range(n)]


def spread(pools, n, skip_owner=None):
    owners = [o for o in sorted(pools) if o != skip_owner]
    return [pools[owners[i % len(owners)]][i // len(owners)][0] for i in range(n)]


# ------------------------------------------------------------------ background processes
def prober(stop, port, keys, q, pause, avoid=None):
    c = conn(port)
    for _ in range(64):     # optionally keep the prober's IO off a deliberately busy fused thread
        if avoid is None or int(c.must('DEBUG', 'IO-THREAD')) != avoid: break
        c.close(); c = conn(port)
    lat = []; worst = 0.0; slow = []; t0 = time.monotonic()
    try:
        while not stop.is_set():
            if pause.is_set():
                time.sleep(.001); continue
            for k in keys:
                s = time.monotonic(); c.must('GET', k); ms = (time.monotonic() - s) * 1e3
                lat.append(ms); worst = max(worst, ms)
                if ms > STALL_MS and len(slow) < 20: slow.append(dict(at=round(s - t0, 3), ms=round(ms, 1), key=k))
            time.sleep(.002)
        lat.sort()
        q.put(dict(probes=len(lat), max_ms=round(worst, 2), p99_ms=round(lat[int(len(lat) * .99)] if lat else 0, 3),
                   over_100ms=slow))
    except BaseException:
        q.put(dict(error=traceback.format_exc()))
    finally: c.close()


class Background:
    """Prober plus optional busy burners pinned one per server core."""
    def __init__(self, port, probe_keys, cores, load, avoid=None):
        self.stop = mp.Event(); self.q = mp.Queue(); self.pause = mp.Event(); self.result = None
        self.p = mp.Process(target=prober, args=(self.stop, port, probe_keys, self.q, self.pause, avoid)); self.p.start()
        self.burners = []
        if load:
            for core in cpu_list(cores):
                self.burners.append(subprocess.Popen(['taskset', '-c', str(core), sys.executable, '-c',
                                                      'while True: pass'], env={**os.environ, 'LC_ALL': 'C'}))

    def finish(self):
        if self.result is not None: return self.result
        self.stop.set(); res = self.q.get(timeout=30); self.p.join(10)
        for b in self.burners:
            b.kill(); b.wait()
        res['burners'] = [b.pid for b in self.burners]
        assert 'error' not in res, res['error']
        self.result = res
        return res


def chain_worker(stop, port, keys, length, kind, q, limit, tag):
    """Pipelines `length`-command chains until stop/limit; verifies every reply and the final values."""
    c = conn(port); chains = 0; lat = []; errors = []; last = {}
    try:
        tid = int(c.must('DEBUG', 'IO-THREAD'))
        while not stop.is_set() and chains < limit:
            chains += 1; v = f'{tag}:{chains}'; cmds = []; expect = []
            for i in range(length):
                if kind == 'set':
                    k = keys[(chains * 7 + i) % len(keys)]; cmds.append(ENC('SET', k, v)); expect.append(b'OK'); last[k] = v
                else:
                    group = [keys[((i // 3) * 4 + j) % len(keys)] for j in range(4)]
                    step = i % 3
                    if step == 0:
                        cmds.append(ENC('MSET', *[x for k in group for x in (k, v)])); expect.append(b'OK')
                        for k in group: last[k] = v
                    elif step == 1:
                        cmds.append(ENC('DEL', group[0], group[1])); expect.append(2)
                        last[group[0]] = last[group[1]] = None
                    else:
                        cmds.append(ENC('UNLINK', group[2], group[3])); expect.append(2)
                        last[group[2]] = last[group[3]] = None
            if kind != 'set':     # the chain ends with an MSET of every group
                for i in range(0, length, 3):
                    group = [keys[((i // 3) * 4 + j) % len(keys)] for j in range(4)]
                    cmds.append(ENC('MSET', *[x for k in group for x in (k, v)])); expect.append(b'OK')
                    for k in group: last[k] = v
            s = time.monotonic(); c.raw(b''.join(cmds)); got = [c.read() for _ in cmds]
            lat.append((time.monotonic() - s) * 1e3)
            if got != expect and len(errors) < 5: errors.append(dict(chain=chains, got=repr(got[:8]), want=repr(expect[:8])))
        if last:
            names = sorted(last); vals = c.must('MGET', *names)
            for k, have in zip(names, vals):
                want = last[k]
                if (have.decode() if have is not None else None) != want and len(errors) < 10:
                    errors.append(dict(final_key=k, have=repr(have), want=want))
        lat.sort()
        q.put(dict(tag=tag, io_thread=tid, chains=chains, max_ms=round(lat[-1], 2) if lat else 0,
                   p99_ms=round(lat[int(len(lat) * .99)], 2) if lat else 0, errors=errors))
    except BaseException:
        q.put(dict(tag=tag, error=traceback.format_exc()))
    finally: c.close()


def run_chains(port, keysets, length, kind, seconds=None, limit=10**9, during=None):
    stop = mp.Event(); q = mp.Queue()
    ps = [mp.Process(target=chain_worker, args=(stop, port, ks, length, kind, q, limit, f'w{i}'))
          for i, ks in enumerate(keysets)]
    for p in ps: p.start()
    extra = during() if during else None
    if seconds: time.sleep(seconds)
    if seconds or during: stop.set()
    res = [q.get(timeout=120) for _ in ps]
    for p in ps: p.join(10)
    errs = [r['error'] for r in res if 'error' in r]
    assert not errs, errs[0]
    out = dict(chains=sum(r['chains'] for r in res), max_chain_ms=max(r['max_ms'] for r in res),
               p99_chain_ms=max(r['p99_ms'] for r in res), errors=[e for r in res for e in r['errors']][:6],
               per_worker=[dict(io_thread=r['io_thread'], max_ms=r['max_ms']) for r in res])
    return out, extra


# ------------------------------------------------------------------ rows
class Ctx:
    def __init__(self, a, server, load, name):
        self.a, self.s, self.load, self.name = a, server, load, name
        self.port = server.port
        self.ctl = conn(self.port)
        self.pools = by_owner(self.ctl, f'live:{name}')
        self.owners = sorted(self.pools)
        self.probe_keys = [self.pools[o][-1][0] for o in self.owners]
        for k in self.probe_keys: self.ctl.must('SET', k, 'probe')

    def keysets(self, n, size, skip_owner=None, salt=0):
        flat = spread(self.pools, n * size + salt * 7, skip_owner)
        return [flat[salt * 7 + i * size: salt * 7 + (i + 1) * size] for i in range(n)]


def r_chains64(x):
    res, _ = run_chains(x.port, x.keysets(16, 48), 64, 'set', limit=150 if x.load else 300)
    res.update(functional=not res['errors'], worst_stall_ms=res['max_chain_ms'])
    return res


IDLE_CHAIN_WRITE_MS = 20.0
SLOW_HEAD = "local t=0 for i=1,tonumber(ARGV[1]) do t=t+i end redis.call('SET', KEYS[1], t) return t"


def r_idle_chain(x):
    """STRICT5POLL: one connection pipelines 64 writes across every owner (consecutive writes on
    different owners) on an otherwise idle server: the prober is paused and 30 ms pass before
    each round. Each write after the first waits for its predecessor on another owner. Rounds
    alternate two shapes: 'plain' is 64 SETs; 'slow-head' replaces the first SET by a writing
    script that runs ~20-40 ms on its owner, so every other owner defers its writes and goes to
    sleep before the chain moves, and each later hop needs a sleeping owner to be woken. Reports
    the worst per-write latency (the gap between consecutive replies, which arrive in program
    order; the script's own reply is excluded) and the chain latency. A missed wake costs the
    50 ms park timeout, above the 20 ms per-write bound."""
    owners = x.owners
    keys = [x.pools[owners[i % len(owners)]][3 + i // len(owners)][0] for i in range(64)]
    placed = [owner for _, owner in _lib.shards_of(x.ctl, keys)]
    hops = sum(1 for i in range(1, 64) if placed[i] != placed[i - 1])
    c = conn(x.port); errors = []; rounds = []
    x.bg.pause.set()
    try:
        for r in range(20):
            shape = 'plain' if r % 2 else 'slow-head'
            time.sleep(.03)
            cmds = [ENC('SET', k, f'idle{r}') for k in keys]
            if shape == 'slow-head': cmds[0] = ENC('EVAL', SLOW_HEAD, 1, keys[0], 2000000)
            t0 = time.monotonic(); c.raw(b''.join(cmds))
            stamps = []
            for i in range(len(keys)):
                v = c.read(); stamps.append(time.monotonic())
                bad = isinstance(v, Exception) or (v != b'OK' if (i or shape == 'plain') else not isinstance(v, int))
                if bad and len(errors) < 5: errors.append(dict(round=r, index=i, reply=repr(v)))
            gaps = [stamps[0] - t0] + [stamps[i] - stamps[i - 1] for i in range(1, len(stamps))]
            measured = gaps if shape == 'plain' else gaps[1:]
            worst = max(measured)
            rounds.append(dict(shape=shape, chain_ms=round((stamps[-1] - t0) * 1e3, 3),
                               head_ms=round(gaps[0] * 1e3, 3), worst_write_ms=round(worst * 1e3, 3),
                               worst_write_index=gaps.index(worst)))
    finally:
        x.bg.pause.clear()
    final = c.must('MGET', *keys); c.close()
    final_ok = all(v == b'idle19' for v in final)
    worst_write = max(r['worst_write_ms'] for r in rounds)
    by_shape = {shape: dict(worst_write_ms=max(r['worst_write_ms'] for r in rounds if r['shape'] == shape),
                            worst_chain_ms=max(r['chain_ms'] for r in rounds if r['shape'] == shape))
                for shape in ('plain', 'slow-head')}
    return dict(writes_per_chain=len(keys), owner_hops_per_chain=hops, owners=len(owners), rounds=rounds,
                by_shape=by_shape, worst_write_ms=worst_write, write_bound_ms=IDLE_CHAIN_WRITE_MS,
                errors=errors, final_ok=final_ok,
                functional=not errors and final_ok and hops >= 56 and worst_write < IDLE_CHAIN_WRITE_MS,
                worst_stall_ms=worst_write)


def r_mset_del(x):
    res, _ = run_chains(x.port, x.keysets(8, 40), 30, 'mset', limit=150 if x.load else 300)
    res.update(functional=not res['errors'], worst_stall_ms=res['max_chain_ms'])
    return res


def r_keylb(x):
    """Two shards under owner-only heat move from worker to worker while every chain keeps running;
    chain keys include keys of these shards."""
    before = _lib.info(x.ctl, 'all'); moves0 = int(before.get('handoff_moved', 0))
    hot_owner = max(x.owners, key=lambda o: len({s for _, s in x.pools[o]}))
    shards = sorted({s for _, s in x.pools[hot_owner]})[:2]
    hot = [k for k, s in x.pools[hot_owner][-60:-2] if s in shards][:8]
    sets = x.keysets(8, 40)
    for i, ks in enumerate(sets): ks[i % len(ks)] = hot[i % len(hot)]
    placement0 = dict(zip(sum(sets, []), _lib.shards_of(x.ctl, sum(sets, []))))
    heat_stop = mp.Event()
    def heat(stop, port, keys):
        c = conn(port)
        while not stop.is_set():
            c.raw(b''.join(ENC('EVAL_RO', BUSY, 1, k, 300) for k in keys)); [c.read() for _ in keys]
        c.close()
    heaters = [mp.Process(target=heat, args=(heat_stop, x.port, hot)) for _ in range(6)]
    for h in heaters: h.start()
    witness = {}
    def during():
        # The balancer moves a shard when that pays. This row needs moves for sure, so it asks for them.
        workers = sorted(x.owners); deadline = time.monotonic() + 40
        moves = lambda: int(_lib.info(x.ctl, 'all').get('handoff_moved', 0)) - moves0
        step = 0
        while moves() < 9 and time.monotonic() < deadline:
            to = workers[(workers.index(hot_owner) + 1 + step // 2) % len(workers)]
            step += x.ctl.cmd('DEBUG', 'HANDOFF', shards[step % 2], to) == b'OK'  # an error: one is under way
            time.sleep(.1)
        witness['moves'] = moves()
        time.sleep(1.0)   # chains continue across and after the last move
    try:
        res, _ = run_chains(x.port, sets, 64, 'set', during=during)
    finally:
        heat_stop.set()
        for h in heaters: h.join(10)
    after = dict(zip(sum(sets, []), _lib.shards_of(x.ctl, sum(sets, []))))
    moved = [k for k in placement0 if placement0[k][1] != after[k][1]]
    res.update(bucket_moves=witness['moves'], chain_keys_moved=len(moved),
               functional=bool(witness['moves'] and moved and not res['errors']), worst_stall_ms=res['max_chain_ms'])
    return res


def r_aof(x):
    steps = []
    def during():
        time.sleep(.3)
        for cmd in (('CONFIG', 'SET', 'appendonly', 'yes'), ('BGREWRITEAOF',), ('BGREWRITEAOF',),
                    ('CONFIG', 'SET', 'appendonly', 'no'), ('CONFIG', 'SET', 'appendonly', 'yes'), ('BGREWRITEAOF',)):
            # Runtime AOF disable is refused while AOF producers have not drained
            # (aof.cc runtime_disable); a client retries. Count the refusals.
            for attempt in range(1, 201):
                r = x.ctl.cmd(*cmd)
                if not isinstance(r, Exception) or cmd[-1] != 'no': break
                time.sleep(.01)
            steps.append(dict(cmd=' '.join(cmd), reply=repr(r), error=isinstance(r, Exception), attempts=attempt))
            wait_for(lambda: _lib.info(x.ctl, 'persistence').get('aof_rewrite_in_progress') == '0'
                     and _lib.info(x.ctl, 'persistence').get('aof_rewrite_scheduled', '0') == '0', 'rewrite end', 60)
            time.sleep(.2)
    res, _ = run_chains(x.port, x.keysets(8, 48), 64, 'set', during=during)
    persist = _lib.info(x.ctl, 'persistence')
    # Reload the dataset from the AOF and compare every chain key with the live values.
    keys = sorted(set(sum(x.keysets(8, 48), [])))
    live = x.ctl.must('MGET', *keys)
    reload = x.ctl.cmd('DEBUG', 'LOADAOF')
    after = x.ctl.must('MGET', *keys)
    res.update(steps=steps, aof_enabled=persist.get('aof_enabled'), loadaof=repr(reload),
               reload_equal=live == after, worst_stall_ms=res['max_chain_ms'],
               disable_refusals=sum(s['attempts'] - 1 for s in steps),
               functional=not res['errors'] and not any(s['error'] for s in steps) and live == after)
    return res


def r_fsync(x):
    res, _ = run_chains(x.port, x.keysets(8, 48), 64, 'set', limit=40 if x.load else 80)
    res['aof_enabled'] = _lib.info(x.ctl, 'persistence').get('aof_enabled')
    res.update(functional=not res['errors'] and res['aof_enabled'] == '1', worst_stall_ms=res['max_chain_ms'])
    return res


def r_pause(x):
    window = {}
    def during():
        time.sleep(.4)
        x.ctl.must('CLIENT', 'PAUSE', 600, 'WRITE'); t = time.monotonic()
        time.sleep(.15); x.bg.pause.set(); time.sleep(.01)
        c0 = x.s.cpu(); time.sleep(.3); window['cpu_s_per_s'] = round((x.s.cpu() - c0) / .3, 3)
        x.bg.pause.clear()
        wait_for(lambda: time.monotonic() - t > .62, 'pause end', 5)
        time.sleep(.6)
    res, _ = run_chains(x.port, x.keysets(8, 48), 64, 'set', during=during)
    res.update(pause_ms=600, held_window_cpu=window['cpu_s_per_s'])
    # Intended hold: 600 ms. The stall beyond the hold is what the 100 ms rule bounds.
    res.update(functional=not res['errors'] and window['cpu_s_per_s'] < .25,
               worst_stall_ms=round(max(0.0, res['max_chain_ms'] - 600), 2))
    return res


def calibrate_busy(x, ms):
    k = x.pools[x.owners[0]][0][0]; n = 200000
    s = time.monotonic(); x.ctl.must('EVAL_RO', BUSY, 1, k, n); took = time.monotonic() - s
    return max(1000, int(n * ms / 1e3 / max(took, 1e-4)))


def r_script(x):
    """A 400 ms script on owner A heads a pipeline; its successors are gated; chains on
    other owners and the prober (other owners) must not stall."""
    owner_a = x.owners[0]; n = calibrate_busy(x, 400)
    head = x.pools[owner_a][1][0]
    succ = tail(x.pools, 12, skip_owner=owner_a)
    p = conn(x.port); info = {}
    for k in succ: x.ctl.must('SET', k, 0)
    def during():
        time.sleep(.2); s = time.monotonic()
        p.raw(ENC('EVAL', BUSY, 1, head, n) + b''.join(ENC('SET', k, 'after') for k in succ))
        gated = wait_for(lambda: order(x.ctl)['strict_gated_tasks'] > 0, 'gated successors', 5)
        info['gated_seen'] = True
        mid = order(x.ctl); info['early'] = {k: v for k, v in mid.items() if k.startswith('strict_stall')}
        replies = [rd(p) for _ in range(1 + len(succ))]
        info['script_pipeline_ms'] = round((time.monotonic() - s) * 1e3, 1)
        info['replies_ok'] = replies[1:] == [b'OK'] * len(succ)
        info['values_ok'] = x.ctl.must('MGET', *succ) == [b'after'] * len(succ)
        time.sleep(.3)
    res, _ = run_chains(x.port, x.keysets(8, 40, skip_owner=owner_a), 64, 'set', during=during)
    p.close()
    log = (x.s.out / 'server.log').read_text()
    others = [w['max_ms'] for w in res['per_worker'] if w['io_thread'] != owner_a]
    colocated = [w['max_ms'] for w in res['per_worker'] if w['io_thread'] == owner_a]
    res.update(info, watchdog_log_lines=log.count('strict IOP stall'), busy_iterations=n, busy_owner=owner_a,
               max_chain_ms_other_threads=max(others) if others else None,
               max_chain_ms_on_busy_thread=max(colocated) if colocated else None)
    res.update(functional=not res['errors'] and info['replies_ok'] and info['values_ok'] and bool(others)
               and res['watchdog_log_lines'] > 0, worst_stall_ms=max(others) if others else None)
    return res


def r_kill(x):
    """Gated chains on many connections; half reset, half CLIENT KILLed while gated; holds
    released; every chain must be a performed prefix (no hole) and the gated set drains."""
    rounds = 6; holes = []; drained = []; gated_peak = 0; checked = 0
    for r in range(rounds):
        conns = []
        flat = spread(x.pools, 16 * 16)
        for i in range(16):
            c = conn(x.port); cid = c.must('CLIENT', 'ID')
            keys = flat[i * 16: i * 16 + 12 + i % 5]
            head_shard = _lib.shards_of(x.ctl, [keys[0]])[0][0]
            x.ctl.raw(b''.join(ENC('SET', k, 0) for k in keys)); [x.ctl.read() for _ in keys]
            x.ctl.must('DEBUG', 'STRICT-HOLD', cid, head_shard, 'on')
            conns.append((c, cid, keys, head_shard))
        for c, cid, keys, _ in conns:
            c.raw(b''.join(ENC('SET', k, f'r{r}:{cid}') for k in keys))
        target = sum(len(k) for _, _, k, _ in conns)
        gated_peak = max(gated_peak, wait_for(lambda: (lambda g: g if g >= target - len(conns) else 0)(
            order(x.ctl)['strict_gated_tasks']), 'gated chains', 10))
        if r == 0:   # the held chains must not keep owners or IO busy
            x.bg.pause.set(); time.sleep(.05)
            c0 = x.s.cpu(); th0 = x.s.thread_cpu(); time.sleep(.5)
            held_cpu = (x.s.cpu() - c0) / .5; th1 = x.s.thread_cpu()
            held_thread = max((th1[k] - th0.get(k, 0)) / .5 for k in th1)
            x.bg.pause.clear()
        killers = []  # one each: KILL answers once the victim's writes are over
        for i, (c, cid, keys, sh) in enumerate(conns):
            if i % 2: c.close(reset=True)
            else:
                killers.append(conn(x.port)); killers[-1].raw(ENC('CLIENT', 'KILL', 'ID', cid))
        for c, cid, keys, sh in conns:
            x.ctl.must('DEBUG', 'STRICT-HOLD', cid, sh, 'off')
            if not (conns.index((c, cid, keys, sh)) % 2): c.close()
        for k in killers:
            if k.read() not in (0, 1): raise AssertionError('KILL of a gated client')  # 0: it had already left
            k.close()
        drained.append(wait_for(lambda: order(x.ctl)['strict_gated_tasks'] == 0, 'gated drain', 10))
        for c, cid, keys, sh in conns:
            vals = x.ctl.must('MGET', *keys); want = f'r{r}:{cid}'.encode()
            done = [v == want for v in vals]; checked += 1
            if any(done[i] and not done[i - 1] for i in range(1, len(done))) and len(holes) < 5:
                holes.append(dict(round=r, client=cid, performed=done))
    # Ungated storm: chains in flight while connections reset and get killed at random.
    stop = mp.Event(); q = mp.Queue()
    def storm(stop, port, keys, q, seed):
        rnd = random.Random(seed); n = 0; killed = 0
        while not stop.is_set():
            try:
                c = conn(port); n += 1; v = f's{seed}:{n}'
                c.raw(b''.join(ENC('SET', k, v) for k in keys))
                for _ in range(rnd.randrange(len(keys))): c.read()
                c.close(reset=True)
            except (OSError, EOFError):
                killed += 1      # CLIENT KILL from the controller: expected
        q.put(dict(storm_conns=n, storm_killed_seen=killed))
    storm_keys = tail(x.pools, 8 * 24)
    ps = [mp.Process(target=storm, args=(stop, x.port, storm_keys[i * 24:(i + 1) * 24], q, i)) for i in range(8)]
    for p in ps: p.start()
    t_end = time.monotonic() + 3; kills = 0
    while time.monotonic() < t_end:
        for line in x.ctl.must('CLIENT', 'LIST').decode().splitlines():
            cid = line.split('id=', 1)[1].split(' ', 1)[0]
            if 'cmd=set' in line and random.random() < .3:
                if x.ctl.cmd('CLIENT', 'KILL', 'ID', cid) == 1: kills += 1
        time.sleep(.01)
    stop.set(); storms = [q.get(timeout=30) for _ in ps]
    for p in ps: p.join(10)
    final_drain = wait_for(lambda: order(x.ctl)['strict_gated_tasks'] == 0 or None, 'storm drain', 10) is not None
    return dict(rounds=rounds, chains_checked=checked, prefix_holes=holes, gated_peak=gated_peak,
                held_process_cpu_s_per_s=round(held_cpu, 3), max_thread_cpu_s_per_s=round(held_thread, 3),
                storm_connections=sum(s['storm_conns'] for s in storms), storm_kills=kills,
                drained=final_drain, functional=not holes and final_drain and held_cpu < 1, worst_stall_ms=None)


def r_mhold(x):
    conns = [conn(x.port) for _ in range(8)]; chains = []
    for i, c in enumerate(conns):
        ks = spread(x.pools, 10, skip_owner=None)[i % 3:][:8]
        chains.append(ks)
    x.ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
    drawn = order(x.ctl)['strict_order_m_drawn']; t_on = time.monotonic()
    for c, ks in zip(conns, chains):
        c.raw(ENC('MSET', ks[0], 'v', ks[1], 'v') + b''.join(ENC('SET', k, 'after') for k in ks[2:]))
    wait_for(lambda: order(x.ctl)['strict_order_m_drawn'] > drawn, 'versioned group drawn above M', 5)
    wait_for(lambda: order(x.ctl)['strict_gated_tasks'] > 0, 'gated on M', 5)
    time.sleep(.15)
    x.bg.pause.set(); time.sleep(.01)
    c0 = x.s.cpu(); th0 = x.s.thread_cpu(); w0 = time.monotonic(); time.sleep(1.0)
    held = time.monotonic() - w0; cpu = (x.s.cpu() - c0) / held; th1 = x.s.thread_cpu()
    x.bg.pause.clear()
    per_thread = {k: round((th1[k] - th0.get(k, 0)) / held, 3) for k in th1}
    diag = order(x.ctl)
    escaped = []
    for c in conns:
        c.sock.setblocking(False)
        try:
            if c.file.peek(1): escaped.append(True)
        except (BlockingIOError, OSError): pass
        finally: c.sock.settimeout(30)
    x.ctl.must('DEBUG', 'STRICT-M-HOLD', 'off'); t_off = time.monotonic()
    ok = True; worst = 0.0
    for c, ks in zip(conns, chains):
        got = [c.read() for _ in range(1 + len(ks) - 2)]
        worst = max(worst, (time.monotonic() - t_off) * 1e3)
        ok &= got == [b'OK'] * (1 + len(ks) - 2)
        c.close()
    log = (x.s.out / 'server.log').read_text()
    lines = [l for l in log.splitlines() if 'strict IOP stall' in l]
    res = dict(hold_seconds=round(time.monotonic() - t_on, 3), held_process_cpu_s_per_s=round(cpu, 3),
               max_thread_cpu_s_per_s=max(per_thread.values()), replies_escaped=bool(escaped),
               release_to_all_replies_ms=round(worst, 1), watchdog=dict(
                   stall_age_us=diag['strict_stall_age_us'], stall_cmd=diag['strict_stall_cmd'],
                   stall_client=diag['strict_stall_client'], gated=diag['strict_gated_tasks'],
                   log_lines=lines[-3:]), replies_ok=ok)
    res.update(functional=bool(ok and not escaped and diag['strict_stall_age_us'] >= 100000 and
                               diag['strict_stall_cmd'] != 'none' and lines and cpu < .25),
               worst_stall_ms=worst)
    return res


def r_shutdown(x):
    c = conn(x.port); cid = c.must('CLIENT', 'ID'); ks = spread(x.pools, 10)
    sh = _lib.shards_of(x.ctl, [ks[0]])[0][0]
    x.ctl.must('DEBUG', 'STRICT-HOLD', cid, sh, 'on')
    c.raw(b''.join(ENC('SET', k, 'v') for k in ks))
    gated = wait_for(lambda: order(x.ctl)['strict_gated_tasks'] >= len(ks) - 1 and order(x.ctl)['strict_gated_tasks'],
                     'gated at shutdown', 5)
    x.bg.finish()            # the prober must not count the intended shutdown as a stall
    x.ctl.close(); c.close()
    rc, took = x.s.stop(timeout=30)
    x.stopped = True
    log = (x.s.out / 'server.log').read_text()
    return dict(gated_at_shutdown=gated, returncode=rc, stop_seconds=round(took, 3),
                assertion_in_log='Assertion' in log or 'gate-before-install' in log,
                functional=rc == 0 and took < 10 and 'Assertion' not in log, worst_stall_ms=None)


def mk_reader(stop, port, a, b, q):
    c = conn(port); lat = []; torn = 0
    while not stop.is_set():
        s = time.monotonic(); va, vb = c.must('MGET', a, b); lat.append((time.monotonic() - s) * 1e3)
        torn += va != vb
    lat.sort(); c.close()
    q.put(dict(reads=len(lat), max_ms=round(lat[-1], 2), p99_ms=round(lat[int(len(lat) * .99)], 3), torn=torn))


def mk_writer(stop, port, a, b, q, single):
    c = conn(port); n = 0
    while not stop.is_set():
        n += 1
        if single: c.raw(ENC('SET', a + ':s', n) + ENC('SET', b + ':s', n)); c.read(); c.read()
        else: c.raw(b''.join(ENC('MSET', a, n * 16 + j, b, n * 16 + j) for j in range(16))); [c.read() for _ in range(16)]
    c.close(); q.put(dict(writes=n))


def r_mkread(x):
    a = x.pools[x.owners[0]][2][0]; b = x.pools[x.owners[1]][2][0]
    x.ctl.must('MSET', a, 0, b, 0)
    i0 = _lib.info(x.ctl, 'all')
    stop = mp.Event(); q = mp.Queue()
    ps = [mp.Process(target=mk_writer, args=(stop, x.port, a, b, q, i % 2 == 1)) for i in range(6)]
    ps += [mp.Process(target=mk_reader, args=(stop, x.port, a, b, q)) for _ in range(8)]
    for p in ps: p.start()
    time.sleep(4); stop.set()
    res = [q.get(timeout=30) for _ in ps]
    for p in ps: p.join(10)
    i1 = _lib.info(x.ctl, 'all')
    reads = [r for r in res if 'reads' in r]
    deltas = {k: int(i1[k]) - int(i0.get(k, 0)) for k in i1
              if any(s in k for s in ('txn', 'multi', 'claim', 'retry', 'fallback', 'wound', 'certif'))
              and i1[k].lstrip('-').isdigit() and int(i1[k]) != int(i0.get(k, 0))}
    out = dict(mget_reads=sum(r['reads'] for r in reads), max_mget_ms=max(r['max_ms'] for r in reads),
               p99_mget_ms=max(r['p99_ms'] for r in reads), torn=sum(r['torn'] for r in reads),
               writer_rounds=sum(r.get('writes', 0) for r in res), info_deltas=deltas)
    out.update(functional=out['torn'] == 0 and all(r['reads'] > 100 for r in reads), worst_stall_ms=out['max_mget_ms'])
    return out


ROWS = {
    'chains64': (r_chains64, ()),
    'idle-chain': (r_idle_chain, ()),
    'mset-del-chains': (r_mset_del, ()),
    'keylb-moves': (r_keylb, ('--key-lb', 1)),
    'aof-rewrite': (r_aof, ('--appendonly', 'no', '--dir', '.')),
    'appendfsync-always': (r_fsync, ('--appendonly', 'yes', '--appendfsync', 'always', '--dir', '.')),
    'client-pause': (r_pause, ()),
    'busy-script': (r_script, ()),
    'kill-storms': (r_kill, ()),
    'm-hold-1s': (r_mhold, ()),
    'shutdown-gated': (r_shutdown, ()),
    'multikey-hot-writer': (r_mkread, ()),
}
INTENDED = {'idle-chain': 'none: the prober is paused so every owner sleeps between rounds',
            'client-pause': 'the 600 ms pause (WRITE): chain latency bound pause+250 ms',
            'busy-script': 'the 400 ms script on owner A: owner A excluded from chains and prober',
            'm-hold-1s': 'the 1 s prefix-M hold', 'kill-storms': 'per-client shard holds until release',
            'shutdown-gated': 'per-client shard hold kept through shutdown'}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True); p.add_argument('--output', required=True)
    p.add_argument('--cores', default='64-71'); p.add_argument('--port', type=int, default=22500)
    p.add_argument('--rows', action='append', choices=sorted(ROWS))
    p.add_argument('--load', choices=('both', 'on', 'off'), default='both')
    p.add_argument('--load-stall-ms', type=float, default=STALL_MS,
                   help='stall bound under background load (the idle bound is always 100 ms)')
    p.add_argument('--client-cores', default='', help='pin this process and its workers')
    p.add_argument('--mode', choices=('strict', 'default'), default='strict',
                   help='default: the same rows on the default executable (rows that need strict DEBUG are skipped)')
    a = p.parse_args(); out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    if a.client_cores: os.sched_setaffinity(0, set(cpu_list(a.client_cores)))
    loads = {'both': (False, True), 'on': (True,), 'off': (False,)}[a.load]
    results = []; failed = False
    strict_only = {'kill-storms', 'm-hold-1s', 'shutdown-gated', 'busy-script'}
    for name in a.rows or list(ROWS):
        fn, extra = ROWS[name]
        if a.mode == 'default' and name in strict_only: continue
        for load in loads:
            cell = out / f'{name}-{"load" if load else "idle"}'
            s = Server(Path(a.binary).resolve(), a.port, a.cores, cell, extra, strict=int(a.mode == 'strict'))
            row = dict(row=name, mode=a.mode, background_load=load, intended_hold=INTENDED.get(name, 'none'))
            bg = None
            try:
                x = Ctx(a, s, load, name); x.stopped = False
                bg = Background(a.port, x.probe_keys if name != 'busy-script' else x.probe_keys[1:], a.cores, load,
                                avoid=x.owners[0] if name == 'busy-script' else None)
                x.bg = bg
                t0 = time.monotonic(); r = fn(x)
                row.update(r); row['seconds'] = round(time.monotonic() - t0, 2)
                pr = bg.finish(); bg = None
                row['prober'] = pr
                stalls = [v for v in (r.get('worst_stall_ms'), None if x.stopped else pr['max_ms']) if v is not None]
                row['worst_stall_ms'] = max(stalls) if stalls else None
                bound = a.load_stall_ms if load else STALL_MS
                row['stall_bound_ms'] = bound
                row['pass'] = bool(r['functional']) and (row['worst_stall_ms'] is None or row['worst_stall_ms'] < bound)
                row['verdict'] = ('PASS' if row['pass'] else 'FAIL' if not r['functional'] else
                                  f"STALL {row['worst_stall_ms']} ms > {bound:.0f} ms")
            except BaseException:
                row['pass'] = False; row['error'] = traceback.format_exc()
            finally:
                if bg:
                    try: bg.finish()
                    except BaseException: pass
                if s.proc.poll() is None:
                    rc, took = s.stop(); row['server_returncode'] = rc
                    if rc != 0: row['pass'] = False
                else:
                    row.setdefault('server_returncode', s.proc.returncode)
            failed |= not row['pass']
            results.append(row)
            print(json.dumps({k: v for k, v in row.items() if k not in ('steps',)}, default=repr), flush=True)
            (out / 'rows.jsonl').open('a').write(json.dumps(row, default=repr) + '\n')
    (out / 'result.json').write_text(json.dumps(dict(rows=results, status='FAIL' if failed else 'PASS'),
                                                indent=1, default=repr) + '\n')
    return int(failed)


if __name__ == '__main__':
    raise SystemExit(main())
