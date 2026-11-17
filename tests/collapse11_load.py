#!/usr/bin/env python3
"""collapse11 directed load (never starts a server): atomic multi-key writes and reads over a few
keys from several connections. Every MSET writes ONE token to all of its keys; every MGET must
return equal values (or all nils): a torn MGET is a violation. Every reply is type-checked.

Recipes (TomoKV 1.1 stabilization, `git show ba4d702dec4bd889b27beadc034c4c8b3fa25054:MEASURE-REQUEST-collapse11.md`):
  * MVCC cleanup race after a shard move (thread-sanitizer server, --atomic 1, key-lb on):
      collapse11_load.py --port P --seconds 240 --conns 8 --keys 8 --pipeline 16 \
          --mget-frac 0.5 --del-frac 0.05 --exec-frac 0 --rotate 3
    --rotate moves the hot key set every few seconds so the key load balancer keeps moving shards.
  * Incidental hang (release binaries, --atomic 1): pipelined MULTI/MSET/EXEC beside bare MSET on
    the same keys from two connections stops every connection within seconds:
      collapse11_load.py --port P --seconds 15 --conns 2 --keys 8 --pipeline 16 \
          --mget-frac 0 --del-frac 0 --exec-frac 0.5 --reply-timeout 8
Prints one JSON line; exits 1 on a violation, an error reply or a reply timeout.
"""
import argparse
import json
import random
import socket
import threading
import time


class Wire:
    def __init__(self, port, timeout):
        self.s = socket.create_connection(('127.0.0.1', port), timeout)
        self.s.settimeout(timeout)
        self.buf = b''
        self.pos = 0

    def send(self, cmds):
        out = []
        for args in cmds:
            out.append(b'*%d\r\n' % len(args))
            for a in args:
                a = a if isinstance(a, bytes) else str(a).encode()
                out.append(b'$%d\r\n%s\r\n' % (len(a), a))
        self.s.sendall(b''.join(out))

    def _fill(self):
        chunk = self.s.recv(1 << 20)
        if not chunk:
            raise EOFError('server closed')
        if self.pos:
            self.buf = self.buf[self.pos:]
            self.pos = 0
        self.buf += chunk

    def _line(self):
        while True:
            i = self.buf.find(b'\r\n', self.pos)
            if i >= 0:
                line = self.buf[self.pos:i]
                self.pos = i + 2
                return line
            self._fill()

    def read(self):
        line = self._line()
        t, rest = line[:1], line[1:]
        if t == b'+':
            return rest.decode()
        if t == b'-':
            return Exception(rest.decode())
        if t == b':':
            return int(rest)
        if t == b'$':
            n = int(rest)
            if n < 0:
                return None
            while len(self.buf) - self.pos < n + 2:
                self._fill()
            v = self.buf[self.pos:self.pos + n]
            self.pos += n + 2
            return v
        if t == b'*':
            n = int(rest)
            if n < 0:
                return None
            return [self.read() for _ in range(n)]
        raise ValueError('bad reply type %r' % line[:20])

    def call(self, cmds):
        self.send(cmds)
        return [self.read() for _ in cmds]


def key_set(o, start):
    if o.rotate > 0:
        phase = int((time.monotonic() - start) / o.rotate)
        return [('%s:p%d:k%d' % (o.prefix, phase, i)).encode() for i in range(o.keys)]
    return [('%s:k%d' % (o.prefix, i)).encode() for i in range(o.keys)]


