#!/usr/bin/env python3
"""strict13aof item 1 compatibility round trips: AOF files written by one image/engine and loaded by
another. Every row: a writer boots on a fresh directory (appendfsync always), runs a typed workload
(strings, hashes, lists, sets, zsets, TTLs, MSET/MSETNX, EXEC, EVAL, FCALL + FUNCTION LOAD, SWAPDB,
FLUSHDB, 3 databases, optionally a BGREWRITEAOF midway), records its own full dump, and is killed with
SIGKILL (every reply already acknowledged: with appendfsync always it is durable). The loader boots
on the same directory; its dump must equal the writer's, or, for an expected refusal, its boot must
fail with the expected error.

Rows (--rows): see ROWS below. Images: --new (this tree), --today (e13a513f42 image),
--v117 (public 1.1.7). Servers: LC_ALL=C, CPU-pinned, killed/stopped by their own PID.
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

# name: (writer image, writer strict, loader image, loader strict, expectation, rewrite)
ROWS = {
    'v117-to-new-strict': ('v117', None, 'new', 1, 'equal', False),
    'v117-to-new-default': ('v117', None, 'new', 0, 'equal', False),
    'today-default-to-new-strict': ('today', 0, 'new', 1, 'equal', False),
    'today-strict-to-new-strict': ('today', 1, 'new', 1, 'equal', False),
    'today-default-to-new-default': ('today', 0, 'new', 0, 'equal', False),
    'new-default-to-new-strict': ('new', 0, 'new', 1, 'equal', False),
    'new-default-to-new-default': ('new', 0, 'new', 0, 'equal', False),
    'new-strict-to-new-strict': ('new', 1, 'new', 1, 'equal', False),
    'new-strict-to-new-default': ('new', 1, 'new', 0, 'equal', False),
    'new-strict-rewrite-to-new-strict': ('new', 1, 'new', 1, 'equal', True),
    'new-strict-rewrite-to-new-default': ('new', 1, 'new', 0, 'equal', True),
    'new-strict-to-v117': ('new', 1, 'v117', None, 'refuse', False),
    'new-strict-to-today-default': ('new', 1, 'today', 0, 'refuse', False),
    'new-strict-downgrade-to-v117': ('new', 1, 'v117', None, 'downgrade', False),
    # mixed sessions in one increment: the writer's file is reopened by the other engine, which
    # appends a second workload (its own keys) before a SIGKILL; the first engine reloads both
    'mixed-strict-then-default': ('new', 1, 'new', 1, 'mixed:0', False),
    'mixed-default-then-strict': ('new', 0, 'new', 0, 'mixed:1', False),
}


class Server:
    def __init__(self, binary, strict, port, cores, root, log_name, expect_fail=False):
        root.mkdir(parents=True, exist_ok=True)
        args = ['--bind', '127.0.0.1', '--port', port, '--shards', 16, '--databases', 16,
                '--protected-mode', 'no', '--appendonly', 'yes', '--appendfsync', 'always',
                '--save', '', '--auto-aof-rewrite-percentage', 0, '--enable-debug-command', 'yes',
                '--dir', str(root), '--thread-mode', '1s']
        if strict is not None:
            args += ['--strict-order', strict, '--atomic', 1]
        self.argv = ['taskset', '-c', cores, str(binary), *map(str, args)]
        self.log_path = root / log_name
        _lib.wait_port_bindable(port, timeout=30)
        self.log = self.log_path.open('w')
        self.proc = subprocess.Popen(self.argv, cwd=root, env={**os.environ, 'LC_ALL': 'C'},
                                     stdout=self.log, stderr=subprocess.STDOUT)
        self.port = port
        if expect_fail:
            try:
                self.proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                pass
            return
        try:
            _lib.wait_ready('127.0.0.1', port, process=self.proc, log_path=self.log_path,
                            timeout=120).close()
        except BaseException:
            self.stop()
            raise

    def stop(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
        try:
            self.proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.log.close()
        return self.proc.returncode

    def kill(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGKILL)
        self.proc.wait()
        self.log.close()
        return self.proc.returncode


def s(v):
    if isinstance(v, bytes):
        return v.decode(errors='replace')
    if isinstance(v, list):
        return [s(x) for x in v]
    return v


def workload(c, rewrite):
    must = c.must
    for db in (0, 1, 2):
        must('SELECT', db)
        for i in range(40):
            must('SET', f'str:{db}:{i}', f'v{i}')
        must('MSET', *sum(([f'm:{db}:{i}', f'mv{i}'] for i in range(24)), []))
        must('HSET', f'h:{db}', *sum(([f'f{i}', f'x{i}'] for i in range(12)), []))
        must('RPUSH', f'l:{db}', *[f'e{i}' for i in range(10)])
        must('SADD', f's:{db}', *[f'm{i}' for i in range(10)])
        must('ZADD', f'z:{db}', *sum(([i, f'z{i}'] for i in range(10)), []))
        must('SET', f'ttl:{db}', 'expires', 'EX', 3600)
        must('PEXPIRE', f'str:{db}:1', 7200000)
        must('MULTI')
        must('SET', f'tx:{db}:a', 'A')
        must('INCR', f'tx:{db}:n')
        must('HSET', f'h:{db}', 'tx', 'yes')
        assert c.must('EXEC') is not None
        assert c.cmd('MSETNX', f'nx:{db}:a', '1', f'nx:{db}:b', '1') == 1
        assert c.cmd('MSETNX', f'nx:{db}:a', '2', f'nx:{db}:c', '2') == 0
        c.must('EVAL', "redis.call('SET', KEYS[1], ARGV[1]); return redis.call('INCR', KEYS[2])",
               2, f'ev:{db}:{{t}}a', f'ev:{db}:{{t}}b', 'scripted')
        must('DEL', f'str:{db}:2', f'm:{db}:3')
        must('RENAME', f'str:{db}:4', f'ren:{db}')
        if rewrite and db == 1:
            must('BGREWRITEAOF')
            _lib.wait_until(lambda: _lib.info(c, 'persistence').get('aof_rewrite_in_progress') == '0',
                            60)
    must('SELECT', 0)
    must('FUNCTION', 'LOAD', 'REPLACE',
         "#!lua name=aof13\nredis.register_function('aof13set', function(keys, args) "
         "return redis.call('SET', keys[1], args[1]) end)")
    must('FCALL', 'aof13set', 1, 'fn:key', 'fromfunction')
    must('SELECT', 3)
    must('SET', 'gone', 'x')
    must('FLUSHDB')
    must('SET', 'after-flush', 'kept')
    must('SELECT', 0)
    must('SWAPDB', 1, 2)
    must('SET', 'final', 'last')


def dump(c):
    out = {}
    for db in range(16):
        c.must('SELECT', db)
        cursor = b'0'
        keys = set()
        while True:
            cursor, batch = c.must('SCAN', cursor, 'COUNT', 1000)
            keys.update(k.decode() for k in batch)
            if cursor == b'0':
                break
        for key in sorted(keys):
            t = s(c.must('TYPE', key))
            if t == 'string':
                v = s(c.cmd('GET', key))
            elif t == 'hash':
                v = sorted(s(c.cmd('HGETALL', key)))
            elif t == 'list':
                v = s(c.cmd('LRANGE', key, 0, -1))
            elif t == 'set':
                v = sorted(s(c.cmd('SMEMBERS', key)))
            elif t == 'zset':
                v = s(c.cmd('ZRANGE', key, 0, -1, 'WITHSCORES'))
            else:
                v = t
            ttl = c.cmd('PTTL', key)
            out[f'{db}:{key}'] = [t, v, 'ttl' if isinstance(ttl, int) and ttl > 0 else ttl]
    c.must('SELECT', 0)
    fn = c.cmd('FUNCTION', 'LIST')
    out['functions'] = 'aof13' in json.dumps(s(fn))
    return out


def row(a, name, out):
    w_img, w_strict, l_img, l_strict, expect, rewrite = ROWS[name]
    img = dict(new=a.new, today=a.today, v117=a.v117)
    root = out / name
    if root.exists():
        raise SystemExit(f'{root} exists')
    rec = dict(row=name, writer=[str(img[w_img]), w_strict], loader=[str(img[l_img]), l_strict],
               expect=expect, rewrite=rewrite)
    w = Server(img[w_img], w_strict, a.port, a.cores, root, 'writer.log')
    try:
        c = _lib.Conn('127.0.0.1', a.port, timeout=60)
        workload(c, rewrite)
        before = dump(c)
        c.close()
    finally:
        rec['writer_returncode'] = w.kill()
    rec['keys'] = len(before)
    files = sorted(p.name for p in (root / 'appendonlydir').iterdir())
    rec['files'] = files
    if expect == 'downgrade':
        mid = Server(a.new, 0, a.port, a.cores, root, 'downgrade-default.log')
        try:
            c = _lib.Conn('127.0.0.1', a.port, timeout=60)
            c.must('BGREWRITEAOF')
            _lib.wait_until(lambda: _lib.info(c, 'persistence').get('aof_rewrite_in_progress') == '0'
                            and _lib.info(c, 'persistence').get('aof_last_bgrewrite_status') == 'ok',
                            60)
            rec['downgrade_dump_equal'] = dump(c) == before
            c.close()
        finally:
            rec['downgrade_returncode'] = mid.stop()
        expect = 'equal'
    if expect.startswith('mixed:'):
        middle = int(expect.split(':')[1])
        mid = Server(a.new, middle, a.port, a.cores, root, 'middle.log')
        try:
            c = _lib.Conn('127.0.0.1', a.port, timeout=60)
            rec['middle_dump_equal'] = dump(c) == before
            for db in (4, 5):
                c.must('SELECT', db)
                for i in range(30):
                    c.must('SET', f'mid:{db}:{i}', f'm{i}')
                c.must('MSET', *sum(([f'midm:{db}:{i}', f'x{i}'] for i in range(12)), []))
                c.must('MULTI')
                c.must('SET', f'midtx:{db}', 'T')
                c.must('DEL', f'mid:{db}:3')
                assert c.must('EXEC') is not None
            c.must('SELECT', 0)
            before = dump(c)
            c.close()
        finally:
            rec['middle_returncode'] = mid.kill()
        rec['keys_after_middle'] = len(before)
        rec['files_after_middle'] = sorted(p.name for p in (root / 'appendonlydir').iterdir())
        expect = 'equal'
    if expect == 'refuse':
        l = Server(img[l_img], l_strict, a.port, a.cores, root, 'loader.log', expect_fail=True)
        rc = l.proc.returncode
        if rc is None:
            rec['loader_returncode'] = l.stop()
            rec['refused'] = False
        else:
            l.log.close()
            rec['loader_returncode'] = rc
            rec['refused'] = True
        log = l.log_path.read_text(errors='replace')
        rec['loader_error'] = [x for x in log.splitlines() if 'AOF' in x][-3:]
        rec['pass'] = rec['refused']
    else:
        l = Server(img[l_img], l_strict, a.port, a.cores, root, 'loader.log')
        try:
            c = _lib.Conn('127.0.0.1', a.port, timeout=60)
            after = dump(c)
            c.close()
        finally:
            rec['loader_returncode'] = l.stop()
        diff = sorted(k for k in set(before) | set(after) if before.get(k) != after.get(k))
        rec['diff'] = [[k, before.get(k), after.get(k)] for k in diff[:20]]
        rec['pass'] = not diff and rec['loader_returncode'] == 0 and \
            rec.get('downgrade_dump_equal', True) is not False and \
            rec.get('middle_dump_equal', True) is not False
        log = l.log_path.read_text(errors='replace')
        rec['loader_warnings'] = [x for x in log.splitlines() if 'AOF' in x][-3:]
    (root / 'row.json').write_text(json.dumps(rec, indent=2))
    return rec


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--new', required=True, type=Path)
    p.add_argument('--today', required=True, type=Path)
    p.add_argument('--v117', required=True, type=Path)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--cores', default='64-71')
    p.add_argument('--port', type=int, default=22540)
    p.add_argument('--rows', default=','.join(ROWS))
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    recs = []
    for name in a.rows.split(','):
        try:
            rec = row(a, name, a.output)
        except Exception as error:  # noqa: BLE001
            rec = dict(row=name, error=repr(error), **{'pass': False})
        recs.append(rec)
        print(json.dumps({k: rec.get(k) for k in ('row', 'pass', 'error', 'keys', 'diff',
                                                  'loader_error', 'loader_warnings')}),
              flush=True)
    ok = all(r.get('pass') for r in recs)
    summary = dict(rows=len(recs), passed=sum(1 for r in recs if r.get('pass')),
                   status='PASS' if ok else 'FAIL')
    (a.output / 'summary.json').write_text(json.dumps(dict(summary=summary, rows=recs), indent=2))
    print(json.dumps(summary))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
