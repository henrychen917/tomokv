#!/usr/bin/env python3
"""Close card, live: what the server still owes a connection that closes. Starts its own servers.

Each case arms a state that lasts much longer than the rule it tests, so none depends on timing luck:
a peer that reads nothing until long after the old one-second cutoff, commands that run past
`timeout`, a peer that never sends or closes again. Every case runs under both IO engines.

  python3 tests/v13_close_live.py --binary build/tomokv --port 20200 --cores 24-31 --output DIR
"""
from pathlib import Path
import re
import socket
import ssl
import subprocess
import time

from _lib import cross_owner_pair, encode, info_int
from persistfix2 import wait
from v13_live import main, stops_server, turns

BIG = 32 << 20  # more than one send buffer and one receive window can hold together
VALUE = bytes(range(65, 91)) * (BIG // 26)
BIG_REPLY = b'$%d\r\n%s\r\n' % (len(VALUE), VALUE)
CUTOFF = 2.5  # the old half-close cutoff was one second without output progress


class Peer:
    """A raw connection with a small, fixed receive window (a few loopback segments)."""

    def __init__(self, address):
        self.sock = socket.socket(socket.AF_UNIX if isinstance(address, str) else socket.AF_INET)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 262144)
        self.sock.settimeout(15)
        self.sock.connect(address if isinstance(address, str) else ('127.0.0.1', address))

    def send(self, data):
        self.sock.sendall(data)

    def finish(self):
        self.sock.shutdown(socket.SHUT_WR)

    def drain(self, seconds=15):
        """Everything up to the end of the stream, and how the stream ended."""
        out = bytearray()
        self.sock.settimeout(seconds)
        while True:
            try:
                data = self.sock.recv(1 << 20)
            except ConnectionResetError:
                return bytes(out), 'reset'
            except socket.timeout:
                return bytes(out), 'still open'
            if not data:
                return bytes(out), 'end'
            out += data

    def close(self):
        self.sock.close()


class TlsPeer(Peer):
    """The same peer behind TLS. The engine works on memory, so close_notify and FIN stay separate."""

    def __init__(self, port, ca):
        super().__init__(port + 1)
        context = ssl.create_default_context(cafile=str(ca))
        context.check_hostname = False
        context.set_ciphers('DEFAULT:ECDHE-RSA-AES128-SHA256')
        self.inbound, self.outbound = ssl.MemoryBIO(), ssl.MemoryBIO()
        self.engine = context.wrap_bio(self.inbound, self.outbound, server_hostname='localhost')
        while True:
            try:
                self.engine.do_handshake()
                break
            except ssl.SSLWantReadError:
                self.sock.sendall(self.outbound.read())
                self.inbound.write(self.sock.recv(65536))
        self.sock.sendall(self.outbound.read())

    def send(self, data):
        self.engine.write(data)
        self.sock.sendall(self.outbound.read())

    def finish(self):
        try:
            self.engine.unwrap()  # close_notify only: the server's own one is still to come
        except ssl.SSLWantReadError:
            pass
        self.sock.sendall(self.outbound.read())
        super().finish()

    def drain(self, seconds=15):
        cipher, end = super().drain(seconds)
        self.inbound.write(cipher)
        out = bytearray()
        while True:
            try:
                data = self.engine.read(1 << 20)
            except (ssl.SSLWantReadError, ssl.SSLZeroReturnError):
                break
            if not data:
                break
            out += data
        return bytes(out), end


def same(got, want, what):
    (data, end) = got
    assert data == want, f'{what}: {len(data)} of {len(want)} bytes, then {end}'
    assert end == 'end', f'{what}: every byte arrived, but the connection is {end}'


def clients(admin):
    return info_int(admin, 'clients', 'connected_clients')


def plain(srv):
    return Peer(srv.args.port)


def tls(srv):
    return TlsPeer(srv.args.port, srv.args.output / 'certs' / 'ca.crt')


def slow_reader(srv, open_peer, request, expected, half_close, hold):
    peer = open_peer(srv)
    try:
        peer.send(request)
        if half_close:
            peer.finish()
        time.sleep(hold)
        same(peer.drain(), expected, 'slow reader')
    finally:
        peer.close()


