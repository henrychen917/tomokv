#!/usr/bin/env python3
"""stall11 S4 (AUD-C C3): a deadline whose expire-index registration fails to allocate.

DEBUG TABLE-ALLOC-FAIL 1 fails the next table allocation. Each case prepares one shard so that
giving key k a deadline needs an index allocation, then sends the command:
  A  index capacity 0 (grown index released), k keeps a TTL slot (SET EX, PERSIST):
     EXPIRE k 1 / GETEX k EX 1 / PEXPIREAT k now+1000: the in-place deadline paths.
  B  index capacity 0, k created without a TTL (no slot): EXPIRE k 1, the replacement path.
  C  index at its growth trigger (16 slots, 10 live, 1 tombstone), k persisted: EXPIRE k 1;
     the growth allocation fails.
Correct: the command fails with an error and k keeps no TTL, or it succeeds and k is reaped by
active expiry within 1.5 s of its deadline with no access to k. Before the fix every case
replied success and k was never reaped while idle (only on access), in v1.0 and 1.1, armed and
unarmed. Case A must now fail cleanly (it proves the injected failure reached the
registration); case C succeeds (growth is best effort) and is reaped.
SET EX/PX/EXAT/PXAT/GET, SETEX and PSETEX also assert clean failure and an unchanged value
at capacity 0. A new key is removed before arming, so DEL cannot consume the injection.
"""
import argparse
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import time

from _lib import Conn, RespError, wait_ready


def call(c, *args):
    c.send(*args)
    return c.read()


def stat(c, name):
    for line in call(c, 'INFO', 'stats').decode().split('\r\n'):
        if line.startswith(name + ':'):
            return int(line.split(':', 1)[1])
    raise AssertionError(name)


def shards_with_keys(c, need):
    names = ['ttlidx:%d' % i for i in range(8192)]
    by = {}
    for name, (sid, _) in zip(names, call(c, 'DEBUG', 'SHARDS', *names)):
        by.setdefault(sid, []).append(name)
    pools = [keys for _, keys in sorted(by.items()) if len(keys) >= need]
    assert pools, 'no shard with %d probe keys' % need
    return pools


def run_case(c, keys, case, command):
    k, helpers = keys[0], keys[1:]
    if case in ('A', 'C'):
        assert call(c, 'SET', k, 'value', 'EX', 1000) == b'OK'
    else:
        assert call(c, 'SET', k, 'value') == b'OK'
    grow = helpers[:11] if case in ('A', 'B') else helpers[:10]
    for h in grow:
        assert call(c, 'SET', h, 'v', 'EX', 1000) == b'OK'
    if case in ('A', 'C'):
        assert call(c, 'PERSIST', k) == 1
    if case in ('A', 'B'):
        assert call(c, 'DEL', *grow) == len(grow)  # population 0 releases the grown index
    assert call(c, 'TTL', k) == -1
    new_key = command == 'SET-NEW'
    if new_key:
        assert call(c, 'DEL', k) == 1
    before = stat(c, 'expired_keys')
    dbsize = call(c, 'DBSIZE')
    assert call(c, 'DEBUG', 'TABLE-ALLOC-FAIL', 1) == b'OK'
    if command == 'EXPIRE':
        reply = call(c, 'EXPIRE', k, 1)
    elif command == 'GETEX':
        reply = call(c, 'GETEX', k, 'EX', 1)
    elif command == 'PEXPIREAT':
        reply = call(c, 'PEXPIREAT', k, int(time.time() * 1000) + 1000)
    elif command == 'SET-PX':
        reply = call(c, 'SET', k, 'other', 'PX', 1000)
    elif command in ('SET-EXAT', 'SET-PXAT'):
        option = command.split('-')[1]
        deadline = int(time.time()) + 1 if option == 'EXAT' else int(time.time() * 1000) + 1000
        reply = call(c, 'SET', k, 'other', option, deadline)
    elif command in ('SETEX', 'PSETEX'):
        reply = call(c, command, k, 1 if command == 'SETEX' else 1000, 'other')
    elif command == 'SET-GET':
        reply = call(c, 'SET', k, 'other', 'EX', 1, 'GET')
    else:
        reply = call(c, 'SET', k, 'other', 'EX', 1)
    ttl = call(c, 'TTL', k)
    assert call(c, 'DEBUG', 'TABLE-ALLOC-FAIL', 0) == b'OK'
    unchanged = not isinstance(reply, RespError) or call(c, 'GET', k) == (None if new_key else b'value')
    time.sleep(2.5)  # deadline + 1.5 s with no access to k
    reaped = stat(c, 'expired_keys') - before
    left = call(c, 'DBSIZE')
    outcome = dict(case=case, command=command, reply=str(reply), ttl=ttl, reaped=reaped,
                   dbsize_before=dbsize, dbsize_after=left)
    # A new or replaced value answers as for a table that cannot grow (RELEASE-1.3.md).
    said = reply.args[0].lower() if isinstance(reply, RespError) else b''
    failed_cleanly = ((b'memory' in said or said == b'err keyspace insert failed')
                      and ttl == (-2 if new_key else -1) and unchanged and left == dbsize)
    reaped_ok = (not isinstance(reply, RespError)) and reaped == 1 and left == dbsize - (not new_key)
    outcome['verdict'] = ('failed cleanly' if failed_cleanly else 'reaped' if reaped_ok else
                          'DEFECT: accepted, never reaped while idle')
    # Clean up k and helpers for the next case on a different shard.
    call(c, 'DEL', k, *helpers)
    return outcome, failed_cleanly or reaped_ok


