#!/usr/bin/env python3
"""Finite half-close controls: preserve input accepted before a FIN."""
import argparse
import copy
import json
import os
from pathlib import Path
import socket
import ssl
import subprocess
import time
from _lib import Conn, encode
from persistfix2 import boot, wait


def probe(a, admin, count, suffix=b'', control=()):
    key = f'wave14:fin:{count}:{int(bool(suffix))}' + (f':{control}' if control else '')
    assert admin.must('DEL', key) == 0
    client = Conn('127.0.0.1', a.port)
    identity = client.must('CLIENT', 'ID')
    replies = []
    error = None
    try:
        prefix = encode(*control) if control else b''
        client.sock.sendall(prefix + encode('INCR', key) * count + suffix)
        client.sock.shutdown(socket.SHUT_WR)
        # Keep the read half open, so an RST cannot explain discarded input.
        client._read_deadline = time.monotonic() + 10
        try:
            for _ in range(count + bool(control)):
                replies.append(client.read())
            assert client.file.read(1) == b'', 'reply stream did not end'
        except Exception as failure:
            error = repr(failure)
        wait(lambda: not any(line.startswith(f'id={identity} '.encode())
                             for line in admin.must('CLIENT', 'LIST').splitlines()),
             'half-closed client retired', 10)
        value = admin.must('GET', key)
    finally:
        client.close()
    expected = ([b'OK'] if control else []) + list(range(1, count + 1))
    return dict(count=count, applied=int(value or b'0'), replies=len(replies),
                ordered=replies == expected, error=error,
                partial_suffix=bool(suffix), control=list(control))


def stalled_reply(a, admin):
    key = 'wave14:fin:large-reply'
    assert admin.must('SET', key, b'x' * (4 * 1024 * 1024)) == b'OK'
    client = Conn('127.0.0.1', a.port, rcvbuf=1024)
    identity = client.must('CLIENT', 'ID')
    try:
        client.send('GET', key)
        client.sock.shutdown(socket.SHUT_WR)
        def present():
            return any(line.startswith(f'id={identity} '.encode())
                       for line in admin.must('CLIENT', 'LIST').splitlines())

        if a.oracle:
            wait(lambda: not present(), 'Redis retired stalled client', 5)
        else:
            # M10 keeps an orderly close alive while the reply is blocked.
            # Observe a real reply prefix without releasing receive credit.
            client.sock.settimeout(5)
            assert client.sock.recv(1, socket.MSG_PEEK) == b'$'
            until = time.monotonic() + 5
            while time.monotonic() < until:
                assert present(), 'stalled client retired before its reply drained'
                time.sleep(.05)
            assert present()
            client.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
            if hasattr(socket, "TCP_WINDOW_CLAMP"):
                client.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_WINDOW_CLAMP, 1 << 20)
            client.sock.settimeout(15)
            assert client.read() == b'x' * (4 * 1024 * 1024)
            assert client.file.read(1) == b'', 'expected EOF after the complete reply'
            wait(lambda: not present(), 'drained client retired', 5)
    finally:
        client.close()
        admin.must('DEL', key)
    return dict(kind='stalled-reply', retired=True)


def tls_probe(a, admin, certs, count, version, abrupt=False):
    """Queue application records and close_notify in one TCP write, without reading replies."""
    key = f'wave14:tls-fin:{count}:{version.name}:{abrupt}'
    admin.must('DEL', key)
    ctx = ssl.create_default_context(cafile=str(certs / 'ca.crt'))
    ctx.check_hostname = False
    ctx.set_ciphers('DEFAULT:ECDHE-RSA-AES128-SHA256')
    ctx.minimum_version = ctx.maximum_version = version
    incoming, outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
    engine = ctx.wrap_bio(incoming, outgoing, server_side=False, server_hostname='localhost')
    with socket.create_connection(('127.0.0.1', a.port + 1), timeout=5) as raw:
        def flush():
            data = outgoing.read()
            if data:
                raw.sendall(data)
        while True:
            try:
                engine.do_handshake()
                flush()
                break
            except ssl.SSLWantReadError:
                flush()
                data = raw.recv(65536)
                assert data, 'EOF in TLS handshake'
                incoming.write(data)
        engine.write(encode('CLIENT', 'ID'))
        flush()
        reply = b''
        while not reply.endswith(b'\r\n'):
            try:
                reply += engine.read(1024)
            except ssl.SSLWantReadError:
                flush()
                data = raw.recv(65536)
                assert data, 'EOF obtaining TLS client ID'
                incoming.write(data)
        assert reply.startswith(b':'), reply
        identity = int(reply[1:-2])
        payload = encode('INCR', key) * count
        while payload:
            payload = payload[engine.write(payload):]
        if not abrupt:
            try:
                engine.unwrap()
            except ssl.SSLWantReadError:
                pass
        # One send contains the final application records and terminal TLS alert.
        flush()
        raw.shutdown(socket.SHUT_WR)
        wait(lambda: not any(line.startswith(f'id={identity} '.encode())
                             for line in admin.must('CLIENT', 'LIST').splitlines()),
             'TLS EOF client retired', 10)
        applied = int(admin.must('GET', key) or b'0')
    assert applied == count, (version.name, abrupt, count, applied)
    return dict(kind='tls-eof', version=version.name, abrupt=abrupt,
                count=count, applied=applied)


