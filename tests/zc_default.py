#!/usr/bin/env python3
"""Default-threshold correctness: no explicit zc-min and no performance verdicts.

Owned listeners use the existing IO regression helper. Run each mode/engine,
then --read-local 1 and --tls. Held-borrow checks must witness a live registry
entry, rearming on fresh state at most three times; a missing window fails.
"""
import socket
import threading
import time

from _iofix import Listener, arguments, emit, info
from _lib import Conn, RespError, encode
import tls


def wait_for(probe, predicate, label, seconds=5):
    end = time.monotonic() + seconds
    while True:
        value = probe()
        if predicate(value):
            return value
        assert time.monotonic() < end, (label, value)
        time.sleep(.005)


def count(c):
    value = c.cmd('DEBUG', 'BORROWCOUNT')
    assert isinstance(value, int), value
    return value


def connect(args):
    if not args.tls:
        return Conn('127.0.0.1', args.port)
    c = tls.Conn('127.0.0.1', args.port + 1, tls.context(str(args.output / 'certs')))
    c.cmd = c.command
    c.read = c.reader.read
    c.raw = c.sock.sendall
    return c


def held(args, admin, key, value):
    # Fresh connections and values on every bounded re-arm. Far more reply bytes
    # than a socket send queue can accept, with no client reader yet.
    for attempt in range(3):
        assert admin.cmd('SET', key, value) == b'OK'
        c = Conn('127.0.0.1', args.port, rcvbuf=4096)
        try:
            c.raw(encode('GET', key) * 16384)
            # Exclude a transient batch that still fits in the kernel send queue.
            time.sleep(.05)
            try:
                live = wait_for(lambda: count(admin), lambda n: n >= 128, 'held borrow', .75)
                emit(held_bytes=len(value), attempt=attempt, live_borrows=live)
                return c
            except AssertionError:
                c.close(reset=True)
                wait_for(lambda: count(admin), lambda n: n == 0, 'failed arm drained')
        except BaseException:
            c.close(reset=True)
            raise
    raise AssertionError('borrow window never opened on three fresh attempts')


