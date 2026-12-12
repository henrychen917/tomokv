#!/usr/bin/env python3
"""STRICT7GATE live counterexample to the write-gate rule G' (TOMO_STRICT_GATE_APPLIED=1).

G' admits a connection's plain atomic-group MSET W2 once its predecessor MSET W1 is applied,
without M covering X1. Readers that resolve versions at a cut <= M never see W2 before W1, but two
strict owner reads do not resolve versions at all: SCAN (ScanCommandVisitor, t_server.cc) and
MEMORY USAGE (find_resident, server_tail.cc) read the physical table slot, which an atomic group's
install already exchanged for the group's new value (atomic_install_group ->
atomic_exchange_physical). So with M held below X1:

  writer   A: MSET a 1 c 1 ; MSET b 1 d 1            (pipelined, no reply wait)
  observer B: SCAN (finds b) => GET a (nil)          forbidden (rule 1: writes take effect in order)
              MEMORY USAGE b (not nil) => GET a (nil) forbidden

Under G (switch off) W2 stays deferred at its owners until M >= X1, so B cannot see b before a is
visible. The same reads also show the defect both images share (pre-existing, today's engine):
SCAN and MEMORY USAGE report W1's keys while GET a, at a cut <= M, still returns nil.

M is held with DEBUG STRICT-M-HOLD (a reserved, unpublished ticket: exactly the state another
connection's in-flight commit leaves M in). Servers: LC_ALL=C, CPU-pinned, stopped by their own PID.
"""
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import time
import _lib

ENC = _lib.encode


class Server:
    def __init__(self, binary, port, cores, out, extra=()):
        self.port, self.out = port, out
        out.mkdir(parents=True, exist_ok=True)
        args = ['--port', port, '--shards', 16, '--thread-mode', '1s', '--strict-order', 1, '--atomic', 1,
                '--key-lb', 0, '--client-lb', 0, '--save', '', '--enable-debug-command', 'yes', *extra]
        self.argv = ['taskset', '-c', cores, str(binary), *map(str, args)]
        self.log = (out / 'server.log').open('w')
        self.proc = subprocess.Popen(self.argv, cwd=out, env={**os.environ, 'LC_ALL': 'C'},
                                     stdout=self.log, stderr=subprocess.STDOUT)
        (out / 'boot.json').write_text(json.dumps(dict(argv=self.argv, pid=self.proc.pid, LC_ALL='C')))
        _lib.wait_ready('127.0.0.1', port, process=self.proc, log_path=out / 'server.log', timeout=60).close()
        c = _lib.Conn('127.0.0.1', port)
        assert _lib.info(c, 'server').get('tomokv_engine') == 'strict', 'strict engine expected'
        c.close()

    def stop(self, timeout=30):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
        try:
            self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill(); self.proc.wait()
        self.log.close()
        (self.out / 'exit.json').write_text(json.dumps(dict(pid=self.proc.pid, returncode=self.proc.returncode)))
        return self.proc.returncode


def order(c):
    text = c.must('DEBUG', 'ORDER').decode()
    return {k: (v if k == 'strict_stall_cmd' else int(v)) for k, v in (l.split(':', 1) for l in text.splitlines())}


def pick_keys(c, tag):
    """a, c (W1) and b, d (W2): four keys on four distinct owners."""
    chosen, owners = [], set()
    for batch in range(64):
        keys = [f'{tag}:{batch}:{i}' for i in range(256)]
        for key, (_, owner) in zip(keys, _lib.shards_of(c, keys)):
            if owner not in owners:
                owners.add(owner); chosen.append(key)
            if len(chosen) == 4:
                return chosen
    raise AssertionError('four distinct owners not found')


def full_scan(c, pattern):
    seen, cursor = set(), b'0'
    while True:
        cursor, keys = c.must('SCAN', cursor, 'MATCH', pattern, 'COUNT', 1000)
        seen.update(k.decode() for k in keys)
        if cursor == b'0':
            return seen


