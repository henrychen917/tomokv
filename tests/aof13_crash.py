#!/usr/bin/env python3
"""strict13aof item 1 crash campaign: kill -9 a strict server during pipelined MSET/SET load from
many connections, reload its AOF, and check that the restored data is a prefix of the commit order.

Load (per trial, fresh directory): W writer connections, each with K own keys; writer c's n-th
write is SET (one own key) or MSET (2-4 own keys), every key it writes getting the value "c:n";
writes are pipelined DEPTH deep. O observer connections each loop: GET a random writer key (a
performed write "c:s"), then SET a fresh key obs:<o>:<m> to what it read (a write that observed
c's write s). After a random load time the server is killed with SIGKILL; the load stops; the
server reboots on the same AOF and every key is read.

Checks (any failure is a FORBIDDEN row):
  prefix     for each writer c, with S = the largest n restored in any of its keys, its keys hold
             exactly the state after its writes 0..S (no write present without every earlier one;
             MSETs whole; each key the value of the prefix)
  observed   every restored obs:<o>:<m> = "c:s" has s <= S(c) (a write that observed s survives
             only with s); every observer's restored keys are a prefix m = 0..M of its writes
  durable    every write acknowledged before the kill is restored (n < replies(c) => n <= S(c))
bugs15: --require-acked makes an acknowledged write lost under everysec/no FORBIDDEN too (a process
crash must not lose an acknowledged write under any policy: its record reached the kernel before
the reply); --durable-only (the default engine, which promises no cross-shard commit-order prefix)
keeps only the durable/acknowledged checks FORBIDDEN and reports prefix/observed rows as info.
rel21 (owner decision 3): the acknowledged-write hold under everysec/no is a strict-engine guarantee
(the default engine holds completions under always only, as before bugs15): with --strict 0 an
acknowledged write lost under everysec/no is reported (acked_lost_*) and never FORBIDDEN, even with
--require-acked; a default-engine everysec/no row run with --durable-only has no gated check left, so its
status is INFO (exit 0) unless the harness failed. Strict rows and every always row stay gated.
Servers: LC_ALL=C, CPU-pinned, killed (SIGKILL) or stopped (SIGTERM) by their own PID.
"""
import argparse
import json
import os
from pathlib import Path
import random
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _lib  # noqa: E402

ENC = _lib.encode


def boot(a, root, log_name):
    root.mkdir(parents=True, exist_ok=True)
    args = ['--bind', '127.0.0.1', '--port', a.port, '--shards', a.shards, '--thread-mode', '1s',
            '--strict-order', a.strict, '--atomic', 1, '--protected-mode', 'no',
            '--appendonly', 'yes', '--appendfsync', a.fsync, '--save', '',
            '--auto-aof-rewrite-percentage', a.auto_rewrite, '--auto-aof-rewrite-min-size',
            a.rewrite_min, '--enable-debug-command', 'yes', '--dir', str(root),
            '--net-io', a.net, '--read-local', a.read_local, '--reorder', a.reorder,
            '--databases', a.databases]
    argv = ['taskset', '-c', a.cores, str(a.binary.resolve()), *map(str, args)]
    _lib.wait_port_bindable(a.port, timeout=30)
    log = (root / log_name).open('w')
    proc = subprocess.Popen(argv, cwd=root, env={**os.environ, 'LC_ALL': 'C'}, stdout=log,
                            stderr=subprocess.STDOUT)
    try:
        _lib.wait_ready('127.0.0.1', a.port, process=proc, log_path=root / log_name,
                        timeout=120).close()
    except BaseException:
        if proc.poll() is None:
            proc.kill()
        proc.wait()
        log.close()
        raise
    return proc, log, argv


