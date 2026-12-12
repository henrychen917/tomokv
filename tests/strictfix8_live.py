#!/usr/bin/env python3
"""STRICTFIX8 live checks: SCAN / MEMORY USAGE / other key readers against pending versions, and the
WATCH lost update, on the strict engine (M held with DEBUG STRICT-M-HOLD: an atomic group installs and
decides at a ticket above M, exactly the state another connection's in-flight commit leaves M in) and
on the default engine (--strict-order 0; with --atomic 1 an installed group is held undecided with
DEBUG ATOMIC-COMMIT-HOLD 1; with --atomic 0 there are no versions).

Every observer command is sent after the previous reply (=> in the contract's notation). A row is
FORBIDDEN when the observer's replies cannot be explained by one instant per command in a total order
that respects real time and each connection's program order:

  scan-new       W: MSET a 1 c 1 (pending)     O: SCAN finds a  => GET a nil
  memory-new     same state                    O: MEMORY USAGE a (bytes) => GET a nil
  scan-del       a,c = old; W: DEL a c (pending)   O: SCAN misses a => GET a old
                                                O: MEMORY USAGE a nil => GET a old
  scan-type      a = old string; W: MULTI DEL a RPUSH a x SET c 1 EXEC (pending)
                                                O: SCAN TYPE list finds a => TYPE a string
                                                   SCAN TYPE string misses a => TYPE a string
                                                   MEMORY USAGE a != the old string's => GET a old
  inventory      the scan-new state: TYPE/EXISTS/OBJECT ENCODING/DUMP/TTL/KEYS/DBSIZE/INFO keyspace
                 must agree with GET a nil (expected PASS on every image: they are cut-bounded)
  hscan          h = {f: old}; W: MULTI HSET h f new SET c 1 EXEC (pending): HSCAN h 0 => HGET h f old
  watch          W: MSET c 1 x 1 (pending)      B: WATCH c => GET c nil => MULTI SET c 2 EXEC
                 lost update when EXEC commits although B's read missed W (W is ordered before B's
                 write, and WATCH promises an abort when the key changes after WATCH). Controls:
                 visible-before-watch (EXEC commits), write-after-watch (EXEC aborts)
  scan-own       default engine only: W pipelines MSET a 1 c 1 and SCAN on ONE connection (RYOW)

Servers: LC_ALL=C, CPU-pinned, stopped by their own PID (SIGTERM, then SIGKILL after 30 s).
"""
import argparse
import json
import os
from pathlib import Path
import select
import signal
import subprocess
import time
import _lib

ENC = _lib.encode


def dec(v):
    if isinstance(v, bytes):
        return v.decode()
    if isinstance(v, list):
        return [dec(x) for x in v]
    if isinstance(v, Exception):
        return 'ERR ' + str(v)
    return v


class Server:
    def __init__(self, binary, port, cores, out, strict, atomic, rl=0, ro=0, net=None):
        self.port, self.out = port, out
        out.mkdir(parents=True, exist_ok=True)
        args = ['--port', port, '--shards', 16, '--thread-mode', '1s', '--strict-order', int(strict),
                '--atomic', atomic, '--key-lb', 0, '--client-lb', 0, '--save', '',
                '--enable-debug-command', 'yes', '--read-local', rl, '--reorder', ro]
        if net:
            args += ['--net-io', net]
        self.argv = ['taskset', '-c', cores, str(binary), *map(str, args)]
        self.log = (out / 'server.log').open('w')
        self.proc = subprocess.Popen(self.argv, cwd=out, env={**os.environ, 'LC_ALL': 'C'},
                                     stdout=self.log, stderr=subprocess.STDOUT)
        (out / 'boot.json').write_text(json.dumps(dict(argv=self.argv, pid=self.proc.pid, LC_ALL='C')))
        try:
            _lib.wait_ready('127.0.0.1', port, process=self.proc, log_path=out / 'server.log', timeout=60).close()
            c = _lib.Conn('127.0.0.1', port)
            # The default engine reports no tomokv_engine field.
            self.engine = _lib.info(c, 'server').get('tomokv_engine') or 'default'
            c.close()
            want = 'strict' if strict else 'default'
            assert self.engine == want, f'{want} engine expected, got {self.engine}'
        except BaseException:
            self.stop()  # never leave a server behind a failed boot check
            raise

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


