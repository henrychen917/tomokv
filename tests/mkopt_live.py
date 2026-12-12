#!/usr/bin/env python3
"""MKOPT live witnesses on the lean optimistic strict reader (prototype A). Correctness only.

remote-forced: connection R pipelines MGET a b; DEBUG STRICT-HOLD parks R's task on b's shard
after a's owner has read a=0. Connection W then performs SET a 1 and SET b 1 (strict order: b's
write is performed only after a's). Releasing the hold lets b's fragment read b=1; round 2 must
see a's change mark move and retry, so the reply is [1, 1], never [0, 1] (MGET-b-a), and INFO
strict_mkread_retries moves. A seeded defect that skips round 2 returns [0, 1].

hold: while R's MGET a b is parked, R's pipelined MSET c 1 d 1 (other keys) executes, R's
pipelined MGET c d (other keys) is accepted (strict_mkread_lean_* moves), and R's pipelined
MSET d 2 a 2 (shares a) is held until the MGET finished; the MGET returns [0, 0].

LC_ALL=C boot, PID-owned server (strict_boot.launch), every client pinned by the caller.
"""
import argparse
import json
from pathlib import Path
import select
import time
import _lib
from strict_boot import launch


def counters(ctl):
    table = _lib.info(ctl)
    names = ('strict_mkread_attempts', 'strict_mkread_retries', 'strict_mkread_fallbacks',
             'strict_mkread_lean_single', 'strict_mkread_lean_remote', 'strict_mkread_lean_owner')
    for name in names:
        assert name in table, f'INFO has no {name}: the witness cannot prove its mechanism'
    return {name: int(table[name]) for name in names}


def pick(ctl, tag, count, avoid_shard=None):
    keys = [f'mkopt:{tag}:{i}' for i in range(512)]
    places = _lib.shards_of(ctl, keys)
    chosen = []
    for key, place in zip(keys, places):
        if place[0] == avoid_shard:
            continue
        if all(place[0] != other[1][0] and place[1] != other[1][1] for other in chosen):
            chosen.append((key, place))
        if len(chosen) == count:
            break
    assert len(chosen) == count, 'distinct shards and owners must arm'
    return [c[0] for c in chosen], [c[1][0] for c in chosen]


def quiet(conn):
    assert not select.select([conn.sock], [], [], 0.05)[0], 'held MGET reply escaped'


def remote_forced(port, ctl, tag):
    (a, b), (sa, sb) = pick(ctl, tag, 2)
    ctl.must('SET', a, '0')
    ctl.must('SET', b, '0')
    reader = _lib.Conn('127.0.0.1', port)
    writer = _lib.Conn('127.0.0.1', port)
    cid = reader.must('CLIENT', 'ID')
    before = counters(ctl)
    ctl.must('DEBUG', 'STRICT-HOLD', cid, sb, 'on')
    reader.raw(_lib.encode('MGET', a, b))
    time.sleep(0.2)  # a's owner has run its fragment (FIFO before W's SET a below)
    writer.must('SET', a, '1')
    writer.must('SET', b, '1')
    quiet(reader)
    ctl.must('DEBUG', 'STRICT-HOLD', cid, sb, 'off')
    reply = reader.read()
    after = counters(ctl)
    reader.close()
    writer.close()
    row = dict(name='remote-forced', keys=[a, b], shards=[sa, sb], mget=[repr(x) for x in reply],
               retries=after['strict_mkread_retries'] - before['strict_mkread_retries'],
               attempts=after['strict_mkread_attempts'] - before['strict_mkread_attempts'],
               remote=after['strict_mkread_lean_remote'] - before['strict_mkread_lean_remote'])
    ok = reply == [b'1', b'1'] and row['retries'] >= 1 and row['attempts'] >= 2
    row['forbidden'] = reply == [b'0', b'1']
    row['status'] = 'PASS' if ok else 'FAIL'
    print(json.dumps(row), flush=True)
    return row


