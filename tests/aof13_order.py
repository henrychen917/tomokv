#!/usr/bin/env python3
"""strict13aof item 1: a strict-mode AOF crash image must restore a prefix of the commit order.

Deterministic crash image (the persistfix ACK-window hook: TOMO_AOF_ACK_WINDOW + DEBUG enabled).
A write to a `persistfix:window:` key arms its owner A; at A's next AOF pass A holds BEFORE posting
its staged AOF bytes (debug_ack_window), until the driver touches `.release` or `.kill` (SIGKILL).
In the strict engine a group fragment of such a key arms A too (strict13aof test seam).

  plain   one connection pipelines W1 = SET persistfix:window:a v1 (owner A, held unposted)
          and W2 = SET b v2 (owner C != A). Strict admits W2 once W1 is performed, so W2 is
          applied, posted and written while W1's bytes sit in A's producer.
  group   W1 = MSET persistfix:window:a v1 o v1 (A's fragment held, so no GCMT can be written),
          W2 = SET b v2.
  group2  W1 as in group, W2 = MSET b v2 d v2 (a later group whose fragments and GCMT drain first).

The driver waits until W2's key is in the AOF file, then touches `.kill`: A raises SIGKILL while
W1 is unwritten. Recovery boots without the hook. FORBIDDEN: any W2 key holds v2 while a W1 key
lacks v1 (the later write survived without the earlier one); also any W1 key present without the
others (atomicity). Writes acknowledged before the crash image must survive (durability).
The holder must not be the AOF writer's thread (the writer is an executor in 1s); keys are rerolled.

Negative-controls: the image before strict13aof (plain only: its group fragments do not arm the
hook) and the TOMO_AOF13_NC_NO_CUT image (this tree, reader cut disabled) must show FORBIDDEN rows.
Servers: LC_ALL=C, CPU-pinned, stopped by their own PID (SIGKILL by the hook, or SIGTERM).
"""
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _lib  # noqa: E402

ENC = _lib.encode


class Server:
    def __init__(self, binary, port, cores, root, log_name, fsync, net, strict, hook):
        self.root, self.port = root, port
        root.mkdir(parents=True, exist_ok=True)
        self.window = root / 'window'
        env = {**os.environ, 'LC_ALL': 'C'}
        env.pop('TOMO_AOF_ACK_WINDOW', None)
        if hook:
            env['TOMO_AOF_ACK_WINDOW'] = str(self.window)
        args = ['--bind', '127.0.0.1', '--port', port, '--shards', 16, '--thread-mode', '1s',
                '--strict-order', strict, '--atomic', 1, '--key-lb', 0, '--client-lb', 0,
                '--protected-mode', 'no', '--appendonly', 'yes', '--appendfsync', fsync,
                '--save', '', '--auto-aof-rewrite-percentage', 0, '--enable-debug-command', 'yes',
                '--dir', str(root), '--net-io', net]
        self.argv = ['taskset', '-c', cores, str(binary), *map(str, args)]
        self.log_path = root / log_name
        _lib.wait_port_bindable(port, timeout=30)
        self.log = self.log_path.open('w')
        self.proc = subprocess.Popen(self.argv, cwd=root, env=env, stdout=self.log,
                                     stderr=subprocess.STDOUT)
        try:
            _lib.wait_ready('127.0.0.1', port, process=self.proc, log_path=self.log_path,
                            timeout=60).close()
        except BaseException:
            self.stop()
            raise

    def marker(self, suffix):
        return Path(f'{self.window}.{suffix}')

    def stop(self, timeout=30):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
        try:
            self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.log.close()
        return self.proc.returncode

    def reap(self, timeout=20):
        try:
            self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.log.close()
        return self.proc.returncode


def aof_bytes(root):
    out = b''
    d = root / 'appendonlydir'
    if d.is_dir():
        for p in sorted(d.iterdir()):
            if p.name.endswith('.tomo'):
                out += p.read_bytes()
    return out


def wait_until(pred, seconds, step=0.005):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if pred():
            return True
        time.sleep(step)
    return pred()