def pick_keys(c, tag, n=4):
    """n keys on n distinct owners."""
    chosen, owners = [], set()
    for batch in range(64):
        keys = [f'{tag}:{batch}:{i}' for i in range(256)]
        for key, (_, owner) in zip(keys, _lib.shards_of(c, keys)):
            if owner not in owners:
                owners.add(owner); chosen.append(key)
            if len(chosen) == n:
                return chosen
    raise AssertionError(f'{n} distinct owners not found')


def full_scan(c, pattern, *extra):
    seen, cursor, calls = set(), b'0', 0
    while True:
        cursor, keys = c.must('SCAN', cursor, 'MATCH', pattern, 'COUNT', 1000, *extra)
        calls += 1
        seen.update(k.decode() for k in keys)
        if cursor == b'0':
            return seen


def try_read(conn, timeout):
    """One reply if its first byte arrives within `timeout` seconds, else the marker 'PENDING' (the
    reply stays queued for a later read). select() on the socket, never a socket timeout: a timed-out
    socket file object cannot be read again. Callers use it only when every earlier reply on the
    connection was consumed, so the buffered reader holds no bytes of this one."""
    ready, _, _ = select.select([conn.sock], [], [], timeout)
    return conn.read() if ready else 'PENDING'


class Hold:
    def __init__(self, ctl, strict):
        self.ctl, self.strict = ctl, strict

    def on(self):
        if self.strict:
            self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
        else:
            self.ctl.must('DEBUG', 'ATOMIC-COMMIT-HOLD', '1')

    def off(self):
        if self.strict:
            self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'off')
        else:
            self.ctl.must('DEBUG', 'ATOMIC-COMMIT-HOLD', '0')


def info_keys(c):
    text = c.must('INFO', 'keyspace').decode()
    total = 0
    for line in text.splitlines():
        if line.startswith('db') and 'keys=' in line:
            total += int(line.split('keys=')[1].split(',')[0])
    return total


def scenario_pending_new(ctl, w, o, hold, tag, row, held):
    """scan-new, memory-new and the inventory readers on one pending MSET."""
    a, c, d, e = pick_keys(ctl, tag)
    dbsize0 = o.must('DBSIZE'); info0 = info_keys(o)
    if held:
        hold.on()
    w.raw(ENC('MSET', a, '1', c, '1'))
    time.sleep(0.3)
    r = dict(keys=dict(a=a, c=c))
    scan = full_scan(o, f'{tag}:*')
    r['scan_sees'] = sorted(k for k, v in (('a', a), ('c', c)) if v in scan)
    r['get_a_after_scan'] = dec(o.cmd('GET', a))
    r['memory_usage_a'] = dec(o.cmd('MEMORY', 'USAGE', a))
    r['get_a_after_memory'] = dec(o.cmd('GET', a))
    r['type_a'] = dec(o.cmd('TYPE', a))
    r['exists_a'] = dec(o.cmd('EXISTS', a))
    r['object_encoding_a'] = dec(o.cmd('OBJECT', 'ENCODING', a))
    r['dump_a_nil'] = o.cmd('DUMP', a) is None
    r['ttl_a'] = dec(o.cmd('TTL', a))
    r['keys_sees'] = sorted(x.decode() for x in o.must('KEYS', f'{tag}:*'))
    r['dbsize_delta'] = o.must('DBSIZE') - dbsize0
    r['info_keys_delta'] = info_keys(o) - info0
    r['get_a_last'] = dec(o.cmd('GET', a))
    r['writer_reply_pending'] = held
    if held:
        hold.off()
    r['writer_reply'] = dec(w.read())
    r['after_release'] = dict(get_a=dec(o.cmd('GET', a)), scan_sees=sorted(
        k for k, v in (('a', a), ('c', c)) if v in full_scan(o, f'{tag}:*')),
        memory_usage_a=dec(o.cmd('MEMORY', 'USAGE', a)))
    nil = r['get_a_after_scan'] is None
    r['forbidden_scan_new'] = bool(r['scan_sees'] and nil)
    r['forbidden_memory_new'] = bool(r['memory_usage_a'] is not None and r['get_a_after_memory'] is None)
    r['forbidden_inventory'] = bool(r['get_a_last'] is None and (
        r['type_a'] != 'none' or r['exists_a'] != 0 or r['object_encoding_a'] is not None or
        not r['dump_a_nil'] or r['ttl_a'] != -2 or a in r['keys_sees'] or c in r['keys_sees']))
    r['forbidden_counts'] = bool(r['get_a_last'] is None and (r['dbsize_delta'] != 0 or r['info_keys_delta'] != 0))
    r['released_ok'] = (r['after_release']['get_a'] == '1' and r['after_release']['scan_sees'] == ['a', 'c']
                        and isinstance(r['after_release']['memory_usage_a'], int))
    row.update(r)