def worker(o, idx, stats, lock, stop, start):
    rnd = random.Random(o.seed * 1000 + idx)
    local = {'mset': 0, 'mget': 0, 'del': 0, 'exec': 0, 'torn': 0, 'errors': 0, 'bad': []}

    def bad(text):
        local['errors'] += 1
        if len(local['bad']) < 10:
            local['bad'].append(text)

    try:
        w = Wire(o.port, o.reply_timeout)
        if o.databases > 1 and w.call([('SELECT', idx % o.databases)])[0] != 'OK':
            raise RuntimeError('SELECT refused')
        seq = 0
        while not stop.is_set():
            keys = key_set(o, start)
            cmds, kinds = [], []
            for _ in range(o.pipeline):
                r = rnd.random()
                if r < o.mget_frac:
                    cmds.append(['MGET'] + keys)
                    kinds.append(('mget', len(keys)))
                elif r < o.mget_frac + o.del_frac:
                    cmds.append(['DEL'] + keys)
                    kinds.append(('del', len(keys)))
                elif r < o.mget_frac + o.del_frac + o.exec_frac:
                    seq += 1
                    tok = b'x%d-%d' % (idx, seq)
                    cmds += [['MULTI'], ['MSET'] + [y for k in keys for y in (k, tok)], ['EXEC']]
                    kinds += [('multi', 0), ('queued', 0), ('exec', len(keys))]
                else:
                    seq += 1
                    tok = b'c%d-%d' % (idx, seq)
                    cmds.append(['MSET'] + [y for k in keys for y in (k, tok)])
                    kinds.append(('mset', len(keys)))
            for (kind, n), rep in zip(kinds, w.call(cmds)):
                if isinstance(rep, Exception):
                    bad('%s: %s' % (kind, rep))
                    continue
                if kind == 'mset':
                    local['mset'] += 1
                    ok = rep == 'OK'
                elif kind == 'mget':
                    local['mget'] += 1
                    ok = isinstance(rep, list) and len(rep) == n
                    if ok and len(set(rep)) > 1:
                        local['torn'] += 1
                        bad('torn mget: %r' % (rep,))
                elif kind == 'del':
                    local['del'] += 1
                    ok = isinstance(rep, int)
                elif kind == 'multi':
                    ok = rep == 'OK'
                elif kind == 'queued':
                    ok = rep == 'QUEUED'
                else:
                    local['exec'] += 1
                    ok = isinstance(rep, list) and len(rep) == 1 and rep[0] == 'OK'
                if not ok:
                    bad('%s: unexpected %r' % (kind, rep))
    except Exception as exc:
        bad('connection %d: %r' % (idx, exc))
    with lock:
        for k in ('mset', 'mget', 'del', 'exec', 'torn', 'errors'):
            stats[k] = stats.get(k, 0) + local[k]
        stats.setdefault('bad', []).extend(local['bad'][:5])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--port', type=int, required=True)
    ap.add_argument('--seconds', type=float, default=60)
    ap.add_argument('--conns', type=int, default=8)
    ap.add_argument('--keys', type=int, default=8)
    ap.add_argument('--pipeline', type=int, default=8)
    ap.add_argument('--databases', type=int, default=1)
    ap.add_argument('--mget-frac', type=float, default=0.4)
    ap.add_argument('--del-frac', type=float, default=0.1)
    ap.add_argument('--exec-frac', type=float, default=0.0)
    ap.add_argument('--rotate', type=float, default=0.0, help='change the key set every S seconds')
    ap.add_argument('--reply-timeout', type=float, default=60)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--prefix', default='c11')
    o = ap.parse_args()
    stats, lock, stop = {}, threading.Lock(), threading.Event()
    start = time.monotonic()
    threads = [threading.Thread(target=worker, args=(o, i, stats, lock, stop, start), daemon=True)
               for i in range(o.conns)]
    for t in threads:
        t.start()
    time.sleep(o.seconds)
    stop.set()
    for t in threads:
        t.join(timeout=o.reply_timeout + 10)
    stats['alive_threads'] = sum(t.is_alive() for t in threads)
    stats['seconds'] = round(time.monotonic() - start, 1)
    print(json.dumps(stats))
    return 1 if stats.get('torn') or stats.get('errors') or stats['alive_threads'] else 0


if __name__ == '__main__':
    raise SystemExit(main())