def main():
    p = argparse.ArgumentParser()
    for name in ('binary', 'oracle', 'output'):
        p.add_argument('--'+name, type=Path, required=True)
    p.add_argument('--tls-oracle', type=Path)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    a = p.parse_args(); os.environ['LC_ALL'] = 'C'
    a.output.mkdir(parents=True, exist_ok=True)
    legs = [(True, 'oracle', 'normal', 1)] + [
        (False, mode, engine, db) for mode in ('1s',)
        for engine in ('uring', 'epoll') for db in (1, 16)]
    rows = []; failures = []
    for oracle, mode, engine, db in legs:
        leg = copy.copy(a); leg.oracle = oracle; leg.mode = mode; leg.engine = engine
        leg.output = a.output/f'{mode}-{engine}-db{db}'
        if oracle: leg.binary = a.oracle
        try:
            with boot(leg, 'server', ['--databases', str(db)]) as (_, admin, _):
                for count, suffix in [(n, b'') for n in (1, 32, 65, 256, 4096, 65536)] + [
                        (65, b'*2\r\n$4\r\nINCR\r\n$20\r\ntruncated')]:
                    try:
                        row = dict(leg=leg.output.name, **probe(leg, admin, count, suffix))
                        rows.append(row); print(row, flush=True)
                        if row['count'] != row['applied'] or not row['ordered'] or row['error']:
                            failures.append(row)
                    except Exception as error:
                        row = dict(leg=leg.output.name, count=count, error=repr(error))
                        rows.append(row); failures.append(row); print(row, flush=True)
                try:
                    row = dict(leg=leg.output.name, **stalled_reply(leg, admin))
                    rows.append(row); print(row, flush=True)
                except Exception as error:
                    row = dict(leg=leg.output.name, kind='stalled-reply', error=repr(error))
                    rows.append(row); failures.append(row); print(row, flush=True)
                for control in [('DEBUG', 'SLEEP', '.02'), ('CLIENT', 'TRACKING', 'ON')]:
                    try:
                        row = dict(leg=leg.output.name, **probe(leg, admin, 65, control=control))
                        rows.append(row); print(row, flush=True)
                        if row['count'] != row['applied'] or not row['ordered'] or row['error']:
                            failures.append(row)
                    except Exception as error:
                        row = dict(leg=leg.output.name, control=list(control), error=repr(error))
                        rows.append(row); failures.append(row); print(row, flush=True)
        except Exception as error:
            failures.append(dict(leg=leg.output.name, error=repr(error)))
        (a.output/'results.json').write_text(json.dumps(dict(rows=rows, failures=failures), indent=2)+'\n')
    # TLS legs use the same finite mutation/retirement assertion. The TLS oracle can
    # be supplied separately when the plaintext oracle was built without TLS.
    certs = (a.output / 'tls-certs').resolve()
    subprocess.run(['python3', 'tests/tls.py', '--generate', str(certs)], check=True)
    tls_options = ['--tls-port', str(a.port + 1), '--tls-cert-file', str(certs/'server.crt'),
                   '--tls-key-file', str(certs/'server.key'), '--tls-ca-cert-file',
                   str(certs/'ca.crt'), '--tls-auth-clients', 'no']
    for oracle, mode, engine, db in legs:
        for ktls in ([None] if oracle else [0, 1]):
            leg = copy.copy(a)
            leg.oracle, leg.mode, leg.engine = oracle, mode, engine
            leg.output = a.output / f'tls-{mode}-{engine}-db{db}-ktls{ktls}'
            if oracle:
                leg.binary = a.tls_oracle or a.oracle
            options = tls_options + ['--databases', str(db)]
            if not oracle:
                if ktls == 0:
                    options += ['--tls-ciphers', 'ECDHE-RSA-AES128-SHA256',
                                '--tls-ciphersuites', 'TLS_CHACHA20_POLY1305_SHA256']
            try:
                with boot(leg, 'server', options) as (_, admin, _):
                    for version in (ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_3):
                        for abrupt in (False, True):
                            for count in (16, 65, 256):
                                row = dict(leg=leg.output.name,
                                           **tls_probe(leg, admin, certs, count, version, abrupt))
                                rows.append(row)
                                print(row, flush=True)
            except Exception as error:
                row = dict(leg=leg.output.name, error=repr(error))
                failures.append(row)
                print(row, flush=True)
            (a.output/'results.json').write_text(
                json.dumps(dict(rows=rows, failures=failures), indent=2)+'\n')
    assert not failures, failures


if __name__ == '__main__': main()