class Writer(threading.Thread):
    def __init__(self, a, c, rng, stop):
        super().__init__(daemon=True)
        self.a, self.c, self.rng, self.stop = a, c, rng, stop
        self.keys = [f'w{c}:k{j}' for j in range(a.keys)]
        self.db = c % a.databases
        self.ops = []      # n -> keys written
        self.replies = 0   # acknowledged prefix
        self.error = None

    def run(self):
        try:
            conn = _lib.Conn('127.0.0.1', self.a.port, timeout=30)
            if self.db:
                assert conn.must('SELECT', self.db) == b'OK'
            while not self.stop.is_set():
                frames = []
                for _ in range(self.a.depth):
                    n = len(self.ops)
                    val = f'{self.c}:{n}'
                    if self.rng.random() < self.a.mset:
                        ks = self.rng.sample(self.keys, self.rng.randint(2, min(4, len(self.keys))))
                        args = ['MSET']
                        for k in ks:
                            args += [k, val]
                    else:
                        ks = [self.rng.choice(self.keys)]
                        args = ['SET', ks[0], val]
                    self.ops.append(ks)
                    frames.append(ENC(*args))
                conn.raw(b''.join(frames))
                for _ in frames:
                    r = conn.read()
                    if r != b'OK':
                        raise AssertionError(f'writer {self.c}: {r!r}')
                    self.replies += 1
        except (EOFError, OSError, ConnectionError, socket.timeout):
            pass  # the kill
        except Exception as error:  # noqa: BLE001
            self.error = repr(error)


class Observer(threading.Thread):
    def __init__(self, a, o, rng, stop, writers):
        super().__init__(daemon=True)
        self.a, self.o, self.rng, self.stop, self.writers = a, o, rng, stop, writers
        self.sent = []     # m -> observed value
        self.replies = 0
        self.error = None

    def run(self):
        try:
            conn = _lib.Conn('127.0.0.1', self.a.port, timeout=30)
            db = 0
            while not self.stop.is_set():
                w = self.rng.choice(self.writers)
                if w.db != db:
                    assert conn.must('SELECT', w.db) == b'OK'
                    db = w.db
                v = conn.cmd('GET', self.rng.choice(w.keys))
                if not isinstance(v, bytes):
                    continue
                m = len(self.sent)
                self.sent.append(v.decode())
                if db:
                    assert conn.must('SELECT', 0) == b'OK'
                    db = 0
                r = conn.cmd('SET', f'obs:{self.o}:{m}', v)
                if r != b'OK':
                    raise AssertionError(f'observer {self.o}: {r!r}')
                self.replies += 1
        except (EOFError, OSError, ConnectionError, socket.timeout):
            pass
        except Exception as error:  # noqa: BLE001
            self.error = repr(error)


