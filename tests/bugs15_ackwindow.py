#!/usr/bin/env python3
"""BUGS15 item 1, deterministic window: is a write acknowledged before its AOF record reaches the kernel?

The persistfix ACK-window hook (TOMO_AOF_ACK_WINDOW + DEBUG enabled): a write to a `persistfix:window:` key
arms its owner A; at A's next AOF pass A holds AFTER executing the write and BEFORE posting its staged
AOF bytes, until the driver touches `.release` or `.kill` (A raises SIGKILL). While A holds, the held
write's record cannot be posted, so it cannot be handed to the kernel: its reply must not arrive.

  plain  one connection sends W1 = SET persistfix:window:<k> v1 (owner A, not the AOF writer's thread)
  late   one connection pipelines W0 = SET <k0> v0 (another owner B) and W1 as above: the IO send gate
         that took its target for W0 and then served W1 once W0's record was written (the strict
         engine reserves W1's order slot after that target was taken)
Per attempt: wait until A holds, then up to --ack-wait s for W1's reply. A reply while A holds is a
VIOLATION (an acknowledged write whose record is not in the kernel): the driver touches `.kill`, reboots
the same AOF without the hook and records whether W1 survived (an acknowledged write lost at a process
crash). Otherwise `.release`, read the replies and try the next attempt (holders rotate, never the
writer's thread). PASS (--expect clean): no attempt shows a violation. --expect violation (the
negative-control): some attempt shows one. Servers: LC_ALL=C, CPU-pinned, stopped by their own PID
(SIGTERM) or the hook's SIGKILL.
rel21 (owner decision 3): the hold is a strict-engine guarantee. The default engine holds a write's
completion under appendfsync always only (as before bugs15), so a default-engine row with --fsync everysec
or no is INFORMATION ONLY: its violations are reported (status INFO, exit 0) and never gated, whatever
--expect says. Strict rows (any policy) and default always rows stay gated.
"""
import argparse
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _lib  # noqa: E402

ENC = _lib.encode


class Server:
    def __init__(self, a, root, log_name, hook):
        self.root, self.port = root, a.port
        root.mkdir(parents=True, exist_ok=True)
        self.window = root / 'window'
        env = {**os.environ, 'LC_ALL': 'C'}
        env.pop('TOMO_AOF_ACK_WINDOW', None)
        if hook:
            env['TOMO_AOF_ACK_WINDOW'] = str(self.window)
        args = ['--bind', '127.0.0.1', '--port', a.port, '--shards', 16, '--thread-mode', '1s',
                '--strict-order', a.strict, '--atomic', 1, '--key-lb', 0, '--client-lb', 0,
                '--protected-mode', 'no', '--appendonly', 'yes', '--appendfsync', a.fsync,
                '--save', '', '--auto-aof-rewrite-percentage', 0, '--enable-debug-command', 'yes',
                '--dir', str(root), '--net-io', a.net]
        self.argv = ['taskset', '-c', a.cores, str(a.binary.resolve()), *map(str, args)]
        self.log_path = root / log_name
        _lib.wait_port_bindable(a.port, timeout=30)
        self.log = self.log_path.open('w')
        self.proc = subprocess.Popen(self.argv, cwd=root, env=env, stdout=self.log,
                                     stderr=subprocess.STDOUT)
        try:
            _lib.wait_ready('127.0.0.1', a.port, process=self.proc, log_path=self.log_path,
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


def wait_until(pred, seconds, step=0.002):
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


class RawConn:
    """A raw socket for the attempt: SET replies are one-line simple strings, so complete replies
    are counted by CRLF without a buffered reader that a timeout would poison."""
    def __init__(self, port):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=30)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = b''

    def raw(self, payload):
        self.sock.sendall(payload)

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def replies_ready(conn, n, seconds):
    """Up to n complete one-line replies, waiting at most `seconds` in all; returns them."""
    got = []
    end = time.monotonic() + seconds
    while len(got) < n:
        while b'\r\n' in conn.buf and len(got) < n:
            line, conn.buf = conn.buf.split(b'\r\n', 1)
            got.append(line)
        if len(got) >= n:
            break
        left = end - time.monotonic()
        if left <= 0:
            break
        conn.sock.settimeout(left)
        try:
            data = conn.sock.recv(4096)
        except (socket.timeout, TimeoutError):
            break
        if not data:
            break
        conn.buf += data
    conn.sock.settimeout(30)
    return got


