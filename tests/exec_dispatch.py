"""IO-side EXEC ordering witness and its live no-predecessor control."""
from contextlib import closing
import select
import time
import _lib


def calls(command):
    raw = command('INFO', 'commandstats')
    for line in raw.decode().splitlines():
        if line.startswith('cmdstat_exec:'):
            return int(line.split('calls=', 1)[1].split(',', 1)[0])
    return 0


def held(command, sock, before):
    return calls(command) == before and not select.select([sock], [], [], 0)[0]


def require_held(command, sock, before):
    deadline = time.monotonic() + .03
    while True:
        assert held(command, sock, before), 'EXEC dispatched or replied while predecessor held'
        if time.monotonic() >= deadline:
            return
        time.sleep(.005)


def control(host, port):
    """The same predicate MUST reject an EXEC with no held predecessor, promptly."""
    with closing(_lib.Conn(host, port)) as admin, closing(_lib.Conn(host, port)) as client:
        assert client.must('MULTI') == b'OK'
        assert client.must('PING') == b'QUEUED'
        before = calls(admin.cmd)
        client.send('EXEC')
        deadline = time.monotonic() + 2
        while calls(admin.cmd) == before:
            assert time.monotonic() < deadline, 'unheld EXEC did not dispatch promptly'
            time.sleep(.005)
        assert not held(admin.cmd, client.sock, before), 'held witness accepted unheld EXEC'
        assert client.read() == [b'PONG']
