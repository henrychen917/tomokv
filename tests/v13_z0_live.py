"""Release configuration and connection-command regressions. No rate runs."""
import argparse
import os
from pathlib import Path
import re
import tempfile
import time

from _gate_process import cpu_spec, info, server
from _lib import encode, RespError

retired = """pass-requests uring-recv-ring wb-policy wb-small-pipe wb-complete-wait-us
wb-complete-visits accept-balance net-incoming-cpu net-busy-poll-us net-prefer-busy-poll
key-lb-damping embed-budget""".split()


def effects(c):
    for verb in ('INFO', 'LIST'):
        cmd = ('CLIENT', verb)
        line = c.must(*cmd)
        seen = int(re.search(rb' qbuf=(\d+) ', line)[1])
        check(seen == len(encode(*cmd)), (verb, seen, len(encode(*cmd))))
    before = int(info(c, 'PERSISTENCE')['rdb_saves'])
    assert c.must('MULTI') == b'OK'
    assert c.must('SET', 'z0', 'committed') == b'QUEUED'
    assert c.must('BGSAVE') == b'QUEUED'
    result = c.must('EXEC')
    check(result == [b'OK', b'Background saving scheduled'], ('EXEC', result))
    until = time.monotonic() + 5
    while time.monotonic() < until:
        row = info(c, 'PERSISTENCE')
        if int(row['rdb_saves']) > before and row['rdb_bgsave_in_progress'] == '0':
            assert row['rdb_last_bgsave_status'] == 'ok'
            break
        time.sleep(.01)
    else:
        check(False, 'scheduled save never finished')


def check(ok, label):
    if not ok:
        errors.append(label)
        print('FAIL', label, flush=True)


def run(root, strict, db, backend, value, loan):
    config = root / 'release.conf'
    config.write_text('')
    flags = ['--strict-order', strict, '--net-io', backend, '--shards', 16]
    if value is not None:
        flags += ['--client-lb', value, '--reorder', value, '--zc-min', loan]
    stored = {'lfu-log-factor': '11', 'lfu-decay-time': '2', 'active-expire-effort': '2',
              'tls-session-caching': 'no', 'tls-session-cache-size': '1',
              'tls-session-cache-timeout': '1'}
    for i in range(2):
        folder = root / str(i)
        with server(args.image, cpu_spec(cpus), args.port, folder, flags if not i else ['--shards', 16],
                    databases=db, config=config) as (c, proc):
            row = info(c, 'SERVER', 'STATS', 'NAPI')
            masks = [os.sched_getaffinity(int(p.name)) for p in Path(f'/proc/{proc.pid}/task').iterdir()]
            assert all({cpu} in masks for cpu in cpus) and all(mask <= set(cpus) for mask in masks)
            expected = dict(shards=16, fused_threads=8, client_threads=8, owner_threads=8,
                            pin_threads=1, net_io=backend, client_lb=1 if value is None else value,
                            reorder=value or 0, zc_min=loan)
            for k, v in expected.items():
                check(row.get(k) == str(v), (i, k, row.get(k), v))
            for key in ('client-lb', 'reorder', 'zc-min', 'strict-order', 'net-io'):
                want = strict if key == 'strict-order' else expected[key.replace('-', '_')]
                got = c.must('CONFIG', 'GET', key)
                check(got == [key.encode(), str(want).encode()], (i, key, got, want))
            assert int(row['zc_min']) == loan
            if loan >= 0:
                assert int(row['zc_effective']) == loan
                assert int(row['zc_trials']) == int(row['zc_peak']) == 0
            else:
                assert int(row['zc_trials']) and 0 < int(row['zc_tested']) <= int(row['zc_upper'])
                assert (int(row['zc_effective']) > 0) == (row['zc_status'] == 'supported')
            assert isinstance(c.cmd('CONFIG', 'SET', 'repl-diskless-sync', 'no'), RespError)
            assert c.must('CONFIG', 'GET', 'repl-diskless-sync') == [b'repl-diskless-sync', b'yes']
            for key, request in stored.items():
                if not i:
                    assert c.must('CONFIG', 'SET', key, request) == b'OK'
                assert c.must('CONFIG', 'GET', key) == [key.encode(), request.encode()]
            for key in retired:
                check(c.must('CONFIG', 'GET', key) == [], ('GET', key))
                reply = c.cmd('CONFIG', 'SET', key, 0)
                check(isinstance(reply, RespError) and reply.message.startswith(b'ERR Unknown option'),
                      ('SET', key, reply))
                check(key.replace('-', '_') not in row, ('INFO', key))
            check('B5 boot request=' not in (folder/'server.log').read_text(), 'startup')
            if not i:
                effects(c)
                assert c.must('CONFIG', 'REWRITE') == b'OK'
                keys = {l.split()[0] for l in config.read_text().splitlines() if l.strip()}
                check(not keys.intersection(retired), ('rewrite', keys.intersection(retired)))
        if errors:
            break
    print('checked', strict, db, backend, value, loan, flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--cores', help='CPUs of the server, eight; default: the first ones of this process')
    args = parser.parse_args()
    cpus = sorted(os.sched_getaffinity(0))[:8]
    if args.cores:
        ends = [[int(end) for end in part.split('-')] for part in args.cores.split(',')]
        cpus = sorted(cpu for end in ends for cpu in range(end[0], end[-1] + 1))
    assert len(cpus) == 8
    errors = []
    for cell in [(1, 16, 'epoll', None, 2048), (0, 1, 'uring', 0, 0),
                 (1, 1, 'uring', 1, 1), (0, 16, 'epoll', 1, -1)]:
        with tempfile.TemporaryDirectory(dir='build') as tmp:
            run(Path(tmp), *cell)
        if errors:
            break
    assert not errors, len(errors)