# ---- N01: an orderly close sends every byte first ------------------------------------------------
def quit_after_big(srv):
    slow_reader(srv, plain,encode('GET', 'big') + encode('PING') + encode('QUIT'),
                BIG_REPLY + b'+PONG\r\n+OK\r\n', False, .5)


def error_after_big(srv):
    slow_reader(srv, plain,encode('GET', 'big') + b'*1\r\n$x\r\n',
                BIG_REPLY + b'-ERR Protocol error: invalid bulk length\r\n', False, .5)


def self_kill_after_big(srv):
    peer = plain(srv)
    try:
        peer.send(encode('CLIENT', 'ID'))
        identity = peer.sock.recv(64)[1:-2]
        peer.send(encode('GET', 'big') + encode('CLIENT', 'KILL', 'ID', identity, 'SKIPME', 'no'))
        time.sleep(.5)
        same(peer.drain(), BIG_REPLY + b':1\r\n', 'slow reader')
    finally:
        peer.close()


# ---- N02: a quiet peer does not keep a closed connection -----------------------------------------
def quit_quiet_peer(srv, address=None):
    before = clients(srv.admin)
    peer = Peer(address or srv.args.port)
    try:
        # More commands than one window holds: QUIT is parsed after the next receive was armed.
        peer.send(encode('PING') * 400 + encode('QUIT'))
        same(peer.drain(5), b'+PONG\r\n' * 400 + b'+OK\r\n', 'quiet peer')
        wait(lambda: clients(srv.admin) == before, 'closed connection released', 5)
    finally:
        peer.close()


def quit_quiet_unix(srv):
    """A Unix socket keeps single receives, so there is no multishot request to cancel."""
    quit_quiet_peer(srv, str(srv.directory / 'data' / 'sock'))


# ---- K.N5: a half-closed peer may read as slowly as any other ------------------------------------
def half_close(srv):
    slow_reader(srv, plain,encode('GET', 'big') + encode('PING'), BIG_REPLY + b'+PONG\r\n',
                True, CUTOFF)


def half_close_blocked(srv):
    # Nobody waits for BLPOP any more, but the reply before it is complete.
    slow_reader(srv, plain,encode('GET', 'big') + encode('BLPOP', 'none', 0), BIG_REPLY, True, .5)


def half_close_limit(srv):
    """Bounded by the configured limit, not by a clock."""
    before = clients(srv.admin)
    peer = plain(srv)
    try:
        peer.send(encode('GET', 'big'))
        peer.finish()
        time.sleep(CUTOFF)
        assert clients(srv.admin) == before + 1, 'closed before any limit applied'
        srv.admin.must('CONFIG', 'SET', 'client-output-buffer-limit', 'normal 1048576 0 0')
        wait(lambda: clients(srv.admin) == before, 'output limit closes the peer', 5)
    finally:
        srv.admin.must('CONFIG', 'SET', 'client-output-buffer-limit', 'normal 0 0 0')
        peer.close()


def half_close_dead(srv):
    before = clients(srv.admin)
    peer = plain(srv)
    peer.send(encode('GET', 'big'))
    peer.finish()
    time.sleep(.3)
    peer.close()  # unread data: the kernel resets the connection
    wait(lambda: clients(srv.admin) == before, 'reset peer released', 5)


# ---- TLS: the same two promises ------------------------------------------------------------------
def tls_quit(srv):
    slow_reader(srv, tls,encode('GET', 'big') + encode('QUIT'), BIG_REPLY + b'+OK\r\n', False, .5)


def tls_half_close(srv):
    slow_reader(srv, tls,encode('GET', 'big') + encode('PING'), BIG_REPLY + b'+PONG\r\n',
                True, CUTOFF)


# ---- K02/L03: `timeout` counts the client's silence, never the server's --------------------------
SPIN = "for i = 1, tonumber(ARGV[1]) do end redis.call('SET', KEYS[1], ARGV[2]) return ARGV[2]"


def timeout_command(srv):
    """Two owners: at least one of the scripts does not run on the connection's own thread, whose
    timeout pass therefore sees it wait."""
    work = turns(srv, SPIN, 3.5)
    peer = srv.conn()
    try:
        for key in cross_owner_pair(srv.conn(), 'spin')[:2]:
            peer.send('EVAL', SPIN, 1, key, work, 'done')
            assert peer.read() == b'done', 'a running command lost its connection'
        assert peer.must('PING') == b'PONG', 'the command was counted as silence'
    finally:
        peer.close()


