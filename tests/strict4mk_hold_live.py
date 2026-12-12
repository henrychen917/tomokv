#!/usr/bin/env python3
"""STRICT4MK item 4 live witness: the key-scoped hold of a keyed multi-key reader.

A connection pipelines `MGET a b` and a younger write while DEBUG STRICT-HOLD parks
its tasks on b's owner, so the MGET cannot finish. A younger write to a key the
MGET does not read (INCR c) must execute meanwhile (not held); a younger write
to a key it reads (INCR a) must not (held), and the MGET must return the old
values. Correctness only; LC_ALL=C boot, PID-owned server.
"""
import argparse
import json
from pathlib import Path
import select
import time
import _lib
from strict_boot import launch


def pick(ctl, tag):
    keys = [f's4hold:{tag}:{i}' for i in range(256)]
    places = _lib.shards_of(ctl, keys)
    chosen = []
    for key, place in zip(keys, places):
        if all(place[1] != other[1][1] for other in chosen):
            chosen.append((key, place))
        if len(chosen) == 3:
            break
    assert len(chosen) == 3, 'three distinct owners must arm'
    return [c[0] for c in chosen], [c[1][0] for c in chosen]


def quiet(conn):
    assert not select.select([conn.sock], [], [], 0.05)[0], 'held MGET reply escaped'


def witness(port, ctl, tag, same_key):
    (a, b, c), (sa, sb, sc) = pick(ctl, tag)
    for key in (a, b, c):
        ctl.must('SET', key, '0')
    reader = _lib.Conn('127.0.0.1', port)
    cid = reader.must('CLIENT', 'ID')
    ctl.must('DEBUG', 'STRICT-HOLD', cid, sb, 'on')
    target = a if same_key else c
    reader.raw(_lib.encode('MGET', a, b) + _lib.encode('INCR', target))
    observed = []
    deadline = time.monotonic() + (0.4 if same_key else 5.0)
    while time.monotonic() < deadline:
        value = ctl.must('GET', target)
        observed.append(value)
        if not same_key and value == b'1':
            break
        time.sleep(0.005)
    quiet(reader)
    ctl.must('DEBUG', 'STRICT-HOLD', cid, sb, 'off')
    mget = reader.read()
    incr = reader.read()
    reader.close()
    row = dict(name='younger same-key write held' if same_key else 'younger other-key write not held',
               keys=[a, b, c], shards=[sa, sb, sc], polls=len(observed), final_poll=repr(observed[-1]),
               mget=[repr(x) for x in mget], incr=incr)
    if same_key:
        ok = all(v == b'0' for v in observed) and mget == [b'0', b'0'] and incr == 1
    else:
        ok = observed[-1] == b'1' and mget == [b'0', b'0'] and incr == 1
    row['status'] = 'PASS' if ok else 'FAIL'
    print(json.dumps(row), flush=True)
    return row


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True); p.add_argument('--output', required=True)
    p.add_argument('--cores', default='0-7'); p.add_argument('--port', type=int, default=22040)
    p.add_argument('--reorder', type=int, default=0); p.add_argument('--read-local', type=int, default=0)
    p.add_argument('--repeat', type=int, default=4)
    a = p.parse_args(); out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    args = ['--port', a.port, '--shards', 16, '--thread-mode', '1s', '--strict-order', 1,
            '--atomic', 1, '--read-local', a.read_local, '--reorder', a.reorder,
            '--net-io', 'epoll', '--net-incoming-cpu', 0, '--key-lb', 0, '--client-lb', 0, '--save', '',
            '--enable-debug-command', 'yes']
    rows = []
    with launch(Path(a.binary).resolve(), args, a.cores, out, a.port):
        ctl = _lib.Conn('127.0.0.1', a.port)
        for i in range(a.repeat):
            rows.append(witness(a.port, ctl, f'o{i}', False))
            rows.append(witness(a.port, ctl, f's{i}', True))
        ctl.close()
    status = 'PASS' if all(r['status'] == 'PASS' for r in rows) else 'FAIL'
    (out / 'result.json').write_text(json.dumps(dict(status=status, rows=rows), indent=2) + '\n')
    return 0 if status == 'PASS' else 1


if __name__ == '__main__':
    raise SystemExit(main())
