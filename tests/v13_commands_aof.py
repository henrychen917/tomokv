"""Check failed STORE logging, successful post-images and EXEC replay across a restart."""
import argparse
from pathlib import Path

from _gate_process import info, server
from _lib import RespError


def key(c, shard, prefix):
    for i in range(4096):  # Same bounded DEBUG SHARD search as tests/sort.py.
        name = f'{prefix}:{i}'
        if c.must('DEBUG', 'SHARD', name) == shard:
            return name
    raise AssertionError(f'no {prefix} on shard {shard}')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--strict', action='store_true')
    a = p.parse_args()
    data = (a.output / 'journal').resolve()
    data.mkdir(parents=True)
    options = ['--dir', data, '--shards', '16', '--thread-mode', '1s',
               '--strict-order', int(a.strict), '--net-io', 'epoll' if a.strict else 'uring',
               '--key-lb', '0', '--client-lb', '0', '--databases', 1 if a.strict else 16,
               '--appendonly', 'yes', '--appendfsync', 'always']

    def boot(phase):
        return server(a.binary, a.cores, a.port, a.output / phase, options)

    checks, failures = 0, 0

    def check(label, actual, want):
        nonlocal checks, failures
        checks += 1
        if actual != want:
            failures += 1
            print(f'FAIL {label} got {actual!r}, expected {want!r}')

    def records(c):
        stats = info(c, 'persistence')
        assert stats['aof_last_write_status'] == 'ok'
        return int(stats['aof_records_written'])

    def snapshot(c, phase):
        check(phase + ' source', c.must('LRANGE', src, 0, -1), [b'b', b'a'])
        check(phase + ' local destination', c.cmd('GET', local), b'keep')
        check(phase + ' EXEC sibling', c.cmd('GET', remote), b'sibling')
        check(phase + ' binary projection', c.cmd('LRANGE', projection, 0, -1), [b'b', b'a'])
        for name in (geo, result):
            check(phase + ' ' + name, c.cmd('ZSCORE', name, 'p'), b'9007199254740992')

    with boot('write') as (c, writer):
        src, geo, local, barrier = (key(c, 0, name) for name in ('src', 'geo', 'local', 'barrier'))
        remote, result, projection = (key(c, 1, name) for name in ('remote', 'result', 'projection'))
        c.must('RPUSH', src, 'b', 'a')
        c.must('GEOADD', geo, 180, '-85.05112878', 'p')
        for dst in (local, remote):
            c.must('SET', dst, 'keep')
        # Each fence is a confirmed, durable local write. An empty or stalled
        # producer cannot pass the negative checks by reporting a constant zero.
        def fence():
            c.must('INCR', barrier)
            return records(c)
        previous = fence()
        baseline = fence() - previous
        assert baseline > 0
        error = RespError("ERR One or more scores can't be converted into double")
        for dst in (local, remote):
            for args, want in [
                    (('SORT', src, 'STORE', dst), error),
                    (('GEOSEARCHSTORE', dst, geo, 'FROMMEMBER', 'absent', 'BYRADIUS', 1, 'km'),
                     RespError('ERR could not decode requested zset member'))]:
                before = records(c)
                check(args[0] + ' error', c.cmd(*args), want)
                check(args[0] + ' journal ' + dst, fence() - before, baseline)
                check(args[0] + ' sentinel', c.cmd('GET', dst), b'keep')
        c.must('MULTI')
        c.must('SET', remote, 'sibling')
        c.must('SORT', src, 'STORE', remote)
        c.must('GET', remote)
        check('EXEC', c.cmd('EXEC'), [b'OK', error, b'sibling'])
        check('SORT STORE', c.cmd('SORT', src, 'BY', 'no', 'GET', b'#\0x', 'STORE', projection), 2)
        check('GEOSEARCHSTORE', c.cmd('GEOSEARCHSTORE', result, geo, 'FROMMEMBER', 'p',
                                      'BYRADIUS', 1, 'km'), 1)
        snapshot(c, 'write')
    with boot('replay') as (c, replay):
        assert writer.pid != replay.pid and int(info(c, 'persistence')['aof_replayed_records']) > 0
        snapshot(c, 'replay')
    print(f'{checks - failures}/{checks} passed')
    return bool(failures)


if __name__ == '__main__':
    raise SystemExit(main())