def trial(a, t, out):
    root = out / f't{t:03d}'
    if root.exists():
        raise SystemExit(f'{root} exists')
    rng = random.Random(a.seed * 1000 + t)
    proc, log, argv = boot(a, root, 'server-1.log')
    row = dict(trial=t, pid=proc.pid, argv=argv)
    stop = threading.Event()
    writers = [Writer(a, c, random.Random(rng.random()), stop) for c in range(a.writers)]
    observers = [Observer(a, o, random.Random(rng.random()), stop, writers)
                 for o in range(a.observers)]
    try:
        for th in writers + observers:
            th.start()
        load_ms = rng.randint(a.load_ms_min, a.load_ms_max)
        row['load_ms'] = load_ms
        time.sleep(load_ms / 1000)
        os.kill(proc.pid, signal.SIGKILL)
        row['crash_returncode'] = proc.wait(timeout=30)
    finally:
        stop.set()
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        log.close()
    for th in writers + observers:
        th.join(timeout=30)
    row['load_errors'] = [th.error for th in writers + observers if th.error]
    row['writes_sent'] = sum(len(w.ops) for w in writers)
    row['writes_acked'] = sum(w.replies for w in writers)
    row['observer_writes_acked'] = sum(o.replies for o in observers)
    proc2, log2, _ = boot(a, root, 'server-2.log')
    try:
        conn = _lib.Conn('127.0.0.1', a.port, timeout=60)
        restored = {}
        for w in writers:
            if w.db:
                conn.must('SELECT', w.db)
            vals = conn.cmd('MGET', *w.keys)
            restored[w.c] = [v.decode() if isinstance(v, bytes) else None for v in vals]
            if w.db:
                conn.must('SELECT', 0)
        obs = {}
        for o in observers:
            names = [f'obs:{o.o}:{m}' for m in range(len(o.sent))]
            vals = conn.cmd('MGET', *names) if names else []
            obs[o.o] = [v.decode() if isinstance(v, bytes) else None for v in vals]
        conn.close()
    finally:
        if proc2.poll() is None:
            proc2.send_signal(signal.SIGTERM)
        try:
            row['reload_returncode'] = proc2.wait(timeout=60)
        except subprocess.TimeoutExpired:
            proc2.kill()
            row['reload_returncode'] = proc2.wait()
        log2.close()
    violations = []
    cut = {}
    for w in writers:
        vals = restored[w.c]
        present = [int(v.split(':')[1]) for v in vals if v is not None]
        S = max(present) if present else -1
        cut[w.c] = S
        expect = [None] * len(w.keys)
        index = {k: i for i, k in enumerate(w.keys)}
        for n in range(S + 1):
            for k in w.ops[n]:
                expect[index[k]] = f'{w.c}:{n}'
        if [v for v in vals] != expect:
            violations.append(dict(kind='prefix', writer=w.c, S=S, restored=vals, expected=expect))
        if S < w.replies - 1:
            violations.append(dict(kind='durable' if a.fsync == 'always' else 'acked-lost-everysec',
                                   writer=w.c, S=S, acked=w.replies))
    for o in observers:
        vals = obs[o.o]
        last = -1
        for m, v in enumerate(vals):
            if v is None:
                continue
            if m != last + 1:
                violations.append(dict(kind='observer-prefix', observer=o.o, missing=last + 1,
                                       present=m))
            last = m
            c, s = map(int, v.split(':'))
            if s > cut[c]:
                violations.append(dict(kind='observed', observer=o.o, m=m, observed=v,
                                       writer_cut=cut[c]))
        if last < o.replies - 1:
            violations.append(dict(kind='durable-observer' if a.fsync == 'always'
                                   else 'acked-lost-everysec', observer=o.o, last=last,
                                   acked=o.replies))
    # Under everysec an acknowledged write can be lost at a process crash on the image before
    # strict13aof too (reported, not forbidden: the required checks are prefix and per-key).
    # bugs15: --require-acked makes it FORBIDDEN; --durable-only keeps only the durability kinds.
    row['acked_lost_everysec'] = sum(1 for v in violations if v['kind'] == 'acked-lost-everysec')
    row['acked_lost_writes'] = sum(max(0, v['acked'] - 1 - v.get('S', v.get('last', -1)))
                                   for v in violations if v['kind'] == 'acked-lost-everysec')
    durable_kinds = ('durable', 'durable-observer', 'acked-lost-everysec')
    row['info_kinds'] = sorted({v['kind'] for v in violations if v['kind'] not in durable_kinds}) \
        if a.durable_only else []
    violations = [v for v in violations if v['kind'] != 'acked-lost-everysec'] + \
        [v for v in violations if v['kind'] == 'acked-lost-everysec']
    row['violations'] = violations
    row['writer_cut_total'] = sum(cut[c] + 1 for c in cut)
    log_text = (root / 'server-2.log').read_text(errors='replace')
    row['reload_warnings'] = [l for l in log_text.splitlines() if 'AOF warning' in l]
    forbidden_kinds = {v['kind'] for v in violations}
    # rel21 (owner decision 3): --require-acked gates the strict engine only.
    if not a.require_acked or a.strict == 0:
        forbidden_kinds.discard('acked-lost-everysec')
    if a.durable_only:
        forbidden_kinds &= set(durable_kinds)
    row['forbidden'] = bool(forbidden_kinds)
    (root / 'row.json').write_text(json.dumps(row, indent=2))
    if not a.keep:
        aof = root / 'appendonlydir'
        if aof.is_dir() and not row['forbidden']:
            shutil.rmtree(aof)  # also the rewrite quarantine directories
    return row


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True, type=Path)
    p.add_argument('--label', required=True)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--cores', default='64-71')
    p.add_argument('--port', type=int, default=22520)
    p.add_argument('--fsync', default='always', choices=['always', 'everysec', 'no'])
    p.add_argument('--net', default='uring', choices=['uring', 'epoll'])
    p.add_argument('--strict', type=int, default=1)
    p.add_argument('--read-local', type=int, default=0)
    p.add_argument('--reorder', type=int, default=0)
    p.add_argument('--shards', type=int, default=16)
    p.add_argument('--databases', type=int, default=1)
    p.add_argument('--auto-rewrite', type=int, default=0)
    p.add_argument('--rewrite-min', default='64mb')
    p.add_argument('--trials', type=int, default=20)
    p.add_argument('--writers', type=int, default=24)
    p.add_argument('--observers', type=int, default=4)
    p.add_argument('--keys', type=int, default=6)
    p.add_argument('--depth', type=int, default=16)
    p.add_argument('--mset', type=float, default=0.5)
    p.add_argument('--load-ms-min', type=int, default=400)
    p.add_argument('--load-ms-max', type=int, default=1600)
    p.add_argument('--seed', type=int, default=13)
    p.add_argument('--keep', action='store_true')
    p.add_argument('--require-acked', action='store_true',
                   help='bugs15: an acknowledged write lost under everysec/no is FORBIDDEN '
                        '(rel21: strict engine only; with --strict 0 it is reported, not gated)')
    p.add_argument('--durable-only', action='store_true',
                   help='bugs15: only durability kinds are FORBIDDEN (default engine)')
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    rows = []
    for t in range(a.trials):
        try:
            row = trial(a, t, a.output)
        except Exception as error:  # noqa: BLE001
            row = dict(trial=t, error=repr(error), forbidden=None)
        rows.append(row)
        print(json.dumps({k: row.get(k) for k in ('trial', 'forbidden', 'error', 'writes_sent',
                                                  'writes_acked', 'writer_cut_total',
                                                  'reload_warnings')}), flush=True)
        if row.get('violations'):
            print(json.dumps(row['violations'][:3]), flush=True)
    errors = [r for r in rows if r.get('forbidden') is None]
    forbidden = [r for r in rows if r.get('forbidden')]
    cuts = sum(1 for r in rows if r.get('reload_warnings'))
    # rel21 (owner decision 3): a default-engine everysec/no row with --durable-only gates nothing.
    informational = a.strict == 0 and a.fsync in ('everysec', 'no') and a.durable_only
    status = 'FAIL' if errors or forbidden else ('INFO' if informational else 'PASS')
    summary = dict(label=a.label, binary=str(a.binary), fsync=a.fsync, net=a.net,
                   strict=a.strict, read_local=a.read_local, reorder=a.reorder,
                   databases=a.databases, auto_rewrite=a.auto_rewrite, trials=len(rows),
                   errors=len(errors), forbidden=len(forbidden), trials_with_cut=cuts,
                   writes_sent=sum(r.get('writes_sent', 0) for r in rows),
                   writes_acked=sum(r.get('writes_acked', 0) for r in rows),
                   acked_lost_everysec=sum(r.get('acked_lost_everysec', 0) for r in rows),
                   trials_with_acked_lost_everysec=sum(1 for r in rows
                                                       if r.get('acked_lost_everysec')),
                   acked_lost_writes=sum(r.get('acked_lost_writes', 0) for r in rows),
                   require_acked=a.require_acked, durable_only=a.durable_only,
                   acked_gated=a.require_acked and a.strict != 0,
                   info_kind_trials=sum(1 for r in rows if r.get('info_kinds')),
                   status=status)
    (a.output / 'summary.json').write_text(json.dumps(dict(summary=summary, rows=rows), indent=2))
    print(json.dumps(summary))
    return 0 if summary['status'] in ('PASS', 'INFO') else 1


if __name__ == '__main__':
    sys.exit(main())
