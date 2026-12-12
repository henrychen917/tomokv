#!/usr/bin/env python3
"""STRICT8CHAIN live checks of pipelined MSET chains through the write-gate poll on one server image
(strict engine, read-local 0).

Pipelined cross-shard MSET chains over real sockets (each MSET's fragments gate on its predecessor
and are released by the owner's poll): duplicate keys keep the later value, read-your-own-writes
after a chain, a GET between two MSETs reads what precedes it, a GET of a later MSET's key reads the
older value, eight MSETs mixed with loads, a 64-MSET chain over 16 keys; commandstats count every
MSET; no squash counter exists (the item-3 squash was removed, strict9int) and no ready-hint
counter exists (the item-2 ready hints were removed, strict11info). Exit 0 when every check holds.
The server is CPU-pinned, booted with LC_ALL=C and stopped by its PID.
"""
import argparse, json, os, signal, socket, subprocess, sys, time
from pathlib import Path


def resp(*args):
    out = b'*%d\r\n' % len(args)
    for a in args:
        a = a if isinstance(a, bytes) else str(a).encode()
        out += b'$%d\r\n%s\r\n' % (len(a), a)
    return out


def read_reply(f):
    line = f.readline()
    t = line[:1]
    if t in (b'+', b':'):
        return line[1:-2].decode()
    if t == b'-':
        return line[:-2].decode()
    if t == b'$':
        n = int(line[1:])
        return None if n < 0 else f.read(n + 2)[:-2].decode()
    if t == b'*':
        return [read_reply(f) for _ in range(int(line[1:]))]
    raise RuntimeError('bad reply %r' % line)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='24-31')
    p.add_argument('--port', type=int, default=22060)
    p.add_argument('--net', default='uring')
    p.add_argument('--reorder', default='0')
    p.add_argument('--repeat', type=int, default=3)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    data = a.output / 'data'
    data.mkdir(exist_ok=True)
    env = dict(os.environ, LC_ALL='C')
    cmd = ['taskset', '-c', a.cores, a.binary, '--port', str(a.port), '--bind', '127.0.0.1',
           '--thread-mode', '1s', '--read-local', '0', '--reorder', a.reorder, '--atomic', '1',
           '--shards', '-1', '--net-io', a.net, '--save', '', '--appendonly', 'no', '--tls-port', '0',
           '--protected-mode', 'no', '--dir', str(data), '--databases', '16', '--strict-order', '1',
           '--wb-policy', '2', '--wb-small-pipe', '64', '--key-lb', '0', '--client-lb', '0']
    log = open(a.output / 'server.log', 'w')
    server = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, env=env)
    deadline = time.time() + 30
    while True:
        try:
            socket.create_connection(('127.0.0.1', a.port), timeout=0.2).close()
            break
        except OSError:
            if time.time() > deadline or server.poll() is not None:
                print('FAIL server did not start'); return 1
            time.sleep(0.1)
    results = []

    def pipeline(cmds, timeout=10):
        s = socket.create_connection(('127.0.0.1', a.port), timeout=timeout)
        f = s.makefile('rb')
        s.sendall(b''.join(resp(*c) for c in cmds))
        out = [read_reply(f) for _ in cmds]
        s.close()
        return out

    def info():
        r = pipeline([('INFO', 'all')])[0]
        return {l.split(':')[0]: l.split(':', 1)[1] for l in r.split('\r\n') if ':' in l}

    def check(name, got, want):
        ok = got == want
        results.append(dict(check=name, status='PASS' if ok else 'FAIL', got=got, want=want))
        print('PASS' if ok else 'FAIL', name, '' if ok else 'got=%r want=%r' % (got, want), flush=True)

    try:
        before = info()
        for rep in range(a.repeat):
            k = lambda name: 'r%d:%s' % (rep, name)
            r = pipeline([('MSET', k('a'), '1', k('b'), '2', k('x1'), '1'), ('MSET', k('a'), '3', k('c'), '4', k('x2'), '2'),
                          ('GET', k('a')), ('GET', k('c'))])
            check('duplicate-key-later-value', r, ['OK', 'OK', '3', '4'])
            r = pipeline([('MSET', k('k1'), 'v1', k('k2'), 'v2'), ('MSET', k('k3'), 'v3', k('k4'), 'v4'),
                          ('MGET', k('k1'), k('k3'), k('k4'))])
            check('ryow-pipelined-mset-keys', r, ['OK', 'OK', ['v1', 'v3', 'v4']])
            pipeline([('SET', k('p'), 'old'), ('SET', k('q'), 'old')])
            r = pipeline([('MSET', k('p'), 'new1', k('r'), '1'), ('GET', k('p')), ('MSET', k('q'), 'new2', k('s'), '2'),
                          ('GET', k('q'))])
            check('load-between-msets', r, ['OK', 'new1', 'OK', 'new2'])
            pipeline([('SET', k('c2'), 'old')])
            r = pipeline([('MSET', k('z1'), '1', k('z2'), '2'), ('GET', k('c2')), ('MSET', k('c2'), 'new', k('z3'), '3'),
                          ('GET', k('c2'))])
            check('load-reads-older-value', r, ['OK', 'old', 'OK', 'new'])
            keys = [k('w%d' % i) for i in range(32)]
            cmds = []
            for j in range(8):
                cmds.append(('MSET',) + tuple(x for i in range(4) for x in (keys[(j * 4 + i) % 32], 'g%d' % j)))
                if j % 2:
                    cmds.append(('GET', k('zz%d' % j)))
            cmds.append(('MGET',) + tuple(keys))
            r = pipeline(cmds)
            check('eight-msets-with-loads', r[:-1], [('OK' if c[0] == 'MSET' else None) for c in cmds[:-1]])
            check('eight-msets-values', r[-1], ['g%d' % (i // 4) for i in range(32)])
            chain = [k('h%d' % i) for i in range(16)]
            cmds = [('MSET',) + tuple(x for i in range(4) for x in (chain[(j * 3 + i * 5) % 16], 'c%d' % j))
                    for j in range(64)]
            want = {}
            for j, c in enumerate(cmds):
                for i in range(1, len(c), 2):
                    want[c[i]] = c[i + 1]
            r = pipeline(cmds + [('MGET',) + tuple(chain)])
            check('chain64-replies', r[:-1], ['OK'] * 64)
            check('chain64-values', r[-1], [want.get(key) for key in chain])
        after = info()
        mset = lambda d: int(d.get('cmdstat_mset', 'calls=0').split('calls=')[1].split(',')[0]) if 'cmdstat_mset' in d else 0
        sent = a.repeat * (2 + 2 + 2 + 2 + 8 + 64)
        check('commandstats-counts-every-mset', mset(after) - mset(before), sent)
        check('no-squash-counters', sorted(key for key in after if key.startswith('strict_squash')), [])
        check('no-hint-counters', sorted(key for key in after if key in (
            'strict_hints_sent', 'strict_hinted_chains', 'strict_full_polls')), [])
    finally:
        server.send_signal(signal.SIGTERM)
        try:
            rc = server.wait(timeout=60)
        except subprocess.TimeoutExpired:
            server.kill(); rc = server.wait()
        log.close()
    status = 'PASS' if all(r['status'] == 'PASS' for r in results) and rc == 0 else 'FAIL'
    (a.output / 'result.json').write_text(json.dumps(dict(status=status, server_exit=rc, checks=results), indent=1))
    print('RESULT', status, 'server_exit', rc)
    return 0 if status == 'PASS' else 1


if __name__ == '__main__':
    sys.exit(main())
