#!/usr/bin/env python3
"""STRICTFIX8 item 3(b): EXEC seals its CLIENT TRACKING certificate (notify_tracking_commit, a
tracking-clock stamp) before its ticket draw (multi_execute.inc), so a read that runs after the seal
but at a cut that excludes the EXEC's write records a NEWER observation stamp than the write. The
write's invalidation, retired later with the older stamp, is then suppressed for that reader: the
client keeps a stale cached value with no invalidation.

  W: SET k old                                  (visible)
  T: HELLO 3, CLIENT TRACKING ON                (RESP3 push invalidations on T)
  hold: strict  DEBUG STRICT-M-HOLD on          (the EXEC decides at a ticket above M)
        default DEBUG ATOMIC-COMMIT-DELAY 600000 (the EXEC sits between ticket draw and publication)
  W: MULTI; SET k new; SET c 1; EXEC            (pipelined, no reply wait)
  T: GET k => old                               (the cut excludes the EXEC)
  release; W's replies
  T: any invalidation of k within 1.5 s?        FORBIDDEN when T read old and none arrives
Controls: read-before (T: GET k before the EXEC; the invalidation must arrive) and read-after (T:
GET k after the EXEC's reply: T read the new value, no invalidation owed).
Servers: LC_ALL=C, CPU-pinned, stopped by their own PID.
"""
import argparse
import json
from pathlib import Path
import select
import time
import _lib
from strictfix8_live import Server, pick_keys, dec, ENC


def drain_pushes(conn, seconds):
    """Every frame that arrives within `seconds` (pushes are decoded as lists)."""
    frames, deadline = [], time.monotonic() + seconds
    while True:
        left = deadline - time.monotonic()
        if left <= 0:
            return frames
        ready, _, _ = select.select([conn.sock], [], [], left)
        if not ready:
            return frames
        frames.append(dec(conn.read()))


def invalidated(frames, key):
    for f in frames:
        if isinstance(f, list) and f and f[0] == 'invalidate' and (f[1] is None or key in (f[1] or [])):
            return True
    return False


def trial(a, mode, rep, out):
    srv = Server(a.binary.resolve(), a.port, a.cores, out, a.strict, 1)
    row = dict(mode=mode, repeat=rep, pid=srv.proc.pid, engine=srv.engine)
    try:
        ctl, w, t = (_lib.Conn('127.0.0.1', a.port) for _ in range(3))
        k, c, _, _ = pick_keys(ctl, f'f8t{mode[:2]}{rep}')
        row['keys'] = dict(k=k, c=c)
        w.must('SET', k, 'old')
        t.must('HELLO', 3)
        row['tracking'] = dec(t.must('CLIENT', 'TRACKING', 'ON'))
        exec_frames = ENC('MULTI') + ENC('SET', k, 'new') + ENC('SET', c, '1') + ENC('EXEC')
        nreplies = 4
        if mode == 'held-publish':
            # The EXEC also publishes: its tracking invalidations go out in the IO phase.
            exec_frames = (ENC('MULTI') + ENC('SET', k, 'new') + ENC('SET', c, '1') +
                           ENC('PUBLISH', 'f8nochannel', 'm') + ENC('EXEC'))
            nreplies = 5
        if mode in ('held', 'held-publish'):
            if a.strict:
                ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
            else:
                ctl.must('DEBUG', 'ATOMIC-COMMIT-DELAY', 600000)
            w.raw(exec_frames)
            time.sleep(0.3 if a.strict else 0.15)
            row['get_during'] = dec(t.cmd('GET', k))
            if a.strict:
                ctl.must('DEBUG', 'STRICT-M-HOLD', 'off')
            row['writer'] = [dec(w.read()) for _ in range(nreplies)]
            if not a.strict:
                ctl.must('DEBUG', 'ATOMIC-COMMIT-DELAY', 0)
        elif mode == 'read-before':
            row['get_during'] = dec(t.cmd('GET', k))
            w.raw(exec_frames)
            row['writer'] = [dec(w.read()) for _ in range(4)]
        else:  # read-after
            w.raw(exec_frames)
            row['writer'] = [dec(w.read()) for _ in range(4)]
            row['get_during'] = dec(t.cmd('GET', k))
        frames = drain_pushes(t, 1.5)
        row['frames'] = frames
        row['invalidated_k'] = invalidated(frames, k)
        row['get_after'] = dec(t.cmd('GET', k))
        row['forbidden_missed_invalidation'] = bool(
            mode in ('held', 'held-publish', 'read-before') and row['get_during'] == 'old' and
            not row['invalidated_k'])
        row['control_ok'] = (mode in ('held', 'held-publish') or (mode == 'read-before' and row['invalidated_k']) or
                             (mode == 'read-after' and row['get_during'] == 'new'))
        for conn in (ctl, w, t):
            conn.close()
    finally:
        row['returncode'] = srv.stop()
    return row


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True, type=Path)
    p.add_argument('--label', required=True)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--cores', default='96-103')
    p.add_argument('--port', type=int, default=22630)
    p.add_argument('--repeat', type=int, default=3)
    p.add_argument('--strict', type=int, default=1)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    rows = []
    for mode in ('held', 'held-publish', 'read-before', 'read-after'):
        for rep in range(a.repeat):
            row = trial(a, mode, rep, a.output / f'{mode}-{rep}')
            row['label'] = a.label
            rows.append(row)
            print(json.dumps(row), flush=True)
    (a.output / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    summary = dict(label=a.label, strict=a.strict, trials=len(rows),
                   forbidden_missed_invalidation=sum(r['forbidden_missed_invalidation'] for r in rows),
                   controls_failed=sum(not r['control_ok'] for r in rows),
                   clean_exits=sum(r['returncode'] == 0 for r in rows))
    (a.output / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(json.dumps(summary))


if __name__ == '__main__':
    main()