def keys_by_owner(conn, prefix, count=512):
    keys = [f'{prefix}:{i}' for i in range(count)]
    owners = {}
    for key, (_, owner) in zip(keys, _lib.shards_of(conn, keys)):
        owners.setdefault(owner, []).append(key)
    return owners


def trial(a, case, rep, out):
    root = out / f'{case}-{rep}'
    if root.exists():
        raise SystemExit(f'{root} exists')
    srv = Server(a.binary.resolve(), a.port, a.cores, root, 'server-1.log', a.fsync, a.net,
                 a.strict, hook=True)
    row = dict(case=case, repeat=rep, fsync=a.fsync, net=a.net, strict=a.strict,
               binary=str(a.binary), pid=srv.proc.pid)
    acked = {}
    try:
        ctl = _lib.Conn('127.0.0.1', a.port)
        for i in range(32):  # acknowledged before the crash image: must survive
            key = f'aof13:acked:{rep}:{i}'
            assert ctl.must('SET', key, 'acked') == b'OK'
            acked[key] = 'acked'
        win = keys_by_owner(ctl, f'persistfix:window:{case}{rep}')
        oth = keys_by_owner(ctl, f'aof13:{case}{rep}:o')
        aft = keys_by_owner(ctl, f'aof13:{case}{rep}:b')
        dd = keys_by_owner(ctl, f'aof13:{case}{rep}:d')
        owners = sorted(win)
        writer = None
        done = False
        attempts = []
        for attempt in range(a.attempts):
            for s in ('entered', 'release', 'kill'):
                srv.marker(s).unlink(missing_ok=True)
            cand = [o for o in owners if o != writer]
            holder = cand[attempt % len(cand)]
            others = [o for o in owners if o != holder]
            w1key = win[holder].pop()
            okey = oth[others[attempt % len(others)]].pop()
            bkey = aft[others[(attempt + 1) % len(others)]].pop()
            dkey = dd[others[(attempt + 2) % len(others)]].pop()
            if case == 'plain':
                w1 = {w1key: 'v1'}
                frames = ENC('SET', w1key, 'v1')
            else:
                w1 = {w1key: 'v1', okey: 'v1'}
                frames = ENC('MSET', w1key, 'v1', okey, 'v1')
            w2 = {bkey: 'v2'} if case != 'group2' else {bkey: 'v2', dkey: 'v2'}
            frames += ENC('SET', bkey, 'v2') if case != 'group2' else ENC('MSET', bkey, 'v2', dkey, 'v2')
            conn = _lib.Conn('127.0.0.1', a.port)
            conn.raw(frames)
            entered = wait_until(lambda: srv.marker('entered').exists() and
                                 len(srv.marker('entered').read_text().split()) == 2, 5)
            rec = dict(attempt=attempt, w1=w1, w2=w2, entered=entered)
            if not entered:
                rec['outcome'] = 'never held'
                attempts.append(rec)
                raise AssertionError(f'attempt {attempt}: owner never entered the window')
            producer, writer_tid = map(int, srv.marker('entered').read_text().split())
            rec.update(producer=producer, writer=writer_tid)
            writer = writer_tid
            if producer == writer_tid:
                rec['outcome'] = 'holder is the writer: released'
                srv.marker('release').touch()
                for _ in range(2):
                    conn.read()
                conn.close()
                acked.update(w1)
                acked.update(w2)
                attempts.append(rec)
                continue
            needles = [k.encode() for k in w2]
            written = wait_until(lambda: all(n in aof_bytes(root) for n in needles), a.window_s)
            rec['w2_in_file_before_kill'] = written
            if not written:
                rec['outcome'] = 'W2 not written while held: released'
                srv.marker('release').touch()
                for _ in range(2):
                    conn.read()
                conn.close()
                acked.update(w1)
                acked.update(w2)
                attempts.append(rec)
                continue
            rec['w1_in_file_before_kill'] = [k.encode() in aof_bytes(root) for k in w1]
            srv.marker('kill').touch()
            rec['outcome'] = 'killed with W2 written and W1 held'
            attempts.append(rec)
            row.update(w1=w1, w2=w2)
            done = True
            break
        row['attempts'] = attempts
        if not done:
            raise AssertionError('no attempt produced the crash image')
        rc = srv.reap()
        row['crash_returncode'] = rc
        ctl.close()
    except BaseException:
        if srv.proc.poll() is None:
            srv.stop()
        raise
    (root / 'pre-reload.json').write_text(json.dumps(row, indent=2))
    # Recovery: no hook.
    srv2 = Server(a.binary.resolve(), a.port, a.cores, root, 'server-2.log', a.fsync, a.net,
                  a.strict, hook=False)
    try:
        c = _lib.Conn('127.0.0.1', a.port)
        got = {}
        for key in list(row['w1']) + list(row['w2']) + list(acked):
            v = c.cmd('GET', key)
            got[key] = v.decode() if isinstance(v, bytes) else v
        c.close()
    finally:
        row['reload_returncode'] = srv2.stop()
    row['reload'] = got
    w1_present = [got[k] == v for k, v in row['w1'].items()]
    w2_present = [got[k] == v for k, v in row['w2'].items()]
    row['w1_present'], row['w2_present'] = w1_present, w2_present
    row['forbidden_w2_without_w1'] = any(w2_present) and not all(w1_present)
    row['forbidden_torn_w1'] = any(w1_present) and not all(w1_present)
    row['forbidden_torn_w2'] = any(w2_present) and not all(w2_present)
    row['lost_acked'] = sorted(k for k, v in acked.items() if got.get(k) != v)
    row['forbidden'] = (row['forbidden_w2_without_w1'] or row['forbidden_torn_w1'] or
                        row['forbidden_torn_w2'] or bool(row['lost_acked']))
    log = (root / 'server-2.log').read_text(errors='replace')
    row['reload_warnings'] = [l for l in log.splitlines() if 'AOF warning' in l]
    (root / 'row.json').write_text(json.dumps(row, indent=2))
    return row


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True, type=Path)
    p.add_argument('--label', required=True)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--cores', default='64-71')
    p.add_argument('--port', type=int, default=22510)
    p.add_argument('--fsync', default='always', choices=['always', 'everysec'])
    p.add_argument('--net', default='uring', choices=['uring', 'epoll'])
    p.add_argument('--strict', type=int, default=1)
    p.add_argument('--cases', default='plain,group,group2')
    p.add_argument('--repeat', type=int, default=3)
    p.add_argument('--attempts', type=int, default=12)
    p.add_argument('--window-s', type=float, default=3.0)
    p.add_argument('--expect', default='prefix', choices=['prefix', 'violation'],
                   help='prefix: every row must be clean; violation: negative-control, every '
                        'row must show the forbidden image')
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    rows = []
    for case in a.cases.split(','):
        for rep in range(a.repeat):
            try:
                row = trial(a, case, rep, a.output)
            except Exception as error:  # a trial that produced no image is a failed row
                row = dict(case=case, repeat=rep, error=repr(error), forbidden=None)
            rows.append(row)
            print(json.dumps({k: row.get(k) for k in ('case', 'repeat', 'forbidden', 'error',
                                                      'forbidden_w2_without_w1', 'lost_acked',
                                                      'reload_warnings')}), flush=True)
    errors = [r for r in rows if r.get('forbidden') is None]
    forbidden = [r for r in rows if r.get('forbidden')]
    if a.expect == 'prefix':
        ok = not errors and not forbidden
    else:
        ok = not errors and len(forbidden) == len(rows)
    summary = dict(label=a.label, binary=str(a.binary), fsync=a.fsync, net=a.net,
                   strict=a.strict, expect=a.expect, rows=len(rows), errors=len(errors),
                   forbidden=len(forbidden), status='PASS' if ok else 'FAIL')
    (a.output / 'summary.json').write_text(json.dumps(dict(summary=summary, rows=rows), indent=2))
    print(json.dumps(summary))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