def hold(port, ctl, tag):
    (a, b), (sa, sb) = pick(ctl, tag + 'ab', 2)
    (c, d), (sc, sd) = pick(ctl, tag + 'cd', 2, avoid_shard=sb)
    for key in (a, b, c, d):
        ctl.must('SET', key, '0')
    reader = _lib.Conn('127.0.0.1', port)
    cid = reader.must('CLIENT', 'ID')
    before = counters(ctl)
    ctl.must('DEBUG', 'STRICT-HOLD', cid, sb, 'on')
    reader.raw(_lib.encode('MGET', a, b) + _lib.encode('MSET', c, '1', d, '1') +
               _lib.encode('MGET', c, d) + _lib.encode('MSET', d, '2', a, '2'))
    disjoint_mset = disjoint_mget = False
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline and not (disjoint_mset and disjoint_mget):
        disjoint_mset = disjoint_mset or ctl.must('GET', c) == b'1'
        now = counters(ctl)
        # Accepted lean attempts (INFO's own synthetic reads never count here): only the younger
        # MGET c d can be accepted while MGET a b is parked.
        accepted = sum(now[k] - before[k] for k in ('strict_mkread_lean_single',
                       'strict_mkread_lean_remote', 'strict_mkread_lean_owner'))
        disjoint_mget = accepted >= 1
        time.sleep(0.005)
    held = []
    end = time.monotonic() + 0.3
    while time.monotonic() < end:
        held.append((ctl.must('GET', a), ctl.must('GET', d)))
        time.sleep(0.01)
    quiet(reader)
    ctl.must('DEBUG', 'STRICT-HOLD', cid, sb, 'off')
    replies = [reader.read() for _ in range(4)]
    final = (ctl.must('GET', a), ctl.must('GET', d))
    reader.close()
    row = dict(name='hold', keys=[a, b, c, d], shards=[sa, sb, sc, sd],
               disjoint_mset_executed=disjoint_mset, disjoint_mget_dispatched=disjoint_mget,
               shared_mset_held=all(x == (b'0', b'1') for x in held), polls=len(held),
               replies=[repr(x) for x in replies], final=[repr(x) for x in final])
    ok = (disjoint_mset and disjoint_mget and row['shared_mset_held'] and
          replies[0] == [b'0', b'0'] and replies[1] in (b'OK', 'OK') and
          replies[2] == [b'1', b'1'] and replies[3] in (b'OK', 'OK') and final == (b'2', b'2'))
    row['status'] = 'PASS' if ok else 'FAIL'
    print(json.dumps(row), flush=True)
    return row


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True); p.add_argument('--output', required=True)
    p.add_argument('--cores', default='0-7'); p.add_argument('--port', type=int, default=22060)
    p.add_argument('--reorder', type=int, default=0); p.add_argument('--read-local', type=int, default=0)
    p.add_argument('--net', choices=('uring', 'epoll'), default='epoll')
    p.add_argument('--repeat', type=int, default=4)
    p.add_argument('--rows', default='remote-forced,hold')
    a = p.parse_args(); out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    args = ['--port', a.port, '--shards', 16, '--thread-mode', '1s', '--strict-order', 1,
            '--atomic', 1, '--read-local', a.read_local, '--reorder', a.reorder,
            '--net-io', a.net, '--net-incoming-cpu', 0, '--key-lb', 0, '--client-lb', 0, '--save', '',
            '--enable-debug-command', 'yes']
    rows = []
    selected = a.rows.split(',')
    with launch(Path(a.binary).resolve(), args, a.cores, out, a.port):
        ctl = _lib.Conn('127.0.0.1', a.port)
        for i in range(a.repeat):
            if 'remote-forced' in selected: rows.append(remote_forced(a.port, ctl, f'r{i}'))
            if 'hold' in selected: rows.append(hold(a.port, ctl, f'h{i}'))
        ctl.close()
    status = 'PASS' if rows and all(r['status'] == 'PASS' for r in rows) else 'FAIL'
    (out / 'result.json').write_text(json.dumps(dict(status=status, rows=rows), indent=2) + '\n')
    print(json.dumps(dict(status=status, rows=len(rows))), flush=True)
    return 0 if status == 'PASS' else 1


if __name__ == '__main__':
    raise SystemExit(main())
