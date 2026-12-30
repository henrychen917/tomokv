"""Owned correctness suites for one receive backend and ordering implementation."""
import argparse
from contextlib import ExitStack, closing
import json
import os
from pathlib import Path
import random
import socket
import subprocess
import sys
import time

from _gate_process import info, server
from _lib import Conn, encode


def check_stream(admin, port):
    page = os.sysconf('SC_PAGESIZE')
    rng = random.Random(13)
    key = b'b2:tracked'
    marker = [b'SET', key, b'first-value']
    multi = rng.randbytes(3 * page + 1)
    script = rng.randbytes(2 * page - 1)
    channel = b'__keyevent@0__:set'
    assert admin.must('CONFIG', 'GET', 'appendfsync') == [b'appendfsync', b'always']
    assert admin.must('CONFIG', 'SET', 'notify-keyspace-events', 'E$') == b'OK'
    assert admin.must('CONFIG', 'SET', 'slowlog-log-slower-than', 0) == b'OK'
    with ExitStack() as stack:
        def connect():
            return stack.enter_context(closing(Conn('127.0.0.1', port, timeout=8)))

        client, tracker, sub, monitor = (connect() for _ in range(4))
        tracker.must('HELLO', 3)
        assert tracker.must('CLIENT', 'TRACKING', 'ON') == b'OK'
        assert tracker.must('GET', key) is None
        assert sub.must('SUBSCRIBE', channel) == [b'subscribe', channel, 1]
        assert monitor.must('MONITOR') == b'OK'
        # The argument with an externally visible copy precedes all large
        # values. The subsequent frames cross several private allocations.
        commands = [marker, [b'GET', key], [b'MULTI'], [b'SET', b'b2:txn', multi],
                    [b'GET', b'b2:txn'], [b'EXEC'],
                    [b'EVAL', b"redis.call('SET',KEYS[1],ARGV[1]) return ARGV[1]",
                     1, b'b2:lua', script], [b'BLPOP', b'b2:wait', 0]]
        replies = [b'OK', marker[2], b'OK', b'QUEUED', b'QUEUED', [b'OK', multi],
                   script, [b'b2:wait', b'release']]
        for i in range(12):
            size = (1, page, 4 * page, page + 1)[i % 4]
            data = bytes([i]) + rng.randbytes(size - 1)
            commands.append([b'ECHO', data])
            replies.append(data)
        commands += [[b'MGET', key, b'b2:txn', b'b2:lua'], [b'ECHO', b'end']]
        replies += [[marker[2], multi, script], b'end']
        wire = b''.join(encode(*args) for args in commands)
        offset = 0
        while offset < len(wire):
            n = rng.randrange(1, page + 1)
            client.raw(wire[offset:offset+n])
            offset += n

        for i in range(7):
            assert client.read() == replies[i], ('before block', i)
        assert tracker.read() == [b'invalidate', [key]]
        for name in (key, b'b2:txn', b'b2:lua'):
            assert sub.read() == [b'message', channel, name], name
        line = monitor.read()
        assert line.endswith(b'] "SET" "b2:tracked" "first-value"'), line[:128]
        deadline = time.monotonic() + 5
        while int(info(admin, 'clients')['blocked_clients']) != 1:
            assert time.monotonic() < deadline, 'BLPOP never became pending'
            time.sleep(.005)
        assert admin.must('RPUSH', 'b2:wait', 'release') == 1
        for i in range(7, len(replies)):
            assert client.read() == replies[i], ('after block', i)
        assert sum(row[3] == marker for row in admin.must('SLOWLOG', 'GET', -1)) == 1
        client.raw(encode('ECHO', 'last') + b'*2\r\n$4\r\nECHO\r\n$12\r\npartial')
        client.sock.shutdown(socket.SHUT_WR)
        assert client.read() == b'last' and client.file.read(1) == b''
        # Exercise teardown with both a complete and an incomplete request.
        reset = connect()
        assert reset.must('PING') == b'PONG'  # installed on its owner before RST
        reset.raw(encode('ECHO', multi) + encode('ECHO', script)[:-1])
        reset.close(reset=True)
        assert admin.must('PING') == b'PONG'
        # connected_clients drops on marking a subscriber closing, before
        # all homes have acknowledged cleanup. Fence that independent work
        # before the harness issues SIGTERM. Still require zero live clients.
        assert sub.must('UNSUBSCRIBE', channel) == [b'unsubscribe', channel, 0]
        assert admin.must('PUBSUB', 'NUMSUB', channel) == [channel, 0]
        assert sub.must('QUIT') == b'OK' and sub.file.read(1) == b''
        print('PASS stream bytes', len(wire), 'ordered replies', len(replies),
              'notification, tracking, MONITOR, slowlog, block, FIN and reset', flush=True)
    return [marker[2], multi, script]


