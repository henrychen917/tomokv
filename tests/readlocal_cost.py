#!/usr/bin/env python3
"""What a read costs, holds and reports when the worker that parsed it answers it itself (read-local 1).

- The slow log, latency-tracking and the per-command histograms see such a read, and switching them
  on does not send the reads to the owners. The entries are those of Redis 7.4.
- A value that the owner would lend is lent: unread replies do not hold a copy each.
- Hashes of up to 8,192 fields that fit the one limit are served; one that does not fit is refused a few
  times, not on every read; hashes nobody reads any more do not keep new ones out.
- With maxmemory the reads stay local, and a key that is only read this way is not idle.
- An MGET with more keys than the workers take in one turn each goes to the owners."""
import argparse
from pathlib import Path
import socket
import sys
import time
import traceback

from authfix import Resp, Run, Server

KEYS = [f'k{i}' for i in range(64)]


def info(c, section):
    rows = {}
    for line in bytes(c.cmd('INFO', section)).decode().splitlines():
        if ':' in line and not line.startswith('#'):
            name, value = line.split(':', 1)
            rows[name] = value
    return rows


def local(c):
    rows = {**info(c, 'stats'), **info(c, 'server')}
    return {k: int(v) for k, v in rows.items() if k.startswith(('read_local', 'hash_view')) and v.isdigit()}


def calls(c, name):
    row = info(c, 'commandstats').get('cmdstat_' + name, 'calls=0')
    return int(row.split(',')[0].split('=')[1])


def reported(c):
    """Every read is in the slow log and in the histogram of its command."""
    for key in KEYS:
        c.cmd('SET', key, 'v')
        c.cmd('HSET', 'h' + key, 'a', '1')
        for _ in range(3): c.cmd('HGETALL', 'h' + key)
    c.cmd('CONFIG', 'SET', 'latency-tracking', 'yes')
    c.cmd('CONFIG', 'SET', 'slowlog-max-len', '1000')
    c.cmd('CONFIG', 'SET', 'slowlog-log-slower-than', '0')
    c.cmd('SLOWLOG', 'RESET')
    for key in KEYS:
        c.cmd('GET', key)
        c.cmd('HGET', 'h' + key, 'a')
        c.cmd('MGET', key, key)
    entries = [tuple(e[3]) for e in c.cmd('SLOWLOG', 'GET', '1000')]
    c.cmd('CONFIG', 'SET', 'slowlog-log-slower-than', '-1')
    seen = [e for e in entries if e[0].upper() in (b'GET', b'HGET', b'MGET')]
    tracked = info(c, 'latencystats')
    return seen[::-1], sorted(k for k in tracked if k.endswith(('_get', '_hget', '_mget')))


def until_view(c, name, fields):
    """Reads the hash until its owner has built a view: how many reads that took, 0 if none was built. The reads pay for it, and
    each does one go of a long build, at least one field."""
    built = local(c)['read_local_hash_views_built']
    for reads in range(1, 3 + fields):
        whole = c.cmd('HGETALL', name)
        assert len(whole) == 2 * fields, len(whole)
        if local(c)['read_local_hash_views_built'] > built: return reads
    return 0


def rss(pid):
    for line in open(f'/proc/{pid}/status'):
        if line.startswith('VmRSS'): return int(line.split()[1]) >> 10