def scenario_pending_del(ctl, w, o, hold, tag, row, held):
    a, c, _, _ = pick_keys(ctl, tag)
    w.must('MSET', a, 'old', c, 'old')
    mem0 = o.must('MEMORY', 'USAGE', a)
    if held:
        hold.on()
    w.raw(ENC('DEL', a, c))
    time.sleep(0.3)
    r = dict(keys=dict(a=a, c=c), memory_before=mem0)
    scan = full_scan(o, f'{tag}:*')
    r['scan_sees'] = sorted(k for k, v in (('a', a), ('c', c)) if v in scan)
    r['get_a_after_scan'] = dec(o.cmd('GET', a))
    r['memory_usage_a'] = dec(o.cmd('MEMORY', 'USAGE', a))
    r['get_a_after_memory'] = dec(o.cmd('GET', a))
    r['keys_sees'] = sorted(x.decode() for x in o.must('KEYS', f'{tag}:*'))
    r['get_a_last'] = dec(o.cmd('GET', a))
    if held:
        hold.off()
    r['writer_reply'] = dec(w.read())
    r['after_release'] = dict(get_a=dec(o.cmd('GET', a)), scan_sees=sorted(
        k for k, v in (('a', a), ('c', c)) if v in full_scan(o, f'{tag}:*')))
    r['forbidden_scan_del'] = bool('a' not in r['scan_sees'] and r['get_a_after_scan'] == 'old')
    r['forbidden_memory_del'] = bool(r['memory_usage_a'] != mem0 and r['get_a_after_memory'] == 'old')
    r['forbidden_keys_del'] = bool(a not in r['keys_sees'] and r['get_a_last'] == 'old')
    r['released_ok'] = r['after_release']['get_a'] is None and r['after_release']['scan_sees'] == []
    row.update(r)


def scenario_pending_type(ctl, w, o, hold, tag, row, held):
    a, c, _, _ = pick_keys(ctl, tag)
    w.must('SET', a, 'old')
    mem0 = o.must('MEMORY', 'USAGE', a)
    if held:
        hold.on()
    w.raw(ENC('MULTI') + ENC('DEL', a) + ENC('RPUSH', a, 'x' * 300) + ENC('SET', c, '1') + ENC('EXEC'))
    time.sleep(0.3)
    r = dict(keys=dict(a=a, c=c), memory_before=mem0)
    r['scan_list_sees_a'] = a in full_scan(o, f'{tag}:*', 'TYPE', 'list')
    r['type_after_list_scan'] = dec(o.cmd('TYPE', a))
    r['scan_string_sees_a'] = a in full_scan(o, f'{tag}:*', 'TYPE', 'string')
    r['type_after_string_scan'] = dec(o.cmd('TYPE', a))
    r['memory_usage_a'] = dec(o.cmd('MEMORY', 'USAGE', a))
    r['get_a_after_memory'] = dec(o.cmd('GET', a))
    if held:
        hold.off()
    r['writer_replies'] = [dec(w.read()) for _ in range(5)]
    r['after_release'] = dict(type_a=dec(o.cmd('TYPE', a)),
                              scan_list_sees_a=a in full_scan(o, f'{tag}:*', 'TYPE', 'list'))
    r['forbidden_scan_type'] = bool((r['scan_list_sees_a'] and r['type_after_list_scan'] == 'string') or
                                    (not r['scan_string_sees_a'] and r['type_after_string_scan'] == 'string'))
    r['forbidden_memory_type'] = bool(r['memory_usage_a'] != mem0 and r['get_a_after_memory'] == 'old')
    r['released_ok'] = r['after_release'] == dict(type_a='list', scan_list_sees_a=True)
    row.update(r)