def run(args):
    extra = ['--databases', '1', '--read-local', str(args.read_local),
             '--net-incoming-cpu', '0', '--client-output-buffer-limit', 'normal 0 0 0']
    if args.tls:
        certs = args.output / 'certs'
        tls.generate(str(certs))
        extra += ['--tls-port', str(args.port + 1), '--tls-cert-file', str((certs / 'server.crt').resolve()),
                  '--tls-key-file', str((certs / 'server.key').resolve()),
                  '--tls-ca-cert-file', str((certs / 'ca.crt').resolve()), '--tls-auth-clients', 'no']
    with Listener(args, 'default', extra=extra) as server:
        admin = server.connect()
        assert admin.cmd('CONFIG', 'GET', 'zc-min') == [b'zc-min', b'2048']
        assert admin.cmd('CONFIG', 'GET', 'zc-min-read-local') == [b'zc-min-read-local', b'0']
        assert int(info(admin, 'server')[b'read_local']) == args.read_local
        c = connect(args)
        try:
            # Path identity at the unchanged small-value and new GET boundaries.
            for size in (256, 1024, 2047, 2048, 2049, 4096, 8191, 8192):
                value = bytes(range(256)) * (size // 256) + b'x' * (size % 256)
                assert c.cmd('SET', 'zc:boundary', value) == b'OK'
                assert c.cmd('GET', 'zc:boundary') == value
                before = info(admin, 'stats')
                for _ in range(8):
                    assert c.cmd('GET', 'zc:boundary') == value
                after = info(admin, 'stats')
                sends = int(after[b'zc_sends']) - int(before[b'zc_sends'])
                hits = int(after[b'read_local_hits']) - int(before[b'read_local_hits'])
                assert bool(sends) == (size >= 2048 and not args.tls and not args.read_local), (size, sends, hits)
                if args.read_local and not args.tls:
                    assert hits == 8, (size, hits)
                if args.tls and size >= 2048:
                    assert int(after[b'tls_zc_suppressed']) > int(before[b'tls_zc_suppressed'])
                emit(boundary=size, sends=sends, local_hits=hits)
            # Prove keys occupy different shards; require every MGET reply byte.
            keys = {}
            for i in range(1000):
                key = f'zc:gather:{i}'
                keys.setdefault(admin.cmd('DEBUG', 'SHARD', key), key)
                if len(keys) == 2:
                    break
            assert len(keys) == 2
            pair = list(keys.values())
            for size in (1023, 1024, 1025, 2048, 8192):
                value = b'm' * size
                for key in pair:
                    assert c.cmd('SET', key, value) == b'OK'
                assert c.cmd('MGET', *pair) == [value, value]
                before = info(admin, 'stats')
                c.raw(encode('MGET', *pair) * 32)
                assert all(c.read() == [value, value] for _ in range(32))
                after = info(admin, 'stats')
                sends = int(after[b'zc_sends']) - int(before[b'zc_sends'])
                assert bool(sends) == (size >= 1024 and not args.tls and not args.read_local), (size, sends)
                emit(gather_bytes=size, sends=sends)
            # Concurrent SET, same-size overwrite, DEL and immediate EXPIRE.
            # Every reply must be one whole installed version or an absent key.
            for size in (2048, 4096, 8192):
                values = (b'a' * size, b'b' * size, b'c' * size)
                key = f'zc:race:{size}'
                assert c.cmd('SET', key, values[0]) == b'OK'
                stop = threading.Event()
                started = threading.Event()
                errors = []
                writes = [0]
                def mutate():
                    w = server.connect()
                    try:
                        while not stop.is_set():
                            for v in values:
                                assert w.cmd('SET', key, v) == b'OK'
                                writes[0] += 1
                            assert w.cmd('DEL', key) in (0, 1)
                            assert w.cmd('SET', key, values[0]) == b'OK'
                            assert w.cmd('EXPIRE', key, 0) in (0, 1)
                            started.set()
                    except BaseException as exc:
                        errors.append(repr(exc))
                    finally:
                        w.close()
                worker = threading.Thread(target=mutate)
                worker.start()
                try:
                    assert started.wait(5), 'writer never started'
                    for depth in (1, 32):
                        for _ in range(64):
                            c.raw(encode('GET', key) * depth)
                            for _ in range(depth):
                                assert c.read() in (None, *values), 'torn borrowed value'
                finally:
                    stop.set()
                    worker.join(10)
                assert not worker.is_alive() and not errors and writes[0] > 0, (errors, writes)
                emit(concurrent_bytes=size, writes=writes[0])
        finally:
            c.close()
        wait_for(lambda: count(admin), lambda n: n == 0, 'ordinary replies drained')
        if not args.read_local and not args.tls:
            for size in (2048, 4096, 8192):
                assert admin.cmd('FLUSHALL') == b'OK'
                baseline = int(info(admin, 'memory')[b'used_memory_dataset'])
                key = f'zc:held:{size}'
                slow = held(args, admin, key, b'h' * size)
                try:
                    # The registry must remain live while owner mutations retire its value.
                    assert admin.cmd('SET', key, b'r' * size) == b'OK'
                    assert admin.cmd('EXPIRE', key, 0) == 1
                    assert count(admin) > 0, 'mutation window lost its borrow'
                    wait_for(lambda: int(info(admin, 'memory')[b'used_memory_dataset']),
                             lambda n: n == baseline, 'retired borrow excluded from logical dataset')
                finally:
                    slow.close(reset=True)
                wait_for(lambda: count(admin), lambda n: n == 0, 'client close releases borrows')
                # Trigger an output limit only after proving outstanding borrows.
                slow = held(args, admin, key, b'h' * size)
                before = int(info(admin, 'stats')[b'client_output_buffer_limit_disconnections'])
                assert admin.cmd('CONFIG', 'SET', 'client-output-buffer-limit', 'normal 32768 0 0') == b'OK'
                try:
                    wait_for(lambda: int(info(admin, 'stats')[b'client_output_buffer_limit_disconnections']),
                             lambda n: n > before, 'borrowed output trips hard limit')
                    wait_for(lambda: count(admin), lambda n: n == 0, 'limit releases borrows')
                finally:
                    slow.close(reset=True)
                    assert admin.cmd('CONFIG', 'SET', 'client-output-buffer-limit', 'normal 0 0 0') == b'OK'
            # Pressure while the retired borrowed value is still pinned. Exact
            # live+evicted accounting uses fresh state, unique keys and no TTLs.
            assert admin.cmd('FLUSHALL') == b'OK'
            slow = held(args, admin, 'zc:pressure', b'p' * 4096)
            try:
                assert admin.cmd('DEL', 'zc:pressure') == 1
                assert count(admin) > 0
                assert admin.cmd('CONFIG', 'SET', 'maxmemory-policy', 'allkeys-lru') == b'OK'
                assert admin.cmd('CONFIG', 'SET', 'maxmemory', 1048576) == b'OK'
                before = int(info(admin, 'stats')[b'evicted_keys'])
                accepted = 0
                for i in range(2048):
                    r = admin.cmd('SET', f'zc:pressure:{i}', b'e' * 4096)
                    assert r == b'OK' or isinstance(r, RespError) and r.message.startswith(b'OOM'), r
                    accepted += r == b'OK'
                live = admin.cmd('DBSIZE', 'NOW')
                evicted = int(info(admin, 'stats')[b'evicted_keys']) - before
                assert evicted > 0 and live + evicted == accepted, (live, evicted, accepted)
                assert count(admin) > 0, 'pressure did not overlap borrowed lifetime'
                emit(eviction_live=live, evicted=evicted, accepted=accepted)
            finally:
                slow.close(reset=True)
                assert admin.cmd('CONFIG', 'SET', 'maxmemory', 0) == b'OK'
            wait_for(lambda: count(admin), lambda n: n == 0, 'pressure teardown')
        assert admin.cmd('CONFIG', 'GET', 'zc-min') == [b'zc-min', b'2048']
        emit(result='PASS default zc', mode=args.mode, engine=args.net_io,
             read_local=args.read_local, tls=args.tls)


if __name__ == '__main__':
    parser = arguments(__doc__)
    parser.add_argument('--read-local', type=int, choices=(0, 1), default=0)
    parser.add_argument('--tls', action='store_true')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    run(args)
