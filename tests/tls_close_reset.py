#!/usr/bin/env python3
"""A TLS connection that closes after its replies loses its peer while a record is in flight.

A client that offers only a CBC suite on TLS 1.2 gets no kernel TLS: the server encrypts into a
memory BIO and sends the ciphertext itself, one record at a time. QUIT or a protocol error behind
large replies makes the close an orderly one that still owes every reply. When the peer then reset
the connection, the failed send was taken for the last flight of a close that had already given up
the transport: the record was dropped, the connection went on, and the next record met the hold of
the dropped one (abort in Client::hold_tls, audit finding NET.2). Every case: the server answers
afterwards, the connection and its TLS state are gone, and the reset is counted as a peer abort,
not as a send error. A connection that is not closing, kernel TLS (a GCM suite) and TLS 1.3 are the
controls."""
import argparse
import itertools
from pathlib import Path
import socket
import ssl
import struct
import subprocess
import sys
import time
import traceback

from authfix import Resp, Run, Server

VALUE = 4 << 20   # six replies of this size are more than the socket buffers of a loopback take
SUITES = {'cbc': 'ECDHE-RSA-AES256-SHA384:AES256-SHA256:AES256-SHA', 'gcm': 'ECDHE-RSA-AES256-GCM-SHA384'}


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


def stats(port):
    with Resp(port) as c:
        body = c.cmd('INFO', 'stats') + b'\r\n' + c.cmd('INFO', 'clients')
    return {k: v for k, _, v in (line.partition(b':') for line in body.split(b'\r\n')) if _}


def number(row, key):
    return int(row.get(key, b'0'))


def reset_after_replies(tls_port, cipher, ending):
    """Six large GETs and an ending; read one record's worth, then reset the connection."""
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    if cipher == 'tls13':
        context.minimum_version = ssl.TLSVersion.TLSv1_3
    else:
        context.maximum_version = ssl.TLSVersion.TLSv1_2
        context.set_ciphers(SUITES[cipher])
    raw = socket.socket()
    # A small window: the server cannot hand the replies to the kernel, a send stays in flight.
    raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
    raw.settimeout(10)
    raw.connect(('127.0.0.1', tls_port))
    peer = context.wrap_socket(raw)
    try:
        peer.sendall(frame('PING'))
        assert peer.recv(64) == b'+PONG\r\n'
        peer.sendall(frame('GET', 'tls_close_reset') * 6 + ending)
        got = peer.recv(16384)
        assert got.startswith(b'$%d\r\n' % VALUE), got[:32]
        time.sleep(.2)  # the socket fills, the server's next record waits in the kernel
        negotiated = peer.cipher()[0]
    finally:
        peer.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
        peer.close()  # RST
    return negotiated


ENDINGS = {'QUIT': frame('QUIT'), 'protocol error': b'*1\r\n$4x\r\n', 'open': b''}
CASES = [('cbc', 'QUIT'), ('cbc', 'protocol error'), ('cbc', 'open'), ('gcm', 'QUIT'), ('tls13', 'QUIT')]


def probe(run, label, extra, certs):
    tls_port = run.args.port + 1
    extra = list(extra) + ['--tls-port', str(tls_port), '--tls-cert-file', str(certs / 'server.crt'),
                           '--tls-key-file', str(certs / 'server.key'), '--tls-ca-cert-file',
                           str(certs / 'ca.crt'), '--tls-auth-clients', 'no']
    with Server(run, label, '1s', extra=extra) as server:
        with Resp(server.port) as c:
            assert c.cmd('SET', 'tls_close_reset', b'B' * VALUE) == b'OK'
        for cipher, ending in CASES:
            name = f'{label}: {cipher}, {ending}'
            before = stats(server.port)
            try:
                negotiated = reset_after_replies(tls_port, cipher, ENDINGS[ending])
            except Exception as exc:
                run.check(name + ': replies began before the reset', repr(exc), None)
                return
            after, alive, deadline = {}, True, time.monotonic() + 8
            while True:
                try:
                    after = stats(server.port)
                except (OSError, AssertionError):
                    alive = False
                    break
                if (number(after, b'tls_current_connections') == 0 and
                        number(after, b'connected_clients') == 1) or time.monotonic() > deadline:
                    break
                time.sleep(.02)
            run.check(name + ': server answers after the reset', alive, True)
            if not alive:
                return  # the lifecycle record of the boot names the signal
            run.check(name + ': the connection is released',
                      (number(after, b'tls_current_connections'), number(after, b'connected_clients')), (0, 1))
            run.check(name + ': no send error is reported',
                      number(after, b'send_errors') - number(before, b'send_errors'), 0)
            if cipher == 'cbc':
                # Without this the row would pass on a transport that never had the defect.
                run.check(name + ': the memory BIO carried it (' + negotiated + ')',
                          number(after, b'tls_ktls_fallback') - number(before, b'tls_ktls_fallback'), 1)
                if ending != 'open':
                    run.check(name + ': the lost replies count as one peer abort',
                              number(after, b'peer_aborts') - number(before, b'peer_aborts'), 1)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True, help='plain port; the TLS listener takes the next one')
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    certs = args.output / 'certs'
    subprocess.run([sys.executable, str(Path(__file__).with_name('tls.py')), '--generate', str(certs)],
                   check=True, stdout=subprocess.DEVNULL)
    run = Run(args, args.binary)
    legs = [(engine, strict, databases, 0)
            for engine, strict, databases in itertools.product(('uring', 'epoll'), (0, 1), (1, 16))]
    legs.append(('uring', 0, 16, 1))  # workers that read other owners' strings themselves
    for engine, strict, databases, read_local in legs:
        args.databases = databases
        label = f'{engine}-strict{strict}-db{databases}' + ('-readlocal' if read_local else '')
        extra = ['--net-io', engine, '--strict-order', str(strict), '--read-local', str(read_local)]
        try:
            probe(run, label, extra, certs)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed every case', False, True)
    failures = run.finish()
    print(f'tls_close_reset: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
