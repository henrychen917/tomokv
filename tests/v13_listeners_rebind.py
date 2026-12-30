"""Use the netfix suite's isolated child and its own RLIMIT_NOFILE.

Prove the distinct old and staged ceilings, two combined CONFIG orders and
actual acceptance past each previous fd range. Keep the admin across swaps.
"""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, ExitStack
from pathlib import Path
import resource
import threading
import time

import _lib
import _netfix as n


def clients(admin, expected):
    end = time.monotonic() + 5
    while True:
        observed = _lib.info_int(admin, 'clients', 'connected_clients')
        if observed == expected:
            return
        if time.monotonic() >= end:
            raise AssertionError((expected, observed))
        time.sleep(.01)


def storm(admin, port):
    clients(admin, 1)
    before = _lib.info_int(admin, 'stats', 'rejected_connections')
    # Same 200 peers and 20 total slots as the limits.py storm.
    barrier = threading.Barrier(200, timeout=10)

    def contender(_):
        barrier.wait()
        c = n.connect(port)
        try:
            reply = c.cmd('PING')
            if reply == b'PONG':
                return c
            assert reply == _lib.RespError('ERR max number of clients reached'), reply
        except (ConnectionResetError, EOFError):
            # A rejected fd can close with unread input. Account for each
            # such connection by requiring the exact rejection delta below.
            pass
        c.close()
        return None

    with ThreadPoolExecutor(barrier.parties) as peers:
        admitted = [c for c in peers.map(contender, range(barrier.parties)) if c]
    try:
        assert len(admitted) == 19, len(admitted)
        clients(admin, 20)
        assert _lib.info_int(admin, 'stats', 'rejected_connections') - before == 181
    finally:
        for peer in admitted:
            peer.close()
    clients(admin, 1)


def run(a, engine):
    with n.server(a, engine, mode='1s', engine=engine, extra=['--databases', '1']) as child, \
            closing(n.connect(a.port)) as admin:
        def max_fd():
            return max(int(fd.name) for fd in Path(f'/proc/{child.pid}/fd').iterdir())

        def ceiling():
            return resource.prlimit(child.pid, resource.RLIMIT_NOFILE)[0]

        workers = len(_lib.info(admin, 'server')['thread_cpus'].split(','))
        clients(admin, 1)
        _, hard = resource.prlimit(child.pid, resource.RLIMIT_NOFILE)
        resource.prlimit(child.pid, resource.RLIMIT_NOFILE, (max_fd() + 1, hard))
        admin.must('CONFIG', 'SET', 'maxclients', 20)
        initial = ceiling()
        admin.must('CONFIG', 'SET', 'port', a.port + 1)
        staged = ceiling()
        print(engine, 'initial', initial, 'staged', staged, 'workers', workers, flush=True)
        storm(admin, a.port + 1)
        for i, port in enumerate((a.port + 2, a.port)):
            old = ceiling()
            limit = old + 1
            pair = ('maxclients', limit, 'port', port)
            admin.must('CONFIG', 'SET', *(pair if i == 0 else pair[2:] + pair[:2]))
            assert ceiling() > old and admin.must('PING') == b'PONG'
            with ExitStack() as stack:
                for _ in range(limit - 1):
                    c = stack.enter_context(closing(n.connect(port)))
                    assert c.must('PING') == b'PONG'
                clients(admin, limit)
                high = max_fd()
                assert high >= old, (high, old)
                print(engine, 'range', old, ceiling(), 'high', high, flush=True)
            clients(admin, 1)
        assert staged >= initial + workers, (initial, staged, workers)


if __name__ == '__main__':
    args = n.arguments()
    for backend in ('epoll', 'uring'):
        run(args, backend)
