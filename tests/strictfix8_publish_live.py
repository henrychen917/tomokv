#!/usr/bin/env python3
"""STRICTFIX8 item 3(c): does an EXEC's PUBLISH reach a subscriber before the EXEC's writes are
visible? A message is causally after every write that precedes it in the transaction; a subscriber
that receives it and then reads must see those writes (MP over pub/sub).

  S: SUBSCRIBE ch
  hold: strict  DEBUG STRICT-M-HOLD on           (the EXEC decides at a ticket above M)
  W: MULTI; SET k new; SET c 1; PUBLISH ch m; EXEC   (pipelined, no reply wait)
  S: message within 1 s?  => O: GET k
  FORBIDDEN: S received m and O's later GET k returned old.
Control (no hold): S receives m, then O: GET k == new.
Servers: LC_ALL=C, CPU-pinned, stopped by their own PID.
"""
import argparse
import json
from pathlib import Path
import select
import time
import _lib
from strictfix8_live import Server, pick_keys, dec, ENC


def wait_message(conn, seconds):
    deadline = time.monotonic() + seconds
    while True:
        left = deadline - time.monotonic()
        if left <= 0:
            return None
        ready, _, _ = select.select([conn.sock], [], [], left)
        if not ready:
            return None
        frame = dec(conn.read())
        if isinstance(frame, list) and frame and frame[0] == 'message':
            return frame


def trial(a, mode, rep, out):
    srv = Server(a.binary.resolve(), a.port, a.cores, out, a.strict, 1)
    row = dict(mode=mode, repeat=rep, pid=srv.proc.pid, engine=srv.engine)
    try:
        ctl, w, s, o = (_lib.Conn('127.0.0.1', a.port) for _ in range(4))
        k, c, _, _ = pick_keys(ctl, f'f8p{mode[:2]}{rep}')
        ch = f'f8ch{rep}'
        row['keys'] = dict(k=k, c=c, channel=ch)
        w.must('SET', k, 'old')
        row['subscribe'] = dec(s.cmd('SUBSCRIBE', ch))
        frames = ENC('MULTI') + ENC('SET', k, 'new') + ENC('SET', c, '1') + ENC('PUBLISH', ch, 'm') + ENC('EXEC')
        nreplies = 5
        if mode == 'standalone':
            # A pipelined cross-owner MSET (a versioned group) and then a standalone PUBLISH.
            frames = ENC('MSET', k, 'new', c, '1') + ENC('PUBLISH', ch, 'm')
            nreplies = 2
        if mode in ('held', 'standalone'):
            ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
            w.raw(frames)
            message = wait_message(s, 1.0)
            row['message_during_hold'] = message is not None
            row['get_after_message'] = dec(o.cmd('GET', k)) if message else None
            ctl.must('DEBUG', 'STRICT-M-HOLD', 'off')
            if message is None:
                message = wait_message(s, 5.0)
                row['get_after_message'] = dec(o.cmd('GET', k)) if message else None
        else:
            w.raw(frames)
            message = wait_message(s, 5.0)
            row['message_during_hold'] = False
            row['get_after_message'] = dec(o.cmd('GET', k)) if message else None
        row['message'] = message
        row['writer'] = [dec(w.read()) for _ in range(nreplies)]
        row['forbidden_publish_before_visible'] = bool(message and row['get_after_message'] == 'old')
        row['control_ok'] = mode in ('held', 'standalone') or (message is not None and row['get_after_message'] == 'new')
        for conn in (ctl, w, s, o):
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
    p.add_argument('--port', type=int, default=22640)
    p.add_argument('--repeat', type=int, default=3)
    p.add_argument('--strict', type=int, default=1)
    p.add_argument('--modes', default='held,standalone,control')
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    rows = []
    for mode in a.modes.split(','):
        for rep in range(a.repeat):
            row = trial(a, mode, rep, a.output / f'{mode}-{rep}')
            row['label'] = a.label
            rows.append(row)
            print(json.dumps(row), flush=True)
    (a.output / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    summary = dict(label=a.label, strict=a.strict, trials=len(rows),
                   forbidden_publish_before_visible=sum(r['forbidden_publish_before_visible'] for r in rows),
                   messages_during_hold=sum(r['message_during_hold'] for r in rows),
                   controls_failed=sum(not r['control_ok'] for r in rows),
                   clean_exits=sum(r['returncode'] == 0 for r in rows))
    (a.output / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(json.dumps(summary))


if __name__ == '__main__':
    main()