def trial(binary, port, cores, out, rl, ro, rep, extra=()):
    srv = Server(binary, port, cores, out, extra=('--read-local', rl, '--reorder', ro, *extra))
    row = dict(binary=str(binary), read_local=rl, reorder=ro, repeat=rep, pid=srv.proc.pid, extra=list(extra))
    try:
        ctl, w, o = (_lib.Conn('127.0.0.1', port) for _ in range(3))
        tag = f's7g{rep}'
        a, b, c_, d = pick_keys(ctl, tag)
        row['keys'] = dict(a=a, b=b, c=c_, d=d)
        before = order(ctl)
        ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
        w.raw(ENC('MSET', a, '1', c_, '1') + ENC('MSET', b, '1', d, '1'))
        time.sleep(0.3)  # both groups reach their owners; W1 decides above the held M
        held = order(ctl)
        # Observer: each command is sent after the previous reply (=> in the contract's notation).
        scan = full_scan(o, f'{tag}:*')
        mem_b = o.cmd('MEMORY', 'USAGE', b)
        mem_a = o.cmd('MEMORY', 'USAGE', a)
        get_a = o.cmd('GET', a)
        get_b = o.cmd('GET', b)
        exists = o.cmd('EXISTS', a, b)
        mget = o.cmd('MGET', a, b)
        row.update(scan_sees=sorted(k for k, v in (('a', a), ('b', b), ('c', c_), ('d', d)) if v in scan),
                   memory_usage_b=mem_b, memory_usage_a=mem_a, get_a=get_a, get_b=get_b,
                   exists_ab=exists, mget_ab=mget,
                   gate_parks=held['strict_gate_parks'] - before['strict_gate_parks'],
                   gated_tasks=held['strict_gated_tasks'],
                   gate_applied_passes=(held.get('strict_gate_applied_passes', 0) -
                                        before.get('strict_gate_applied_passes', 0)),
                   m=held['strict_order_m'], m_drawn=held['strict_order_m_drawn'])
        sees_w2 = b in scan or d in scan or mem_b is not None
        sees_w1_raw = a in scan or c_ in scan or mem_a is not None
        row['counterexample_gprime'] = bool(sees_w2 and get_a is None)  # observer saw W2, then missed W1
        row['preexisting_raw_leak'] = bool(sees_w1_raw and get_a is None)  # SCAN/MEMORY saw W1, GET a nil
        ctl.must('DEBUG', 'STRICT-M-HOLD', 'off')
        replies = [w.read(), w.read()]
        row['writer_replies'] = [r.decode() if isinstance(r, bytes) else repr(r) for r in replies]
        row['after_release'] = dict(get_a=o.cmd('GET', a), get_b=o.cmd('GET', b))
        for conn in (ctl, w, o):
            conn.close()
    finally:
        row['returncode'] = srv.stop()
    for k, v in list(row.items()):
        if isinstance(v, bytes):
            row[k] = v.decode()
    row['after_release'] = {k: (v.decode() if isinstance(v, bytes) else v) for k, v in row['after_release'].items()}
    row['mget_ab'] = [x.decode() if isinstance(x, bytes) else x for x in row['mget_ab']]
    return row


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True, type=Path)
    p.add_argument('--label', required=True)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--cores', default='64-71')
    p.add_argument('--port', type=int, default=22600)
    p.add_argument('--repeat', type=int, default=3)
    p.add_argument('--extra', default='', help='extra server flags (space separated)')
    p.add_argument('--configs', default='0:0,1:1', help='read-local:reorder pairs')
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    rows = []
    configs = [tuple(int(x) for x in c.split(':')) for c in a.configs.split(',')]
    for rl, ro in configs:
        for rep in range(a.repeat):
            row = trial(a.binary.resolve(), a.port, a.cores, a.output / f'rl{rl}-ro{ro}-{rep}', rl, ro, rep,
                        a.extra.split())
            row['label'] = a.label
            rows.append(row)
            print(json.dumps(row), flush=True)
    (a.output / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    summary = dict(label=a.label, trials=len(rows),
                   counterexample_gprime=sum(r['counterexample_gprime'] for r in rows),
                   preexisting_raw_leak=sum(r['preexisting_raw_leak'] for r in rows),
                   clean_exits=sum(r['returncode'] == 0 for r in rows))
    (a.output / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(json.dumps(summary))


if __name__ == '__main__':
    main()