def probe(run, label, server):
    with Resp(server.port) as c:
        before = local(c)
        entries, tracked = reported(c)
        after = local(c)
        run.check(label + ': slow log entries of Redis', entries, run.reference[0])
        run.check(label + ': histograms of Redis', tracked, run.reference[1])
        run.check(label + ': reads stay local with both on',
                  after['read_local_hits'] - before['read_local_hits'] > 3 * len(KEYS) // 2, True)
        # A pipeline of reads is one run on one reading of the clock, and split again when it is slow.
        c.cmd('CONFIG', 'SET', 'latency-tracking', 'no')
        c.cmd('CONFIG', 'SET', 'slowlog-log-slower-than', '0')
        c.cmd('SLOWLOG', 'RESET')
        with socket.create_connection(('127.0.0.1', server.port), timeout=5) as s:
            s.sendall(b''.join(b'GET %s\r\n' % k.encode() for k in KEYS) * 20)
            want, got = 20 * len(KEYS) * len(b'$1\r\nv\r\n'), 0
            while got < want: got += len(s.recv(1 << 16))
        run.check(label + ': pipelined reads are logged',
                  sum(e[3][0].upper() == b'GET' for e in c.cmd('SLOWLOG', 'GET', '1000')) > 100, True)
        c.cmd('CONFIG', 'SET', 'slowlog-log-slower-than', '10000')

        # Loans: twelve unread replies of 16 MB are one value, not twelve.
        if server.lends:
            size = 16 << 20
            for i in range(4): c.cmd('SET', f'big{i}', b'x' * size)
            base, socks = rss(server.process.pid), []
            for i in range(12):
                s = socket.create_connection(('127.0.0.1', server.port), timeout=30)
                s.sendall(b'GET big%d\r\n' % (i % 4))
                socks.append(s)
            time.sleep(1)
            grown = rss(server.process.pid) - base
            run.check(label + f': twelve unread 16 MB replies are lent (grew {grown < 64})', grown < 64, True)
            for s in socks:
                need = len(b'$%d\r\n' % size) + size + 2
                while need: need -= len(s.recv(min(need, 1 << 20))) or need
                s.close()
            for i in range(4): c.cmd('DEL', f'big{i}')

        # Hashes: YCSB's ten fields of 100 bytes, one of 1000 fields, one with a large value.
        shapes = dict(ycsb=(10, 100), many=(1000, 8), wide=(2, 9000))
        for shape, (fields, size) in shapes.items():
            names = [f'{shape}{i}' for i in range(24)]
            for name in names:
                c.cmd('HSET', name, *[x for f in range(fields) for x in (f'f{f}', 'v' * size)])
            needed = [until_view(c, name, fields) for name in names]
            run.check(label + f': {shape} hashes get a view after {max(needed)} reads at most', min(needed) > 0, True)
            before = local(c)['read_local_hash_hits']
            for name in names: c.cmd('HGETALL', name)
            run.check(label + f': {shape} hashes are served locally',
                      local(c)['read_local_hash_hits'] - before >= 12, True)
        limit = local(c).get('hash_view_limit', 0) or 512 << 10
        run.check(label + ': the limit is named', 'hash_view_limit' in local(c), True)
        # Too large: the refusals stop, the replies are right.
        huge = 'v' * (limit + 1)
        c.cmd('HSET', 'huge', 'f', huge)
        before = local(c)['read_local_hash_refused_cap']
        for _ in range(300): assert c.cmd('HLEN', 'huge') == 1
        refused = local(c)['read_local_hash_refused_cap'] - before
        run.check(label + ': a hash that is too large is refused a few times', 1 <= refused <= 9, True)
        # Fill the caches, never read those again, and read new ones.
        value, total = 'v' * 15000, 16 * limit // 15000 + 200
        for i in range(total):
            c.cmd('HSET', f'cold{i}', 'f', value)
            for _ in range(2): c.cmd('HGETALL', f'cold{i}')
        fresh = [f'hot{i}' for i in range(48)]
        for name in fresh: c.cmd('HSET', name, 'f', value)
        for _ in range(30):
            for name in fresh: c.cmd('HGETALL', name)
        before = local(c)['read_local_hash_hits']
        for name in fresh: c.cmd('HGETALL', name)
        run.check(label + ': new hashes get in when the limit is reached',
                  local(c)['read_local_hash_hits'] - before >= 24, True)
        rows = {**info(c, 'stats'), **info(c, 'server')}
        run.check(label + ': views within the limit',
                  int(rows['hash_view_physical_bytes']) <= 16 * limit, True)

        # MGET: narrow is local, very wide goes to the owners, and both are right.
        wide = [f'w{i}' for i in range(6000)]
        for at in range(0, len(wide), 500):
            c.cmd('MSET', *[x for k in wide[at:at + 500] for x in (k, k)])
        before = local(c)['read_local_mget_local_hits']
        assert c.cmd('MGET', *wide) == [k.encode() for k in wide]
        run.check(label + ': a very wide MGET is split among the owners',
                  local(c)['read_local_mget_local_hits'] - before, 0)
        strict = label.startswith('strict')  # its MGET has a common read point and is never local
        for at in range(0, 640, 32):
            assert c.cmd('MGET', *wide[at:at + 32]) == [k.encode() for k in wide[at:at + 32]]
        run.check(label + ': a narrow MGET is local', local(c)['read_local_mget_local_hits'] - before > 0, not strict)

        # maxmemory: still local, and reads count as use.
        c.cmd('FLUSHALL')
        c.cmd('CONFIG', 'SET', 'maxmemory-policy', 'allkeys-lfu')
        c.cmd('CONFIG', 'SET', 'maxmemory', '1gb')
        for key in KEYS: c.cmd('SET', key, 'v')
        c.cmd('SET', 'left', 'v')
        before, rounds = local(c)['read_local_hits'], 200
        for _ in range(rounds):
            for key in KEYS: assert c.cmd('GET', key) == b'v'
        run.check(label + ': reads stay local with maxmemory',
                  local(c)['read_local_hits'] - before > rounds * len(KEYS) // 2, True)
        often = [c.cmd('OBJECT', 'FREQ', key) for key in KEYS]
        run.check(label + ': local reads count as use', min(often) > c.cmd('OBJECT', 'FREQ', 'left'), True)
        # The clock of the other policies ticks too seldom for a live test (v13-e7 has it).
        c.cmd('CONFIG', 'SET', 'maxmemory-policy', 'allkeys-lru')
        before = local(c)['read_local_hits']
        for key in KEYS: assert c.cmd('GET', key) == b'v'
        run.check(label + ': reads stay local under LRU', local(c)['read_local_hits'] - before > len(KEYS) // 2, True)
        assert max(c.cmd('OBJECT', 'IDLETIME', key) for key in KEYS) == 0


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.oracle, True)
    with Server(run, 'redis', '', extra=[]) as server, Resp(server.port) as c:
        reference = reported(c)
    assert len(reference[0]) == 3 * len(KEYS)
    failures = run.finish()
    run = Run(args, args.binary, False)
    run.reference = reference
    for label, databases, extra in (('default', 1, []), ('strict', 16, ['--strict-order', '1']),
                                    ('epoll', 16, ['--net-io', 'epoll']),
                                    ('strict-epoll-reorder', 1, ['--strict-order', '1', '--net-io', 'epoll', '--reorder', '1'])):
        args.databases = databases
        try:
            with Server(run, label, '1s', extra=['--read-local', '1', *extra]) as server:
                server.lends = True
                probe(run, label, server)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed every case', False, True)
    failures += run.finish()
    print(f'readlocal_cost: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