def timeout_pause(srv):
    peer = srv.conn()
    try:
        srv.conn().must('CLIENT', 'PAUSE', 4000, 'ALL')
        time.sleep(.1)
        peer.send('PING')
        assert peer.read() == b'PONG', 'CLIENT PAUSE lost the connection'
        assert peer.must('PING') == b'PONG', 'the pause was counted as silence'
    finally:
        peer.close()


def timeout_monitor(srv):
    monitor = srv.conn()
    try:
        assert monitor.must('MONITOR') == b'OK'
        time.sleep(4)
        srv.conn().must('SET', 'watched', 'x')
        assert b'"watched"' in monitor.read(), 'a silent monitor lost its connection'
    finally:
        monitor.close()


def timeout_idle(srv):
    """Controls: true silence still ends a connection, and so does a peer that never reads."""
    idle, stalled = plain(srv), plain(srv)
    try:
        idle.send(encode('PING'))
        same(idle.drain(6), b'+PONG\r\n', 'idle client')
        stalled.send(encode('GET', 'big') + encode('QUIT'))
        time.sleep(5)
        assert srv.conn().must('CLIENT', 'LIST').count(b'\n') == 1, 'a stalled close never ends'
    finally:
        idle.close()
        stalled.close()


# ---- K03: CLIENT KILL of a client whose command is running ---------------------------------------
def kill_running(srv):
    """A control: KILL answers and the accepted write is there. The base passes too, because the
    thread that runs the script also has to answer. v13_close_unit.cc shows the order."""
    work = turns(srv, SPIN, 1.5)
    victims = [srv.conn() for _ in range(2)]
    try:
        for i, victim in enumerate(victims):
            identity = victim.must('CLIENT', 'ID')
            srv.admin.must('DEL', 'killed')
            victim.send('EVAL', SPIN, 1, 'killed', work, 'effect')
            time.sleep(.3)
            assert srv.admin.must('CLIENT', 'KILL', 'ID', identity) == 1
            assert srv.admin.must('GET', 'killed') == b'effect', 'an accepted write was dropped'
    finally:
        for victim in victims:
            victim.close()


# ---- S08: the stop says what it could not send ---------------------------------------------------
@stops_server
def shutdown_report(srv):
    peer = plain(srv)
    try:
        peer.send(encode('GET', 'big'))
        time.sleep(.5)
        srv.admin.send('SHUTDOWN', 'NOSAVE')
        assert srv.process.wait(timeout=20) == 0
        got = len(peer.drain()[0])
    finally:
        peer.close()
    log = (srv.directory / 'server.log').read_text(errors='replace')
    rows = re.findall(r'^shutdown: io=\d+ closed (\d+) connections with (\d+) reply bytes unsent',
                      log, re.M)
    assert len(rows) == 1 and int(rows[0][0]) == 1, f'no report of the cut reply: {rows}'
    assert got + int(rows[0][1]) == len(BIG_REPLY), (got, rows, len(BIG_REPLY))


MAIN = [quit_after_big, error_after_big, self_kill_after_big, quit_quiet_peer, quit_quiet_unix,
        half_close, half_close_blocked, half_close_limit, half_close_dead, tls_quit, tls_half_close,
        kill_running, shutdown_report]
TIMEOUT = [timeout_command, timeout_pause, timeout_monitor, timeout_idle]


def store_big(srv):
    assert srv.admin.must('SET', 'big', VALUE) == b'OK'


def groups(args):
    certs = (args.output / 'certs').resolve()
    subprocess.run(['python3', str(Path(__file__).with_name('tls.py')), '--generate', str(certs)],
                   check=True, stdout=subprocess.DEVNULL)
    options = ['--tls-port', str(args.port + 1), '--tls-cert-file', str(certs / 'server.crt'),
               '--tls-key-file', str(certs / 'server.key'), '--tls-ca-cert-file',
               str(certs / 'ca.crt'), '--tls-auth-clients', 'no']
    return [('main', MAIN, options, store_big),
            ('timeout', TIMEOUT, ['--timeout', '1'], store_big)]


if __name__ == '__main__':
    raise SystemExit(main('v13_close_live', __doc__, groups))