def check_balances(part, engine, *, stream=False):
    # The harness already verified the schema, PID, quiescence and exit.
    raw = (part / 'server.log').read_text().splitlines()[-1]
    threads = json.loads(raw.removeprefix('shutdown_report '))['threads']
    assert len(threads) == 8
    switches = copies = shorts = bridges = pages = 0
    for row in threads:
        block = row['recv_blocks']
        assert block['allocated_bytes'] == block['pinned_bytes'] == 0, block
        switches += block['switches']
        copies += block['copied_bytes']
        if engine == 'epoll':
            assert 'recv_ring' not in row
            continue
        ring = row['recv_ring']
        assert ring['pages_added'] == ring['pages_released'] > 0, ring
        assert ring['size'] == ring['pending'] == ring['failures'] == 0, ring
        assert ring['circulating_bytes'] == 0, ring
        assert 'stalled' not in ring and 'pinned_bytes' not in ring, ring
        shorts += ring['shorts']
        bridges += ring['bridges']
        pages += ring['pages_released']
    if stream:
        assert switches > 0, 'stream never switched a pinned block'
    print('PASS', part.name, 'switches', switches, 'copied bytes', copies,
          'shorts', shorts, 'bridges', bridges, 'released pages', pages)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case', choices=('stream', 'torture', 'netcap'))
    parser.add_argument('--binary', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--engine', required=True, choices=('uring', 'epoll'))
    parser.add_argument('--databases', required=True, type=int, choices=(1, 16))
    parser.add_argument('--strict', required=True, type=int, choices=(0, 1))
    args = parser.parse_args()
    directory = args.output.resolve()
    directory.mkdir(parents=True, exist_ok=False)
    flags = ['--thread-mode', '1s', '--net-io', args.engine, '--shards', 16,
             '--client-lb', 0, '--key-lb', 0, '--strict-order', args.strict]
    if args.case == 'netcap':
        flags += ['--accept-balance', 0]
    if args.case == 'stream':
        data = directory / 'journal'
        data.mkdir()
        flags += ['--appendonly', 'yes', '--appendfsync', 'always', '--dir', data,
                  '--atomic', 1, '--reorder', 1]

    def run(part):
        return server(args.binary, args.cores, args.port, directory / part, flags,
                      databases=args.databases)

    with run('write') as (admin, process):
        rows = info(admin)
        assert int(rows['process_id']) == process.pid
        assert rows['net_io'] == args.engine
        assert len([k for k in rows if k.startswith('recv_blocks_thread_')]) == 8
        if args.engine == 'uring':
            assert len([k for k in rows if k.startswith('recv_ring_thread_')]) == 8
        if args.case != 'stream':
            subprocess.run([sys.executable, '-B', 'tests/' + args.case + '.py',
                            '127.0.0.1', str(args.port)], check=True, timeout=180)
        else:
            values = check_stream(admin, args.port)
            assert int(info(admin, 'persistence')['aof_records_written']) > 0
    check_balances(directory / 'write', args.engine, stream=args.case == 'stream')
    if args.case != 'stream':
        return
    with run('replay') as (admin, _):
        assert admin.must('MGET', 'b2:tracked', 'b2:txn', 'b2:lua') == values
        assert admin.must('LLEN', 'b2:wait') == 0
    check_balances(directory / 'replay', args.engine)
    print('PASS AOF always replay, including EXEC and Lua')


if __name__ == '__main__':
    main()
