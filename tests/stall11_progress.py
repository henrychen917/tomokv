#!/usr/bin/env python3
"""stall11 S1 (AUD-D D-S1-1): held long reads progress while SAVE waits for an AOF rewrite.

Fused mode with --reorder 1. DEBUG AOF-REWRITE-PAUSE before-manifest stops a BGREWRITEAOF after
every owner's capture; the writer thread W then spins in the hook, so this battery sends reads
only (a write reply waits for W) and never uses W's connections or keys. SAVE from a connection
on thread X != W loops X's snapshot progress hook until the rewrite completes. From a third
thread R: GET of an X key (short), LRANGE 0 -1 of an X list and of an R list (long).

Pass: all three replies arrive while the rewrite is still paused, and X's held counters prove the
LRANGE was held and admitted by the hook (held_peak > 0, held_admissions rose, prepare
admissions did not: Preparing starts only after the rewrite). Before the fix the X LRANGE is
held and admitted only when SAVE's own snapshot prepares, after the pause is released.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import threading
import time

from _lib import Conn, wait_ready

NT_MIN = 3


def call(c, *args):
    c.send(*args)
    return c.read()


def owner_counts(c, owner):
    body = call(c, 'DEBUG', 'REORDER-STATE')
    assert isinstance(body, bytes), body
    for line in body.decode().split('\r\n'):
        if line.startswith('owner=%d ' % owner):
            return {k: int(v) for k, v in (x.split('=') for x in line.split()[1:])}
    raise AssertionError('owner %d missing from DEBUG REORDER-STATE' % owner)


def leg(args, engine, out):
    data = out / ('data-' + engine)
    shutil.rmtree(data, ignore_errors=True)
    data.mkdir(parents=True)
    with socket.socket() as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind(('127.0.0.1', args.port))
    cmd = ['taskset', '-c', args.cores, str(args.binary), '--port', str(args.port), '--bind', '127.0.0.1',
           '--dir', str(data), '--enable-debug-command', 'yes', '--save', '', '--appendonly', 'yes',
           '--thread-mode', '1s', '--reorder', '1', '--net-io', engine]
    log = open(out / ('server-' + engine + '.log'), 'w')
    server = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, env=dict(os.environ, LC_ALL='C'))
    result = dict(engine=engine, command=cmd)
    try:
        wait_ready('127.0.0.1', args.port, timeout=30, process=server)
        pool = {}
        for _ in range(400):
            c = Conn('127.0.0.1', args.port, timeout=args.hold + 20)
            pool.setdefault(call(c, 'DEBUG', 'IO-THREAD'), []).append(c)
            if len(pool) >= NT_MIN and min(len(v) for v in pool.values()) >= 6 and len(pool) == len(set(pool)):
                if sum(len(v) for v in pool.values()) >= 6 * len(pool) + 24:
                    break
        threads = sorted(pool)
        assert len(threads) >= NT_MIN and min(len(pool[t]) for t in threads) >= 6, \
            {t: len(v) for t, v in pool.items()}
        ctl = pool[threads[0]].pop()
        keys = ['k:%d' % i for i in range(512)]
        own = {}
        for key, (_, tid) in zip(keys, call(ctl, 'DEBUG', 'SHARDS', *keys)):
            own.setdefault(tid, []).append(key)
        lists = {}
        for t in threads:
            assert len(own.get(t, [])) >= 4, ('owner without keys', t)
            lists[t] = own[t][0]
            assert call(ctl, 'RPUSH', lists[t], *(['v' * 32] * 3000)) == 3000
            for _ in range(4):
                assert len(call(ctl, 'LRANGE', lists[t], 0, -1)) == 3000
        w = pool[threads[0]].pop()
        assert call(w, 'DEBUG', 'AOF-REWRITE-PAUSE', 'before-manifest') == b'OK'
        assert call(w, 'BGREWRITEAOF').startswith(b'Background append only file rewriting')
        marker = data / 'appendonlydir' / 'debug-aof-rewrite-stage'
        deadline = time.time() + 20
        while not marker.exists() and time.time() < deadline:
            time.sleep(0.01)
        assert marker.exists(), 'rewrite pause marker never appeared'
        alive = []
        for t in threads:
            c = pool[t].pop()
            c.sock.settimeout(1.0)
            try:
                call(c, 'PING')
                alive.append(t)
            except TimeoutError:
                pass
        paused = [t for t in threads if t not in alive]
        assert len(paused) == 1 and len(alive) >= 2, ('paused writer thread', paused)
        X, R = alive[0], alive[1]
        result.update(writer=paused[0], save_thread=X, reader_thread=R)
        obs = pool[R].pop()
        before = owner_counts(obs, X)
        save = pool[X].pop()
        save.sock.settimeout(args.hold + 30)
        save.send('SAVE')
        time.sleep(0.3)
        replies = {}

        def issue(tag, *cmd):
            c = pool[R].pop()
            start = time.time()
            c.send(*cmd)

            def read():
                reply = c.read()
                replies[tag] = (time.time() - start, len(reply) if isinstance(reply, list) else reply)
            thread = threading.Thread(target=read, daemon=True)
            thread.start()
            return thread
        readers = [issue('GET X key', 'GET', own[X][1]),
                   issue('LRANGE R list', 'LRANGE', lists[R], 0, -1),
                   issue('LRANGE X list', 'LRANGE', lists[X], 0, -1)]
        deadline = time.time() + args.hold
        while time.time() < deadline and len(replies) < 3:
            time.sleep(0.01)
        during = dict(replies)
        mid = owner_counts(obs, X)
        assert marker.exists(), 'the rewrite pause ended early'
        marker.unlink()
        save_reply = save.read()
        for thread in readers:
            thread.join(30)
        after = owner_counts(obs, X)
        result.update(answered_during_wait=sorted(during), replies={k: list(v) for k, v in replies.items()},
                      save_reply=save_reply.decode() if isinstance(save_reply, bytes) else str(save_reply),
                      owner_x_before=before, owner_x_during=mid, owner_x_after=after)
        assert save_reply == b'OK', save_reply
        assert sorted(replies) == ['GET X key', 'LRANGE R list', 'LRANGE X list'], replies
        assert replies['LRANGE X list'][1] == 3000 and replies['LRANGE R list'][1] == 3000, replies
        # Mechanism witnesses: the hook drove X during the wait, and the X read was held.
        assert mid['progress_passes'] > before['progress_passes'] + 100, 'progress hook not driven'
        assert mid['held_peak'] >= 1, 'the X LRANGE was never held: the probe did not engage'
        assert 'GET X key' in during and 'LRANGE R list' in during, ('control reads stalled', during)
        assert 'LRANGE X list' in during, \
            'held LRANGE on the SAVE thread waited for the whole rewrite (D-S1-1): %r' % (replies,)
        assert mid['held_admissions'] > before['held_admissions'], 'answered but not through held admission'
        assert mid['prepare_admissions'] == before['prepare_admissions'], 'admitted by Preparing, not the hook'
        result['verdict'] = 'ok'
        return result
    except BaseException as error:
        result['verdict'] = 'FAIL: %r' % (error,)
        raise
    finally:
        if server.poll() is None:
            server.kill()
        server.wait(30)
        log.close()
        (out / ('result-' + engine + '.json')).write_text(json.dumps(result, indent=2, default=str) + '\n')


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--hold', type=float, default=2.0)
    p.add_argument('--engines', default='uring,epoll')
    args = p.parse_args()
    os.environ['LC_ALL'] = 'C'
    args.output.mkdir(parents=True, exist_ok=True)
    failed = []
    for engine in args.engines.split(','):
        try:
            r = leg(args, engine, args.output)
            print('PASS stall11 S1 %s: X=%d LRANGE answered %.3f s into the paused rewrite; held_admissions %d -> %d'
                  % (engine, r['save_thread'], r['replies']['LRANGE X list'][0],
                     r['owner_x_before']['held_admissions'], r['owner_x_during']['held_admissions']), flush=True)
        except BaseException as error:
            failed.append(engine)
            print('FAIL stall11 S1 %s: %r' % (engine, error), flush=True)
        time.sleep(0.5)
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