def scenario_hscan(ctl, w, o, hold, tag, row, held):
    h, st, z, c = pick_keys(ctl, tag)
    w.must('HSET', h, 'f', 'old')
    w.must('SADD', st, 'old')
    w.must('ZADD', z, 1, 'old')
    if held:
        hold.on()
    w.raw(ENC('MULTI') + ENC('HSET', h, 'f', 'new') + ENC('SADD', st, 'new') + ENC('ZADD', z, 2, 'new') +
          ENC('SET', c, '1') + ENC('EXEC'))
    time.sleep(0.3)
    r = dict(keys=dict(h=h, s=st, z=z, c=c))
    r['hscan'] = dec(o.must('HSCAN', h, 0))
    r['hget_after'] = dec(o.cmd('HGET', h, 'f'))
    r['sscan'] = sorted(dec(o.must('SSCAN', st, 0))[1])
    r['scard_after'] = dec(o.cmd('SCARD', st))
    r['zscan'] = dec(o.must('ZSCAN', z, 0))[1]
    r['zcard_after'] = dec(o.cmd('ZCARD', z))
    if held:
        hold.off()
    r['writer_replies'] = [dec(w.read()) for _ in range(6)]
    r['after_release'] = dict(hscan=dec(o.must('HSCAN', h, 0)), sscan=sorted(dec(o.must('SSCAN', st, 0))[1]),
                              zcard=dec(o.cmd('ZCARD', z)))
    r['forbidden_hscan'] = bool(r['hscan'][1] == ['f', 'new'] and r['hget_after'] == 'old')
    r['forbidden_sscan'] = bool('new' in r['sscan'] and r['scard_after'] == 1)
    r['forbidden_zscan'] = bool('new' in r['zscan'] and r['zcard_after'] == 1)
    row.update(r)


def scenario_randomkey(ctl, w, o, hold, tag, row, held):
    """RANDOMKEY, DBSIZE and SCAN in a database holding only the pending group's keys."""
    a, c, _, _ = pick_keys(ctl, tag)
    for conn in (w, o):
        conn.must('SELECT', 7)
    o.must('FLUSHDB')
    if held:
        hold.on()
    w.raw(ENC('MSET', a, '1', c, '1'))
    time.sleep(0.3)
    r = dict(keys=dict(a=a, c=c), db=7)
    r['randomkey'] = dec(o.cmd('RANDOMKEY'))
    r['get_a_after_randomkey'] = dec(o.cmd('GET', a))
    r['dbsize'] = dec(o.cmd('DBSIZE'))
    r['scan_all'] = sorted(full_scan(o, '*'))
    r['get_a_last'] = dec(o.cmd('GET', a))
    if held:
        hold.off()
    r['writer_reply'] = dec(w.read())
    r['after_release'] = dict(randomkey=dec(o.cmd('RANDOMKEY')), dbsize=dec(o.cmd('DBSIZE')))
    r['forbidden_randomkey'] = bool(r['randomkey'] is not None and r['get_a_after_randomkey'] is None)
    r['forbidden_db7_scan'] = bool(r['scan_all'] and r['get_a_last'] is None)
    r['forbidden_db7_dbsize'] = bool(r['dbsize'] != 0 and r['get_a_last'] is None)
    row.update(r)