def leg(args, mode, read_local):
    tag = '%s-rl%s' % (mode, read_local)
    data = args.output / ('data-' + tag)
    shutil.rmtree(data, ignore_errors=True)
    data.mkdir(parents=True)
    with socket.socket() as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind(('127.0.0.1', args.port))
    cmd = ['taskset', '-c', args.cores, str(args.binary), '--port', str(args.port), '--bind', '127.0.0.1',
           '--dir', str(data), '--save', '', '--appendonly', 'no', '--enable-debug-command', 'yes',
           '--thread-mode', mode, '--read-local', read_local, '--shards', '16']
    log = open(args.output / ('server-' + tag + '.log'), 'w')
    server = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, env=dict(os.environ, LC_ALL='C'))
    failures = []
    try:
        wait_ready('127.0.0.1', args.port, timeout=30, process=server)
        c = Conn('127.0.0.1', args.port, timeout=30)
        plan = [('A', 'EXPIRE'), ('A', 'GETEX'), ('A', 'PEXPIREAT'), ('B', 'EXPIRE'), ('C', 'EXPIRE'),
                ('A', 'SET-NEW'), ('A', 'SET-REPLACE'), ('A', 'SET-PX'), ('A', 'SET-EXAT'),
                ('A', 'SET-PXAT'), ('A', 'SETEX'), ('A', 'PSETEX'), ('A', 'SET-GET')]
        pools = shards_with_keys(c, 16)
        assert len(pools) >= len(plan), 'not enough shards'
        for (case, command), keys in zip(plan, pools):
            outcome, good = run_case(c, keys, case, command)
            if case == 'A' and good and outcome['verdict'] != 'failed cleanly':
                good = False
                outcome['verdict'] += ' (case A must fail cleanly: the injection missed the registration)'
            if case == 'C' and good and outcome['verdict'] != 'reaped':
                good = False
                outcome['verdict'] += ' (case C: growth is best effort, the registration must land)'
            print('%s %s case %s %-11s reply=%-24s ttl=%-3s reaped=%s -> %s' % (
                'ok  ' if good else 'FAIL', tag, case, command,
                outcome['reply'][:24], outcome['ttl'], outcome['reaped'], outcome['verdict']), flush=True)
            if not good:
                failures.append((case, command))
    finally:
        if server.poll() is None:
            server.kill()
        server.wait(30)
        log.close()
    assert not failures, failures


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    os.environ['LC_ALL'] = 'C'
    args.output.mkdir(parents=True, exist_ok=True)
    failed = []
    for mode, read_local in (('1s', '1'), ('1s', '0'), ('1s', '0')):
        try:
            leg(args, mode, read_local)
            print('PASS stall11 S4 %s read-local %s' % (mode, read_local), flush=True)
        except BaseException as error:
            failed.append((mode, read_local))
            print('FAIL stall11 S4 %s read-local %s: %r' % (mode, read_local, error), flush=True)
        time.sleep(0.5)
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
