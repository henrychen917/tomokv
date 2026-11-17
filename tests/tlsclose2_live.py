#!/usr/bin/env python3
"""Tester-only finite TLS close probes against an already running server.

Requires DEBUG enabled, TLS client authentication disabled and an RSA certificate.
Never invoked by make unit. TLS 1.2 CBC excludes kernel TLS.
"""
import argparse
import socket
import ssl
import time
from _lib import Conn, encode


def stats(admin):
    return dict(line.split(b':', 1) for line in admin.must('INFO', 'stats').splitlines()
                if b':' in line and not line.startswith(b'#'))


def wait_for(predicate):
    deadline = time.monotonic() + 10
    while not predicate():
        assert time.monotonic() < deadline, 'TLS close probe timed out'
        time.sleep(.01)


class Peer:
    def __init__(self, context, port):
        self.raw = socket.create_connection(('127.0.0.1', port), timeout=5)
        self.raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
        self.incoming, self.outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
        self.engine = context.wrap_bio(self.incoming, self.outgoing, server_hostname='localhost')
        while True:
            try:
                self.engine.do_handshake()
                self.flush()
                break
            except ssl.SSLWantReadError:
                self.flush()
                self.receive()
        self.engine.write(encode('CLIENT', 'ID'))
        self.flush()
        reply = b''
        while not reply.endswith(b'\r\n'):
            try:
                reply += self.engine.read(1024)
            except ssl.SSLWantReadError:
                self.receive()
        assert reply.startswith(b':'), reply
        self.identity = int(reply[1:-2])

    def flush(self):
        data = self.outgoing.read()
        if data:
            self.raw.sendall(data)

    def receive(self):
        data = self.raw.recv(65536)
        assert data, 'unexpected TCP EOF'
        self.incoming.write(data)

    def end(self, payload):
        while payload:
            payload = payload[self.engine.write(payload):]
        try:
            self.engine.unwrap()
        except ssl.SSLWantReadError:
            pass
        # Application records and close_notify share one TCP send; no reply reads follow.
        self.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', type=int, default=6379)
    parser.add_argument('--tls-port', type=int, default=6380)
    parser.add_argument('--net-io', choices=('uring', 'epoll'), required=True)
    args = parser.parse_args()
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_2
    context.set_ciphers('ECDHE-RSA-AES128-SHA256')
    admin = Conn('127.0.0.1', args.port)
    before = stats(admin)
    with context.wrap_socket(socket.create_connection(('127.0.0.1', args.tls_port), timeout=5),
                             server_hostname='localhost', suppress_ragged_eofs=False) as peer:
        peer.sendall(encode('PING'))
        reply = b''
        while not reply.endswith(b'\r\n'):
            reply += peer.recv(1024)
        assert reply == b'+PONG\r\n', reply
        peer.unwrap().close()  # strict two-way shutdown: missing close_notify raises SSLEOFError
    after = stats(admin)
    assert int(after[b'tls_input_drains']) > int(before[b'tls_input_drains'])
    if args.net_io == 'uring':
        assert int(after[b'tls_shutdown_drains']) > int(before[b'tls_shutdown_drains'])
    print('PASS graceful close_notify before FIN')

    old_limits = admin.must('CONFIG', 'GET', 'client-output-buffer-limit')[1]
    key = 'tlsclose2:large-reply'
    admin.must('SET', key, b'x' * 65536)
    try:
        for case in ('limit', 'kill'):
            admin.must('CONFIG', 'SET', 'client-output-buffer-limit',
                       'normal 1048576 0 0' if case == 'limit' else 'normal 0 0 0')
            before = stats(admin)
            peer = Peer(context, args.tls_port)
            paused = False
            try:
                if case == 'kill':
                    # WRITE holds the SET at admission in both modes, while read-only
                    # INFO/CLIENT administration remains available. No worker is asleep.
                    admin.must('CLIENT', 'PAUSE', '60000', 'WRITE')
                    paused = True
                payload = encode('GET', key) * 256 if case == 'limit' else (
                    encode('SET', key, 'must-not-execute') + encode('PING') * 128)
                peer.end(payload)
                wait_for(lambda: int(stats(admin)[b'tls_input_drains']) >
                         int(before[b'tls_input_drains']))
                if case == 'kill':
                    listing = admin.must('CLIENT', 'LIST', 'ID', peer.identity)
                    assert any(line.startswith(f'id={peer.identity} '.encode())
                               for line in listing.splitlines()), listing
                    assert admin.must('CLIENT', 'KILL', 'ID', peer.identity) == 1
                    assert admin.must('GET', key) == b'x' * 65536
                wait_for(lambda: int(stats(admin)[b'tls_forced_closes']) >
                         int(before[b'tls_forced_closes']))
                wait_for(lambda: not any(line.startswith(f'id={peer.identity} '.encode())
                         for line in admin.must('CLIENT', 'LIST').splitlines()))
                after = stats(admin)
                assert int(after[b'tls_forced_closes']) == int(before[b'tls_forced_closes']) + 1
                if case == 'limit':
                    field = b'client_output_buffer_limit_disconnections'
                    assert int(after[field]) == int(before[field]) + 1
                print('PASS forced TLS close once:', case)
            finally:
                peer.raw.close()
                if paused:
                    admin.must('CLIENT', 'UNPAUSE')
    finally:
        admin.must('CONFIG', 'SET', 'client-output-buffer-limit', old_limits)
        admin.must('DEL', key)
        admin.close()


if __name__ == '__main__':
    main()