def scenario_watch(ctl, a, b, hold, tag, row, held, mode):
    c, x, _, _ = pick_keys(ctl, tag)
    r = dict(mode=mode, keys=dict(c=c, x=x))
    if mode == 'held':
        if held:
            hold.on()
        a.raw(ENC('MSET', c, '1', x, '1'))
        time.sleep(0.3)
        b.raw(ENC('WATCH', c))
        first = try_read(b, 1.0)
        r['watch_returned_during_hold'] = first != 'PENDING'
        if first == 'PENDING':
            if held:
                hold.off()
                held = False
            first = b.read()
        r['watch'] = dec(first)
        r['get_before'] = dec(b.cmd('GET', c))
        r['multi'] = dec(b.cmd('MULTI'))
        r['queued'] = dec(b.cmd('SET', c, '2'))
        b.raw(ENC('EXEC'))
        time.sleep(0.3)
        if held:
            hold.off()
        r['writer_reply'] = dec(a.read())
        r['exec'] = dec(b.read())
    elif mode == 'delayed':
        # Default engine: the group is held between its ticket draw and its publication.
        ctl.must('DEBUG', 'ATOMIC-COMMIT-DELAY', 600000)
        a.raw(ENC('MSET', c, '1', x, '1'))
        time.sleep(0.15)
        b.raw(ENC('WATCH', c))
        first = try_read(b, 0.2)
        r['watch_returned_during_hold'] = first != 'PENDING'
        if first == 'PENDING':
            first = b.read()
        r['watch'] = dec(first)
        r['get_before'] = dec(b.cmd('GET', c))
        r['multi'] = dec(b.cmd('MULTI'))
        r['queued'] = dec(b.cmd('SET', c, '2'))
        b.raw(ENC('EXEC'))
        r['writer_reply'] = dec(a.read())
        r['exec'] = dec(b.read())
        ctl.must('DEBUG', 'ATOMIC-COMMIT-DELAY', 0)
    elif mode == 'visible-before-watch':
        r['writer_reply'] = dec(a.cmd('MSET', c, '1', x, '1'))
        r['watch'] = dec(b.cmd('WATCH', c))
        r['get_before'] = dec(b.cmd('GET', c))
        r['multi'] = dec(b.cmd('MULTI'))
        r['queued'] = dec(b.cmd('SET', c, '2'))
        r['exec'] = dec(b.cmd('EXEC'))
    else:  # write-after-watch
        r['watch'] = dec(b.cmd('WATCH', c))
        r['get_before'] = dec(b.cmd('GET', c))
        r['writer_reply'] = dec(a.cmd('MSET', c, '1', x, '1'))
        r['multi'] = dec(b.cmd('MULTI'))
        r['queued'] = dec(b.cmd('SET', c, '2'))
        r['exec'] = dec(b.cmd('EXEC'))
    r['get_after'] = dec(b.cmd('GET', c))
    r['exec_committed'] = isinstance(r['exec'], list)
    # The lost update: B read c without A's write and B's EXEC still committed after A's write.
    r['forbidden_lost_update'] = bool(mode in ('held', 'delayed') and r['exec_committed'] and
                                      r['get_before'] is None)
    r['control_ok'] = (mode in ('held', 'delayed') or (mode == 'visible-before-watch' and r['exec_committed']) or
                       (mode == 'write-after-watch' and not r['exec_committed']))
    row.update(r)


