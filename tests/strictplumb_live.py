#!/usr/bin/env python3
"""Strict IOP diagnostics, prefix-M hold and AOF recovery.
Every boot uses LC_ALL=C, caller-supplied cores/port and PID-owned cleanup.
"""
import argparse
import json
import select
from pathlib import Path
import time
import _lib
from strict_boot import launch


def counters(conn):
    text = conn.must('DEBUG', 'ORDER').decode()
    return {k: (v if k == 'strict_stall_cmd' else int(v))
            for k, v in (line.split(':', 1) for line in text.splitlines())}


def await_count(conn, count):
    deadline = time.monotonic() + 10
    while True:
        row = counters(conn)
        if row['strict_gated_tasks'] == count:
            return row
        assert time.monotonic() < deadline, ('hold never ARMED/released', count, row)
        time.sleep(.002)


def exercise(port):
    ctl = _lib.Conn('127.0.0.1', port, timeout=20)
    c = _lib.Conn('127.0.0.1', port, timeout=20)
    keys = [f'iop-plumb:{i}' for i in range(256)]
    places = _lib.shards_of(ctl, keys)
    other = next(i for i, p in enumerate(places) if p[1] != places[0][1])
    a, b = keys[0], keys[other]
    sa, sb = places[0][0], places[other][0]
    assert _lib.shards_of(ctl, [a, b]) == [places[0], places[other]], 'placement changed'
    rows = []
    commands = [
        ('SET', a, 'value'), ('GET', a), ('PFADD', 'iop:hll', 'member'),
        ('PFCOUNT', 'iop:hll'), ('EVAL_RO', 'return redis.call("GET",KEYS[1])', 1, a),
        ('EVAL', 'return redis.call("SET",KEYS[1],"script")', 1, a),
        ('MSET', a, '1', b, '2'), ('DEL', a, b), ('MSET', a, '1', b, '2'),
        ('UNLINK', a, b), ('MSET', a, '1', b, '2'), ('RENAME', a, b),
        ('EVAL', 'redis.call("SET",KEYS[1],"s");return redis.call("SET",KEYS[2],"s")', 2, a, b),
        ('MULTI',), ('SET', a, 'exec'), ('SET', b, 'exec'), ('EXEC',)]
    for args in commands:
        c.must(*args)
        rows.append(dict(command=args[0], status='PASS'))
    for args in [('INCR', a), ('LPUSH', a, 'wrongtype')]:
        assert isinstance(c.cmd(*args), Exception)
    before = counters(ctl)
    assert not any('omega' in k or 'tickets_drawn' in k or 'deferred_completions' in k for k in before)
    assert before['strict_gate_checks'] > 0, 'L2 gate classification must run'
    assert all(f'strict_gate_wait_us_bucket_{b}' in before for b in range(32))
    client = c.must('CLIENT', 'ID')
    ctl.must('DEBUG', 'STRICT-HOLD', client, sa, 'on')
    c.raw(_lib.encode('SET', a, 'held'))
    held = await_count(ctl, 1)
    assert held['strict_stall_client'] == client and held['strict_stall_cmd'] == 'SET', held
    assert ctl.must('GET', a) == b'exec', 'held task mutated before release'
    time.sleep(.12)
    assert counters(ctl)['strict_stall_age_us'] >= 100000, 'watchdog window never ARMED'
    ctl.must('DEBUG', 'STRICT-HOLD', client, sa, 'off')
    assert c.read() == b'OK'
    await_count(ctl, 0)
    assert ctl.must('GET', a) == b'held'
    rows.append(dict(command='STRICT-HOLD', status='PASS', armed=True))
    # Independent (client, shard) entries, including disconnect/KILL lifetime.
    victim = _lib.Conn('127.0.0.1', port, timeout=20)
    vid = victim.must('CLIENT', 'ID')
    ctl.must('DEBUG', 'STRICT-HOLD', client, sa, 'on')
    ctl.must('DEBUG', 'STRICT-HOLD', vid, sb, 'on')
    c.raw(_lib.encode('SET', a, 'disconnect'))
    victim.raw(_lib.encode('SET', b, 'kill'))
    await_count(ctl, 2)
    c.close()
    # KILL answers once the victim's writes are over, so nothing of it can follow the answer.
    killer = _lib.Conn('127.0.0.1', port, timeout=20)
    killer.raw(_lib.encode('CLIENT', 'KILL', 'ID', vid))
    assert not select.select([killer.sock], [], [], .1)[0], 'KILL answered before the held write'
    victim.close()
    ctl.must('DEBUG', 'STRICT-HOLD', client, sa, 'off')
    await_count(ctl, 1)
    ctl.must('DEBUG', 'STRICT-HOLD', vid, sb, 'off')
    assert killer.read() == 1
    killer.close()
    await_count(ctl, 0)
    assert ctl.must('GET', a) == b'disconnect' and ctl.must('GET', b) == b'kill'
    rows.append(dict(command='multiple holds/disconnect/KILL', status='PASS', armed=True))
    # The diagnostic hold reserves a real prefix hole; toggles are idempotent.
    ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
    held = counters(ctl)
    assert held['strict_m_hold_ticket'] > held['strict_order_m'], held
    ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
    assert counters(ctl)['strict_m_hold_ticket'] == held['strict_m_hold_ticket'], 'hold is idempotent'
    ctl.must('DEBUG', 'STRICT-M-HOLD', 'off')
    after = counters(ctl)
    assert after['strict_m_hold_ticket'] == 0 and after['strict_order_m'] >= held['strict_m_hold_ticket']
    ctl.must('DEBUG', 'STRICT-M-HOLD', 'off')
    rows.append(dict(command='STRICT-M-HOLD', status='PASS', armed=True))
    for args in [('DEBUG', 'STRICT-HOLD', 0, sa, 'on'), ('DEBUG', 'STRICT-HOLD', client, 16, 'on'),
                 ('DEBUG', 'STRICT-HOLD', client, sa, 'invalid'), ('DEBUG', 'STRICT-M-HOLD', 'invalid'),
                 ('DEBUG', 'ORDER-HOLD', client)]:
        assert isinstance(ctl.cmd(*args), Exception), args
    ctl.must('CONFIG', 'SET', 'maxmemory', 1)
    error = ctl.cmd('SET', 'iop:oom', b'x' * 100000)
    assert isinstance(error, Exception) and 'OOM' in str(error), error
    ctl.must('CONFIG', 'SET', 'maxmemory', 0)
    final = counters(ctl)
    assert final['strict_order_m'] == final['strict_order_m_drawn']
    ending = _lib.Conn('127.0.0.1', port, timeout=20)
    ending_id = ending.must('CLIENT', 'ID')
    ctl.must('DEBUG', 'STRICT-HOLD', ending_id, sa, 'on')
    ending.raw(_lib.encode('SET', a, 'shutdown-held'))
    shutdown = await_count(ctl, 1)
    assert shutdown['strict_stall_client'] == ending_id
    ending.close()  # launch must still join and clean up by its owned PID
    rows.append(dict(command='shutdown with held task', status='PASS', armed=True))
    ctl.close()
    return dict(rows=rows, final=final, shutdown_hold=shutdown)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True); p.add_argument('--output', required=True)
    p.add_argument('--cores', default='0-7'); p.add_argument('--port', type=int, default=36000)
    p.add_argument('--single', action='store_true'); a = p.parse_args()
    binary = Path(a.binary).resolve(); out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    cells = [(0, 0, 'epoll', False)] if a.single else [
        (rl, ro, net, False) for rl in (0, 1) for ro in (0, 1) for net in ('epoll', 'uring')
    ] + [(1, 1, 'epoll', True)]
    results = []
    for rl, ro, net, aof in cells:
        name = f'rl{rl}-ro{ro}-{net}-aof{int(aof)}'; cell = out / name
        args = ['--port', a.port, '--shards', 16, '--thread-mode', '1s', '--strict-order', 1, '--atomic', 1,
                '--read-local', rl, '--reorder', ro, '--net-io', net, '--key-lb', 0, '--client-lb', 0,
                '--save', '', '--enable-debug-command', 'yes']
        if aof: args += ['--appendonly', 'yes', '--appendfsync', 'always', '--dir', str(cell)]
        with launch(binary, args, a.cores, cell, a.port): result = exercise(a.port)
        if aof:
            with launch(binary, args, a.cores, cell / 'recovery', a.port):
                c = _lib.Conn('127.0.0.1', a.port, timeout=20); restored = counters(c)
                assert restored['strict_order_m'] == restored['strict_order_m_drawn'] > 0, restored
                assert restored['strict_m_hold_ticket'] == restored['strict_gated_tasks'] == 0
                c.must('SET', 'iop:after-recovery', 'new'); after = counters(c); c.close()
                result['recovery'] = dict(restored=restored, after=after, status='PASS')
        result.update(cell=name, status='PASS'); results.append(result)
        (cell / 'result.json').write_text(json.dumps(result, indent=2) + '\n'); print('PASS', name, flush=True)
        (out / 'result.json').write_text(json.dumps(results, indent=2) + '\n')


if __name__ == '__main__': main()
