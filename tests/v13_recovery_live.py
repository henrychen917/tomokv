#!/usr/bin/env python3
"""E.A07/L.S04. Directed CONFIG, write failure, restart and retry on the same connection."""
import argparse
from pathlib import Path
import resource
import signal

from _lib import RespError, cross_owner_pair, info
from persistfix2 import boot, wait


def case(args, strict):
    label = f'{args.engine}-strict{strict}'
    options = ['--strict-order', str(strict), '--appendonly', 'yes', '--appendfsync', 'no']
    with boot(args, label, options, fsize=resource.RLIM_INFINITY) as (proc, c, data):
        def status():
            return info(c, 'persistence')

        assert c.must('SET', 'counter', '8') == b'OK'
        wait(lambda: int(status()['aof_records_written']), 'written prefix')
        old = resource.prlimit(proc.pid, resource.RLIMIT_FSIZE)
        resource.prlimit(proc.pid, resource.RLIMIT_FSIZE, (1, old[1]))
        try:
            reply = c.cmd('INCR', 'counter')
            if strict:
                assert isinstance(reply, RespError) and b'UNCERTAIN' in reply.message, reply
            else:
                assert reply == 9, reply
            wait(lambda: status()['aof_last_write_status'] == 'err', 'real failed write')
            assert c.must('GET', 'counter') == b'9'
            for command in [('PING',), ('INCR', 'counter')]:
                reply = c.cmd(*command)
                assert isinstance(reply, RespError) and b'MISCONF' in reply.message, reply
            for name, value in [('appendonly', 'no'), ('appendfsync', 'always')]:
                reply = c.cmd('CONFIG', 'SET', name, value)
                assert isinstance(reply, RespError), reply
            assert status()['aof_enabled'] == '1'
            failures = int(status()['aof_rewrite_failures'])
            reply = c.cmd('BGREWRITEAOF')
            assert reply == b'Background append only file rewriting started', reply
            wait(lambda: int(status()['aof_rewrite_failures']) > failures, 'failed replacement')
            assert status()['aof_last_write_status'] == 'err'
            assert c.must('CONFIG', 'SET', 'appendfsync', 'everysec') == b'OK'
            assert c.must('WAITAOF', 1, 0, 0) == [0, 0]
        finally:
            resource.prlimit(proc.pid, resource.RLIMIT_FSIZE, old)
        assert c.must('BGREWRITEAOF') == b'Background append only file rewriting started'
        wait(lambda: status()['aof_last_write_status'] == 'ok', 'durable replacement')
        assert c.must('PING') == b'PONG' and c.must('WAITAOF', 1, 0, 0) == [1, 0]
        assert c.must('CONFIG', 'SET', 'appendfsync', 'always') == b'OK'
        assert c.must('INCR', 'counter') == 10
        # No final sync or rewrite. Boot must find the replacement and its new increment.
        proc.kill()
        proc.wait()
    with boot(args, label + '-read', options, existing_data=data) as (_, c, _):
        assert c.must('GET', 'counter') == b'10'
        assert int(info(c, 'persistence')['aof_replayed_records']) == 1
        assert c.must('CONFIG', 'SET', 'appendonly', 'no') == b'OK'
        assert c.must('CONFIG', 'SET', 'appendonly', 'yes') == b'OK'
        wait(lambda: int(info(c, 'persistence')['aof_base_size']) and
             info(c, 'persistence')['aof_rewrite_in_progress'] == '0' and
             info(c, 'persistence')['aof_rewrite_scheduled'] == '0', 'live enable')
        assert c.must('INCR', 'counter') == 11
    print('PASS', label, flush=True)


def group(args, strict):
    """A failed cross-owner write must survive as a whole, without any post-repair write."""
    label = f'group-{args.engine}-strict{strict}'
    options = ['--strict-order', str(strict), '--appendonly', 'yes', '--appendfsync', 'everysec',
               '--databases', '16', '--read-local', '1', '--atomic', '1']
    with boot(args, label, options, fsize=resource.RLIM_INFINITY) as (proc, c, data):
        left, right, a, b = cross_owner_pair(c, 'recovery:group:')
        assert a != b
        assert c.must('MSET', left, 'old', right, 'old') == b'OK'
        assert c.must('WAITAOF', 1, 0, 10000) == [1, 0]
        path, = (data / 'appendonlydir').glob('*.incr.*')
        old = resource.prlimit(proc.pid, resource.RLIMIT_FSIZE)
        size = path.stat().st_size
        # Admit a partial frame. No old group marker can certify this mutation.
        resource.prlimit(proc.pid, resource.RLIMIT_FSIZE, (size + 1, old[1]))
        try:
            value = b'x' * 70000
            reply = c.cmd('MSET', left, value, right, 'new')
            if strict:
                assert isinstance(reply, RespError) and b'UNCERTAIN' in reply.message, reply
            else:
                assert reply == b'OK', reply
            wait(lambda: info(c, 'persistence')['aof_last_write_status'] == 'err', 'failed group')
            assert c.must('MGET', left, right) == [value, b'new']
            assert c.must('WAITAOF', 1, 0, 0) == [0, 0]
        finally:
            resource.prlimit(proc.pid, resource.RLIMIT_FSIZE, old)
        wait(lambda: info(c, 'persistence')['aof_last_write_status'] == 'ok', 'group repair', 5)
        assert c.must('WAITAOF', 1, 0, 0) == [1, 0]
        proc.kill()
        proc.wait()
    with boot(args, label + '-read', options, existing_data=data) as (_, c, _):
        assert c.must('MGET', left, right) == [value, b'new']
        row = info(c, 'persistence')
        assert row['aof_replayed_records'] == row['aof_groups_skipped_on_replay'] == '0'
    print('PASS', label, flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--cores', required=True)
    args = parser.parse_args()
    args.oracle, args.mode = False, '1s'
    signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
    for args.engine in ('epoll', 'uring'):
        for order in (0, 1):
            case(args, order)
            group(args, order)