def scenario_scan_own(ctl, w, o, hold, tag, row, held):
    a, c, _, _ = pick_keys(ctl, tag)
    if held:
        hold.on()
    w.raw(ENC('MSET', a, '1', c, '1') + ENC('SCAN', 0, 'MATCH', f'{tag}:*', 'COUNT', 100000))
    time.sleep(0.3)
    first = try_read(w, 1.0)
    r = dict(keys=dict(a=a, c=c), mset_returned_during_hold=first != 'PENDING')
    if held:
        hold.off()
    if first == 'PENDING':
        first = w.read()
    r['mset'] = dec(first)
    seen = set()
    cursor, keys = w.read()
    seen.update(k.decode() for k in keys)
    while cursor != b'0':
        cursor, keys = w.must('SCAN', cursor, 'MATCH', f'{tag}:*', 'COUNT', 100000)
        seen.update(k.decode() for k in keys)
    r['own_scan_sees'] = sorted(k for k, v in (('a', a), ('c', c)) if v in seen)
    # Program order: the writer's SCAN follows its own MSET, so it must see both keys.
    r['forbidden_ryow'] = r['own_scan_sees'] != ['a', 'c']
    row.update(r)


SCENARIOS = {
    'pending-new': scenario_pending_new,
    'pending-del': scenario_pending_del,
    'pending-type': scenario_pending_type,
    'hscan': scenario_hscan,
    'randomkey': scenario_randomkey,
    'scan-own': scenario_scan_own,
}


def trial(a, scenario, mode, rep, out):
    srv = Server(a.binary.resolve(), a.port, a.cores, out, a.strict, a.atomic, a.read_local, a.reorder, a.net)
    row = dict(scenario=scenario, mode=mode, repeat=rep, pid=srv.proc.pid, engine=srv.engine,
               atomic=a.atomic, read_local=a.read_local, reorder=a.reorder)
    held = a.atomic == 1
    try:
        ctl, w, o = (_lib.Conn('127.0.0.1', a.port) for _ in range(3))
        hold = Hold(ctl, a.strict)
        tag = f'f8{scenario[:3]}{mode[:1] if mode else ""}{rep}'
        if scenario == 'watch':
            scenario_watch(ctl, w, o, hold, tag, row, held, mode)
        else:
            SCENARIOS[scenario](ctl, w, o, hold, tag, row, held)
        for conn in (ctl, w, o):
            conn.close()
    finally:
        row['returncode'] = srv.stop()
    row['forbidden'] = any(v is True for k, v in row.items() if k.startswith('forbidden'))
    return row


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True, type=Path)
    p.add_argument('--label', required=True)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--cores', default='96-103')
    p.add_argument('--port', type=int, default=22620)
    p.add_argument('--repeat', type=int, default=3)
    p.add_argument('--strict', type=int, default=1)
    p.add_argument('--atomic', type=int, default=1)
    p.add_argument('--read-local', type=int, default=0)
    p.add_argument('--reorder', type=int, default=0)
    p.add_argument('--net', default=None)
    p.add_argument('--scenarios', default='pending-new,pending-del,pending-type,hscan,randomkey,watch')
    p.add_argument('--watch-modes', default='held,visible-before-watch,write-after-watch')
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    rows = []
    for scenario in a.scenarios.split(','):
        modes = a.watch_modes.split(',') if scenario == 'watch' else ['']
        for mode in modes:
            for rep in range(a.repeat):
                name = f'{scenario}{"-" + mode if mode else ""}-{rep}'
                row = trial(a, scenario, mode, rep, a.output / name)
                row['label'] = a.label
                rows.append(row)
                print(json.dumps(row), flush=True)
    (a.output / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    summary = dict(label=a.label, binary=str(a.binary), strict=a.strict, atomic=a.atomic,
                   read_local=a.read_local, reorder=a.reorder, trials=len(rows),
                   forbidden_rows=sum(r['forbidden'] for r in rows),
                   controls_failed=sum(1 for r in rows if r['scenario'] == 'watch' and not r['control_ok']),
                   clean_exits=sum(r['returncode'] == 0 for r in rows))
    for key in sorted({k for r in rows for k in r if k.startswith('forbidden_')}):
        summary[key] = sum(1 for r in rows if r.get(key) is True)
    (a.output / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(json.dumps(summary))


if __name__ == '__main__':
    main()