def run_case(a, case, out):
    root = out / case
    if root.exists():
        raise SystemExit(f'{root} exists')
    srv = Server(a, root, 'server-1.log', hook=True)
    row = dict(case=case, fsync=a.fsync, net=a.net, strict=a.strict, binary=str(a.binary),
               pid=srv.proc.pid, attempts=[])
    violation = None
    try:
        ctl = _lib.Conn('127.0.0.1', a.port)
        win = keys_by_owner(ctl, f'persistfix:window:bugs15{case}')
        oth = keys_by_owner(ctl, f'bugs15:{case}:o')
        owners = sorted(win)
        writer = None
        for attempt in range(a.attempts):
            for s in ('entered', 'release', 'kill'):
                srv.marker(s).unlink(missing_ok=True)
            cand = [o for o in owners if o != writer]
            holder = cand[attempt % len(cand)]
            w1key = win[holder].pop()
            others = [o for o in owners if o != holder]
            w0key = oth[others[attempt % len(others)]].pop()
            frames = (ENC('SET', w0key, 'v0') if case == 'late' else b'') + ENC('SET', w1key, 'v1')
            nrep = 2 if case == 'late' else 1
            conn = RawConn(a.port)
            t0 = time.monotonic()
            conn.raw(frames)
            entered = wait_until(lambda: srv.marker('entered').exists() and
                                 len(srv.marker('entered').read_text().split()) == 2, 5)
            rec = dict(attempt=attempt, w0=w0key if case == 'late' else None, w1=w1key,
                       entered=entered)
            if not entered:
                raise AssertionError(f'attempt {attempt}: owner never entered the window')
            producer, writer_tid = map(int, srv.marker('entered').read_text().split())
            rec.update(producer=producer, writer=writer_tid)
            writer = writer_tid
            if producer == writer_tid:
                rec['outcome'] = 'holder is the writer: released'
                srv.marker('release').touch()
                replies_ready(conn, nrep, 10)
                conn.close()
                row['attempts'].append(rec)
                continue
            got = replies_ready(conn, nrep, a.ack_wait)
            rec['replies_while_held'] = [r.decode() if isinstance(r, bytes) else repr(r) for r in got]
            rec['held_ms'] = round((time.monotonic() - t0) * 1000, 1)
            if len(got) == nrep:  # W1's reply (the last) arrived while its owner held it unposted
                rec['outcome'] = 'VIOLATION: W1 acknowledged while its record was unposted; killed'
                row['attempts'].append(rec)
                srv.marker('kill').touch()
                violation = dict(w1=w1key, w0=rec['w0'])
                break
            rec['outcome'] = 'no acknowledgement while held: released'
            srv.marker('release').touch()
            rest = replies_ready(conn, nrep - len(got), 10)
            rec['replies_after_release'] = [r.decode() if isinstance(r, bytes) else repr(r)
                                            for r in rest]
            conn.close()
            row['attempts'].append(rec)
        ctl.close()
        if violation:
            row['crash_returncode'] = srv.reap()
        else:
            row['stop_returncode'] = srv.stop()
    except BaseException:
        if srv.proc.poll() is None:
            srv.stop()
        raise
    row['violation'] = bool(violation)
    if violation:
        srv2 = Server(a, root, 'server-2.log', hook=False)
        try:
            c = _lib.Conn('127.0.0.1', a.port)
            v = c.cmd('GET', violation['w1'])
            row['w1_after_reload'] = v.decode() if isinstance(v, bytes) else v
            c.close()
        finally:
            row['reload_returncode'] = srv2.stop()
        row['acked_write_lost'] = row['w1_after_reload'] != 'v1'
    (root / 'row.json').write_text(json.dumps(row, indent=2))
    return row


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True, type=Path)
    p.add_argument('--label', required=True)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--cores', default='64-71')
    p.add_argument('--port', type=int, default=22540)
    p.add_argument('--fsync', default='everysec', choices=['always', 'everysec', 'no'])
    p.add_argument('--net', default='uring', choices=['uring', 'epoll'])
    p.add_argument('--strict', type=int, default=1)
    p.add_argument('--cases', default='plain,late')
    p.add_argument('--attempts', type=int, default=12)
    p.add_argument('--ack-wait', type=float, default=0.5)
    p.add_argument('--expect', default='clean', choices=['clean', 'violation'])
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    rows = []
    for case in a.cases.split(','):
        try:
            row = run_case(a, case, a.output)
        except Exception as error:  # noqa: BLE001
            row = dict(case=case, error=repr(error), violation=None)
        rows.append(row)
        print(json.dumps({k: row.get(k) for k in ('case', 'violation', 'acked_write_lost', 'error')}
                         | dict(attempts=len(row.get('attempts', [])))), flush=True)
    errors = [r for r in rows if r.get('violation') is None]
    violations = [r for r in rows if r.get('violation')]
    # rel21 (owner decision 3): only the strict engine holds everysec/no completions; a default-engine
    # everysec/no row is information only (reported, never gated), whatever --expect says.
    gated = a.strict != 0 or a.fsync == 'always'
    ok = not errors and (not violations if a.expect == 'clean' else bool(violations))
    status = ('PASS' if ok else 'FAIL') if gated else ('INFO' if not errors else 'FAIL')
    summary = dict(label=a.label, binary=str(a.binary), fsync=a.fsync, net=a.net, strict=a.strict,
                   expect=a.expect if gated else 'info', gated=gated, cases=len(rows),
                   errors=len(errors), violations=len(violations),
                   lost=sum(1 for r in violations if r.get('acked_write_lost')), status=status)
    (a.output / 'summary.json').write_text(json.dumps(dict(summary=summary, rows=rows), indent=2))
    print(json.dumps(summary))
    return 0 if status in ('PASS', 'INFO') else 1


if __name__ == '__main__':
    sys.exit(main())
