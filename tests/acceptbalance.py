#!/usr/bin/env python3
"""Accept placement correctness only. Own every child PID; no rate/latency measurement.

What the placement algorithm guarantees (src/core/io_loop.h accept_balance_target):
exactly-once reservation accounting, and, when each connection is adopted before the
next one arrives, placement on a thread holding the current minimum (or on the
accepting thread while it is within the margin), so the spread stays <= max(margin, 1).
Under simultaneous accepts it guarantees no bound. Hence:
  - the SEQUENTIAL case asserts exact placement at every step;
  - STORMS (8 x 32, 8 x 128 simultaneous, and one process connecting back-to-back)
    assert conservation, reservation zeros and max - min <= margin + 3 (a regression
    detector), repeat 5 times, require the median spread <= 2 and record how often the
    strict <= 2 held (a statistic, not a failure); the knob-0 arm of the same storm must
    show a larger spread than the knob-1 arm in every repetition.
Reservation zeros are read from the accept_inflight=<n> suffix of DEBUG LBSIGNALS.
Every spread has N test clients plus one retained observer.
"""
import argparse
from collections import Counter
from contextlib import contextmanager
import json
import multiprocessing as mp
import os
from pathlib import Path
import signal
import socket
import ssl
import statistics
import struct
import subprocess
import time
import traceback

import _lib
import tls

MARGIN = 1          # the knob value the balanced arms boot with (the 1.1.1 default)
REPEATS = 5


def cpus(text):
    result = set()
    for part in text.split(','):
        bounds = list(map(int, part.split('-')))
        result.update(range(bounds[0], bounds[-1] + 1))
    return result


def connect(port, unix=None, context=None, host='127.0.0.1'):
    if unix:
        sock = socket.socket(socket.AF_UNIX)
        sock.settimeout(20)
        sock.connect(str(unix))
    else:
        sock = socket.create_connection((host, port), timeout=20)
    if context:
        sock = context.wrap_socket(sock, server_hostname='localhost')
    c = _lib.Conn.__new__(_lib.Conn)
    c.host, c.port, c.sock, c.file = host, port, sock, sock.makefile('rb')
    return c


def identity(c, name):
    assert c.must('CLIENT', 'SETNAME', name) == b'OK'
    return (c.must('CLIENT', 'ID'), c.must('DEBUG', 'IO-THREAD'), name,
            c.sock.getsockname())


def storm_worker(barrier, pipe, port, n, worker, cores, kind='tcp', unix=None, certs=None):
    clients = []
    try:
        context = None
        if kind == 'tls':
            context = ssl.create_default_context(cafile=str(Path(certs) / 'ca.crt'))
        barrier.wait(30)
        # Connect the complete burst before sending the checking commands.
        clients = [connect(port, unix=unix if kind == 'unix' else None, context=context)
                   for _ in range(n)]
        rows = [identity(c, f'storm-{kind}-{worker}-{i}') + (kind,) for i, c in enumerate(clients)]
        pipe.send(('ok', rows))
        message = pipe.recv()
        while message != 'close':
            # 'recheck': every connection reports its owner again (TLS stability).
            assert message == 'recheck', message
            pipe.send(('ok', [c.must('DEBUG', 'IO-THREAD') for c in clients]))
            message = pipe.recv()
    except BaseException:
        pipe.send(('FAIL', traceback.format_exc()))
    finally:
        for c in clients:
            c.close()
        pipe.close()


def maxclients_worker(barrier, pipe, port, n):
    clients = []
    try:
        barrier.wait(30)
        clients = [connect(port) for _ in range(n)]
        while True:
            replies = []
            for c in clients:
                try:
                    reply = c.cmd('PING')
                except (EOFError, ConnectionError) as error:
                    reply = _lib.RespError(f'closed before reply: {error!r}'.encode())
                replies.append(reply)
            pipe.send(('ok', [r.decode() if isinstance(r, bytes) else 'ERR:' + str(r)
                              for r in replies]))
            message = pipe.recv()
            if message == 'close':
                break
            assert message == 'ping', message      # PING every connection again
    except BaseException:
        pipe.send(('FAIL', traceback.format_exc()))
    finally:
        for c in clients:
            c.close()
        pipe.close()


def reset_worker(barrier, pipe, port, n):
    done = 0
    try:
        barrier.wait(30)
        linger = struct.pack('ii', 1, 0)
        for _ in range(n):
            sock = socket.create_connection(('127.0.0.1', port), timeout=20)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, linger)
            sock.close()        # SO_LINGER 0: the close sends RST
            done += 1
        pipe.send(('ok', done))
    except BaseException:
        pipe.send(('FAIL', traceback.format_exc()))
    finally:
        pipe.close()


def churn_worker(barrier, pipe, port, stop):
    """connect/PING/close until stopped; connection errors after the stop are expected."""
    completed = errors = 0
    try:
        barrier.wait(30)
        while not stop.is_set():
            try:
                c = connect(port)
            except OSError:
                errors += 1
                time.sleep(.001)
                continue
            try:
                if c.cmd('PING') == b'PONG':
                    completed += 1
            except (OSError, EOFError):
                errors += 1
            finally:
                c.close()
        pipe.send(('ok', dict(completed=completed, errors=errors)))
    except BaseException:
        pipe.send(('FAIL', traceback.format_exc()))
    finally:
        pipe.close()


@contextmanager
def server(a, label, knob, extra=(), controllers=None, binary=None):
    directory = (a.output / label).resolve()
    directory.mkdir(parents=True, exist_ok=True)
    controllers = getattr(a, 'controllers', False) if controllers is None else controllers
    command = ['taskset', '-c', a.cores, *getattr(a, 'launcher', []), binary or a.binary,
               '--port', str(a.port),
               '--bind', '127.0.0.1', '--protected-mode', 'no', '--save', '',
               '--appendonly', 'no', '--dir', str(directory), '--shards', '16',
               '--thread-mode', a.mode, '--net-io', a.net_io, '--enable-debug-command', 'yes',
               '--accept-balance', str(knob), '--net-incoming-cpu', '0']
    if controllers:
        # The shipped balancers on; split adds the automatic FLIP controller, fused the
        # reorder scheduler (fused refuses flip-auto 1).
        command += ['--key-lb', '1', '--client-lb', '1']
        command += ['--flip-auto', '1'] if a.mode == '2s' else ['--flip-auto', '0', '--reorder', '1']
    else:
        command += ['--key-lb', '0', '--client-lb', '0', '--flip-auto', '0']
    if a.mode == '2s':
        count = len(cpus(a.cores))
        command += ['--ratio', f'{count * 3 // 4}:{count - count * 3 // 4}']
    command += list(extra)
    from splitroute import route
    command = route(command)
    (directory / 'command.json').write_text(json.dumps(command, indent=2) + '\n')
    control = None
    with (directory / 'server.log').open('w') as log:
        proc = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT,
                                env={**os.environ, 'LC_ALL': 'C', **getattr(a, 'server_env', {})})
        try:
            deadline = time.monotonic() + 120
            while control is None:
                assert proc.poll() is None, f'boot exited {proc.returncode}: {directory}/server.log'
                try:
                    control = connect(a.port)
                    assert control.must('PING') == b'PONG'
                except (ConnectionError, EOFError, TimeoutError):
                    # The exclusive boot probe can briefly listen before workers start.
                    # Close that failed probe connection and re-arm on fresh state, bounded.
                    if control:
                        control.close()
                    control = None
                    assert time.monotonic() < deadline, 'boot readiness timeout'
                    time.sleep(.025)
            assert control.must('CONFIG', 'GET', 'accept-balance') == [b'accept-balance', str(knob).encode()]
            yield control, proc
        finally:
            if control:
                control.close()
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                try:
                    proc.wait(60)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                    raise AssertionError(f'owned PID {proc.pid} shutdown timeout')
            assert proc.returncode == 0, f'server exited {proc.returncode}: {directory}/server.log'


def socket_path(a, name):
    """An AF_UNIX path within sun_path's 107 bytes: the gate's job directories are deep,
    so use the path relative to the shared working directory when that is shorter."""
    full = (a.output / name).resolve()
    relative = Path(os.path.relpath(full))
    path = relative if len(str(relative)) < len(str(full)) else full
    assert len(str(path)) < 100, ('unix socket path too long', str(path))
    return path


def threads(control):
    """{tid: (clients, accept_inflight)} for every client-serving thread."""
    raw = control.must('DEBUG', 'LBSIGNALS')
    rows = {}
    for line in raw.decode().splitlines():
        fields = line.split()
        if not fields or fields[0] != 'thread':
            continue
        assert fields[-1].startswith('accept_inflight='), ('missing reservation readout', line)
        inflight = int(fields[-1].split('=', 1)[1])
        if fields[2] in ('io', 'fused'):
            rows[int(fields[1])] = (int(fields[4]), inflight)
        else:
            assert inflight == 0, ('reservation on a non-client thread', line)
    assert rows, 'empty IO inventory'
    return rows


def snapshot(control):
    return {tid: row[0] for tid, row in threads(control).items()}


def reservations_zero(control, timeout=20):
    """Wait (bounded) until every accept reservation has landed; return the settled counts."""
    deadline = time.monotonic() + timeout
    while True:
        rows = threads(control)
        inflight = {tid: row[1] for tid, row in rows.items() if row[1]}
        if not inflight:
            return {tid: row[0] for tid, row in rows.items()}
        assert time.monotonic() < deadline, ('reservations remain', inflight)
        time.sleep(.005)


def drained(control):
    observer = control.must('DEBUG', 'IO-THREAD')
    deadline = time.monotonic() + 20
    while True:
        counts = reservations_zero(control)
        residual = {tid: count - (tid == observer) for tid, count in counts.items()}
        if all(n == 0 for n in residual.values()):
            return residual
        assert time.monotonic() < deadline, f'disconnect residuals {residual}'
        time.sleep(.01)


class Workers:
    """Spawned client processes sharing one start barrier; joined and checked on exit."""

    def __init__(self, target, arg_lists):
        context = mp.get_context('spawn')
        # Keep the barrier referenced: Process.start() drops its args, and a collected
        # barrier unlinks the named semaphore before spawned children attach to it.
        self.barrier = barrier = context.Barrier(len(arg_lists))
        self.procs, self.pipes = [], []
        for args in arg_lists:
            parent, child = context.Pipe()
            proc = context.Process(target=target, args=(barrier, child, *args))
            proc.start()
            child.close()
            self.procs.append(proc)
            self.pipes.append(parent)

    def gather(self, timeout=120):
        results = []
        for pipe in self.pipes:
            assert pipe.poll(timeout), 'client worker did not report'
            status, data = pipe.recv()
            assert status == 'ok', data
            results.append(data)
        return results

    def send(self, message):
        for pipe in self.pipes:
            pipe.send(message)

    def close(self):
        for pipe in self.pipes:
            try:
                pipe.send('close')
            except (BrokenPipeError, EOFError, OSError):
                pass
        for proc in self.procs:
            proc.join(60)
            if proc.is_alive():
                proc.kill()
                proc.join()
            assert proc.exitcode == 0, f'client worker {proc.pid}: {proc.exitcode}'
        for pipe in self.pipes:
            pipe.close()


def check_conservation(control, rows, n):
    """Every connection's own DEBUG IO-THREAD agrees with the per-thread counts."""
    counts = reservations_zero(control)
    observer = control.must('DEBUG', 'IO-THREAD')
    expected = Counter(row[1] for row in rows)
    expected[observer] += 1
    assert counts == {tid: expected[tid] for tid in counts}, ('owner/count disagreement', counts, expected)
    assert sum(counts.values()) == n + 1, ('total including observer', counts)
    return counts


def one_storm(control, a, n, mode, unix=None):
    """mode: 'storm' (8 processes, simultaneous) or 'single' (one process, back-to-back)."""
    clients, workers, rows = [], None, []
    try:
        if mode == 'storm':
            workers = Workers(storm_worker, [(a.port, n // 8, w, a.cores, 'tcp')
                                             for w in range(8)])
            for data in workers.gather():
                rows.extend(data)
        else:
            clients = [connect(a.port, unix=unix) for _ in range(n)]
            rows = [identity(c, f'client-{i}') for i, c in enumerate(clients)]
        counts = check_conservation(control, rows, n)
        listed = parse_clients(control)
        assert len(listed) == n + 1, 'CLIENT LIST count'
        for row in rows:
            cid, tid, name, local = row[:4]
            item = listed[cid]
            assert item['name'] == name
            if unix:
                assert item['addr'] == str(unix) + ':0' and item['laddr'] == str(unix) + ':0'
            else:
                assert item['addr'] == f'{local[0]}:{local[1]}'
                assert item['laddr'] == f'127.0.0.1:{a.port}'
        values = list(counts.values())
        return dict(spread=max(values) - min(values), max=max(values), min=min(values),
                    total=sum(values), counts=counts)
    finally:
        for c in clients:
            c.close()
        if workers:
            workers.close()


def storms(a, n, mode, unix=False):
    """REPEATS repetitions per knob arm; the arms are compared repetition by repetition."""
    label = f'storm-{mode}-{n}' + ('-unix' if unix else '')
    result = {}
    for knob in (0, MARGIN):
        path = socket_path(a, f'u{knob}.sock') if unix else None
        extra = ['--unixsocket', str(path)] if unix else []
        with server(a, f'{label}-knob{knob}', knob, extra) as (control, _):
            reps = []
            for repeat in range(REPEATS):
                record = one_storm(control, a, n, mode, unix=path)
                record['repeat'] = repeat
                reps.append(record)
                print(label, 'knob', knob, 'repeat', repeat, 'spread', record['spread'],
                      'max/min', record['max'], record['min'], flush=True)
                (a.output / f'{label}.json').write_text(json.dumps(result | {knob: reps}, indent=2,
                                                                   default=str) + '\n')
                drained(control)
            result[knob] = reps
    balanced = [r['spread'] for r in result[MARGIN]]
    kernel = [r['spread'] for r in result[0]]
    summary = dict(balanced=balanced, kernel=kernel,
                   balanced_median=statistics.median(balanced),
                   strict_le_2=f'{sum(s <= 2 for s in balanced)}/{len(balanced)}')
    (a.output / f'{label}.json').write_text(json.dumps(dict(result, summary=summary), indent=2,
                                                       default=str) + '\n')
    print(label, 'summary', summary, flush=True)
    assert all(s <= MARGIN + 3 for s in balanced), ('storm spread > margin + 3', summary)
    assert summary['balanced_median'] <= 2, ('storm median spread > 2', summary)
    if unix:
        # Knob 0 deals AF_UNIX connections round-robin from the listener's owner (not by a
        # kernel hash), so its spread is already small: no below-kernel comparison exists.
        assert all(s <= MARGIN + 3 for s in kernel), ('round-robin UNIX spread', summary)
    else:
        assert all(b < k for b, k in zip(balanced, kernel)), ('balanced not below kernel spread', summary)
    return summary


def sequential(a, extra=(), steps=None):
    """Each connection is adopted (its own DEBUG IO-THREAD reply, reservations zero)
    before the next connect: the owner must hold the minimum, spread <= 1 throughout."""
    label = 'sequential' + ('-' + '-'.join(x.lstrip('-') for x in extra) if extra else '')
    clients, trace = [], []
    with server(a, label, MARGIN, list(extra)) as (control, _):
        try:
            before = reservations_zero(control)
            steps = steps or 3 * len(before) + 5
            for step in range(steps):
                c = connect(a.port)
                clients.append(c)
                owner = c.must('DEBUG', 'IO-THREAD')
                after = reservations_zero(control)
                trace.append(dict(step=step, owner=owner, before=before, after=after))
                assert owner in before, ('owner is not a client thread', owner, before)
                low = min(before.values())
                # margin 1: the accepting thread keeps a connection only while it holds the
                # minimum itself, so in both branches the owner held the minimum.
                assert before[owner] == low, ('owner was not a current-minimum thread', trace[-1])
                assert after == {**before, owner: before[owner] + 1}, ('counts moved', trace[-1])
                assert max(after.values()) - min(after.values()) <= 1, ('spread > 1', trace[-1])
                before = after
        finally:
            (a.output / f'{label}.json').write_text(json.dumps(trace, indent=2) + '\n')
            for c in clients:
                c.close()
        drained(control)
    return dict(steps=len(trace), final=trace[-1]['after'] if trace else None)


def parse_clients(control):
    rows = [dict(field.split('=', 1) for field in line.split())
            for line in control.must('CLIENT', 'LIST').decode().splitlines()]
    ids = [int(row['id']) for row in rows]
    assert len(ids) == len(set(ids)), 'duplicate client IDs'
    return dict(zip(ids, rows))


COMMANDS = [('PING',), ('SET', 'ab:key', '1'), ('GET', 'ab:key'),
            ('INCR', 'ab:key'), ('MSET', 'ab:x', 'x', 'ab:y', 'y'),
            ('MGET', 'ab:x', 'ab:y', 'ab:missing'), ('LPUSH', 'ab:list', 'a', 'b'),
            ('LRANGE', 'ab:list', '0', '-1'), ('HSET', 'ab:hash', 'f', 'v'),
            ('HGET', 'ab:hash', 'f'), ('MULTI',), ('SET', 'ab:tx', 't'),
            ('GET', 'ab:tx'), ('EXEC',), ('DEL', 'ab:key', 'ab:x', 'ab:y', 'ab:list',
                                       'ab:hash', 'ab:tx')]


def parity(a, knob):
    replies, clients = [], []
    with server(a, f'parity-{knob}', knob) as (control, _):
        try:
            clients = [connect(a.port) for _ in range(64)]
            rows = [identity(c, f'parity-{i}') for i, c in enumerate(clients)]
            for c in clients:
                replies.append([c.cmd(*command) for command in COMMANDS])
            listed = parse_clients(control)
            assert len(listed) == 65
            for cid, tid, name, local in rows:
                assert listed[cid]['name'] == name
                assert listed[cid]['addr'] == f'{local[0]}:{local[1]}'
                assert listed[cid]['laddr'] == f'127.0.0.1:{a.port}'
            assert int(_lib.info(control, 'clients')['connected_clients']) == 65
            assert int(_lib.info(control, 'stats')['total_connections_received']) == 65
            denied = control.cmd('CONFIG', 'SET', 'accept-balance', str(knob))
            assert isinstance(denied, _lib.RespError) and str(denied) == 'ERR parameter is immutable at runtime', denied
            for cid, _, _, _ in rows:
                assert control.must('CLIENT', 'KILL', 'ID', cid) == 1
            for c in clients: c.close()
            clients.clear()
            drained(control)
        finally:
            for c in clients: c.close()
    return replies


def lifecycle(a, knob):
    with server(a, f'maxclients-{knob}', knob, ['--maxclients', '32']) as (control, _):
        clients = []
        try:
            clients = [connect(a.port) for _ in range(36)] # retained observer + 31 admitted + 5 refused
            replies = [c.cmd('PING') for c in clients]
            assert replies.count(b'PONG') == 31, replies
            assert sum(isinstance(r, _lib.RespError) and 'max number of clients' in str(r)
                       for r in replies) == 5, replies
            assert int(_lib.info(control, 'clients')['connected_clients']) == 32
        finally:
            for c in clients: c.close()
        drained(control)
    addresses = json.loads(subprocess.check_output(['ip', '-j', '-4', 'addr'], text=True))
    external = [entry['local'] for interface in addresses for entry in interface['addr_info']
                if entry.get('scope') == 'global']
    assert external, 'protected mode needs a local nonloopback address; no skip'
    with server(a, f'protected-{knob}', knob,
                ['--bind', '0.0.0.0', '--protected-mode', 'yes']) as (control, _):
        c = connect(a.port, host=external[0])
        try:
            refusal = c.cmd('PING')
            assert isinstance(refusal, _lib.RespError) and str(refusal).startswith('DENIED ')
        finally:
            c.close()
        assert control.must('PING') == b'PONG'
        reservations_zero(control)
    return str(refusal)


def maxclients_storm(a, knob):
    """maxclients 64, 8 x 32 simultaneous connects: exactly 63 admitted plus the observer."""
    with server(a, f'maxclients-storm-{knob}', knob, ['--maxclients', '64']) as (control, _):
        workers = Workers(maxclients_worker, [(a.port, 32) for _ in range(8)])
        try:
            replies = [r for data in workers.gather() for r in data]
            pong = replies.count('PONG')
            refused = sum(r.startswith('ERR:') and 'max number of clients reached' in r
                          for r in replies)
            assert pong == 63 and refused == 256 - 63, dict(pong=pong, refused=refused,
                                                             other=Counter(replies).most_common(5))
            assert int(_lib.info(control, 'clients')['connected_clients']) == 64
            counts = reservations_zero(control)
            assert sum(counts.values()) == 64, counts
        finally:
            workers.close()
        drained(control)
        rejected = int(_lib.info(control, 'stats')['rejected_connections'])
        assert rejected == 256 - 63, rejected
    return dict(admitted=63, refused=256 - 63)


def listen_drops():
    """Kernel-wide TcpExt ListenDrops (None when /proc/net/netstat is unreadable)."""
    try:
        rows = [line.split() for line in open('/proc/net/netstat') if line.startswith('TcpExt:')]
        return int(dict(zip(rows[0], rows[1]))['ListenDrops'])
    except (OSError, IndexError, KeyError, ValueError):
        return None


def reset_storm(a, knob, total=10000):
    """Connect-then-RST (SO_LINGER 0): counts and reservations return to zero and the
    server still serves.

    Not every reset connection reaches accept(): when the listener's accept queue is
    full the kernel drops the client's final ACK (TcpExt ListenOverflows/ListenDrops);
    the client already considers itself connected, closes with RST, and the kernel
    discards the pending request without ever queueing it. The server cannot see such a
    connection (its accept_err stays 0), so total_connections_received may fall short of
    the resets. Each such loss increments the kernel's ListenDrops, which is namespace
    wide (other listeners only add to it), so shortfall <= ListenDrops delta holds; the
    shortfall itself is recorded as a statistic and bounded at 1% as a regression detector.
    """
    with server(a, f'reset-storm-{knob}', knob) as (control, _):
        before = int(_lib.info(control, 'stats')['total_connections_received'])
        drops_before = listen_drops()
        workers = Workers(reset_worker, [(a.port, total // 8) for _ in range(8)])
        try:
            done = sum(workers.gather(300))
        finally:
            workers.close()
        assert done == total, done
        residual = drained(control)
        received = int(_lib.info(control, 'stats')['total_connections_received']) - before
        drops_after = listen_drops()
        drops = None if drops_before is None or drops_after is None else drops_after - drops_before
        shortfall = total - received
        assert 0 <= shortfall <= total // 100, ('storm accepts', received, total, drops)
        assert drops is None or shortfall <= drops, ('accepts missing without kernel listen drops',
                                                    shortfall, drops)
        # The server still accepts and serves after the storm.
        c = connect(a.port)
        try:
            assert c.must('PING') == b'PONG'
        finally:
            c.close()
        drained(control)
    return dict(resets=done, storm_accepts=received, shortfall=shortfall,
                kernel_listen_drops=drops, residual=residual)


def mixed_storm(a, knob):
    """UNIX + TCP + TLS simultaneously: TLS owners never change; plain and UNIX are
    conserved and the whole server stays within the storm tolerance."""
    certs = (a.output / 'certs').resolve()
    if not (certs / 'server.crt').exists(): tls.generate(certs)
    path = socket_path(a, f'm{knob}.sock')
    extra = ['--unixsocket', str(path), '--tls-port', str(a.port + 1),
             '--tls-cert-file', str(certs / 'server.crt'), '--tls-key-file', str(certs / 'server.key'),
             '--tls-ca-cert-file', str(certs / 'ca.crt'), '--tls-auth-clients', 'no']
    plan = [('tcp', 64)] * 3 + [('unix', 64)] * 3 + [('tls', 32)] * 2
    with server(a, f'mixed-storm-{knob}', knob, extra) as (control, _):
        args = [((a.port + 1) if kind == 'tls' else a.port, n, w, a.cores, kind,
                 str(path), str(certs)) for w, (kind, n) in enumerate(plan)]
        workers = Workers(storm_worker, args)
        try:
            data = workers.gather()
            rows = [row for part in data for row in part]
            n = sum(n for _, n in plan)
            counts = check_conservation(control, rows, n)
            # TLS ownership is fixed at accept: three later reads agree with the first.
            for _ in range(3):
                workers.send('recheck')
                again = workers.gather()
                for (kind, _), first, later in zip(plan, data, again):
                    if kind == 'tls':
                        assert [row[1] for row in first] == later, 'TLS owner changed'
            listed = parse_clients(control)
            for row in rows:
                item = listed[row[0]]
                if row[4] == 'unix':
                    assert item['addr'] == str(path) + ':0', item
                else:
                    assert item['laddr'] == f'127.0.0.1:{a.port + (row[4] == "tls")}', item
            values = list(counts.values())
            spread = max(values) - min(values)
            plain = Counter(row[1] for row in rows if row[4] != 'tls')
            secure = Counter(row[1] for row in rows if row[4] == 'tls')
            # TLS stays where the kernel put it, and its handshakes finish after the plain
            # bursts, so TLS adds unbalanced connections on top of the balanced ones. The
            # storm tolerance therefore applies above the largest per-thread TLS count.
            if knob:
                assert spread <= MARGIN + 3 + max(secure.values()), (
                    'mixed storm spread > margin + 3 + TLS maximum', counts, dict(secure))
        finally:
            workers.close()
        drained(control)
    return dict(spread=spread, counts=counts, plain=dict(plain), tls=dict(secure))


def tls_check(a, knob):
    certs = (a.output / 'certs').resolve()
    if not (certs / 'server.crt').exists(): tls.generate(certs)
    context = ssl.create_default_context(cafile=str(certs / 'ca.crt'))
    extra = ['--tls-port', str(a.port + 1), '--tls-cert-file', str(certs / 'server.crt'),
             '--tls-key-file', str(certs / 'server.key'), '--tls-ca-cert-file', str(certs / 'ca.crt'),
             '--tls-auth-clients', 'no']
    with server(a, f'tls-{knob}', knob, extra) as (control, _):
        clients = []
        try:
            clients = [connect(a.port + 1, context=context) for _ in range(64)]
            owners = []
            for i, c in enumerate(clients):
                assert c.must('PING') == b'PONG'
                row = identity(c, f'tls-{i}')
                owners.append(row[1])
                assert [c.must('DEBUG', 'IO-THREAD') for _ in range(3)] == [row[1]] * 3
            info = _lib.info(control, 'all')
            assert int(info['tls_connections_received']) == 64, info
            assert len(parse_clients(control)) == 65
            reservations_zero(control)
            return dict(owners=dict(Counter(owners)), note='accepting-owner exclusion proved by serverless TLS admission case; live ownership stable')
        finally:
            for c in clients: c.close()


def busy_script(a, knob):
    """Fused: a busy EVAL plus a 64-connection storm. BUSY replies, SCRIPT KILL from a new
    connection, then all 64 answer PING and every reservation is zero."""
    assert a.mode == '1s'
    with server(a, f'busy-{knob}', knob, ['--busy-reply-threshold', '100']) as (control, _):
        runner = connect(a.port)
        workers = None
        try:
            runner.raw(_lib.encode('EVAL', 'while true do end', '0'))
            deadline = time.monotonic() + 30
            while True:
                probe = connect(a.port)
                try:
                    reply = probe.cmd('PING')
                finally:
                    probe.close()
                if isinstance(reply, _lib.RespError) and str(reply).startswith('BUSY'):
                    break
                assert time.monotonic() < deadline, ('script never became busy', reply)
                time.sleep(.05)
            workers = Workers(maxclients_worker, [(a.port, 8) for _ in range(8)])
            replies = [r for data in workers.gather() for r in data]
            busy = sum(r.startswith('ERR:') and r[4:].startswith('BUSY') for r in replies)
            assert busy == 64, Counter(replies).most_common(5)
            # Every storm connection answered BUSY, so every handoff landed while Lua ran
            # (DEBUG LBSIGNALS itself is refused BUSY until the kill).
            killer = connect(a.port)
            try:
                assert killer.must('SCRIPT', 'KILL') == b'OK'
            finally:
                killer.close()
            killed = runner.read()
            assert isinstance(killed, _lib.RespError) and 'Script killed' in str(killed), killed
            # The same 64 storm connections now answer PING.
            workers.send('ping')
            after = [r for data in workers.gather() for r in data]
            assert after.count('PONG') == 64, Counter(after).most_common(5)
            counts = reservations_zero(control)
            assert sum(counts.values()) == 66, counts      # 64 + runner + observer
        finally:
            if workers:
                workers.close()
            runner.close()
        drained(control)
    return dict(busy=busy, killed=str(killed), after=Counter(after)['PONG'])


SANITIZER_MARKERS = ('ERROR: AddressSanitizer', 'ERROR: LeakSanitizer', 'runtime error:',
                     'WARNING: ThreadSanitizer', 'AddressSanitizer:DEADLYSIGNAL')


def sigterm_storm(a, knob):
    """SIGTERM while eight processes connect, PING and close: exit 0, the final shutdown
    report is the last log line, and no sanitizer report (the gate runs it on ASAN)."""
    label = f'sigterm-storm-{knob}'
    stop = mp.get_context('spawn').Event()
    with server(a, label, knob) as (control, proc):
        workers = Workers(churn_worker, [(a.port, stop) for _ in range(8)])
        try:
            time.sleep(3)
            assert all(worker.is_alive() for worker in workers.procs), 'churn ended early'
            proc.send_signal(signal.SIGTERM)
            proc.wait(120)
            time.sleep(.5)
        finally:
            stop.set()
            try:
                reports = workers.gather()
            finally:
                workers.close()
    assert all(r['completed'] > 0 for r in reports), ('churn did not run', reports)
    log = (a.output / label / 'server.log').read_text(errors='replace')
    found = [marker for marker in SANITIZER_MARKERS if marker in log]
    assert not found, ('sanitizer report', found)
    last = log.rstrip('\n').rsplit('\n', 1)[-1]
    assert last.startswith('shutdown_report '), ('shutdown report is not the last line', last[:200])
    return dict(exit=proc.returncode, churn=reports)


def tsan_log_check(a):
    """Every server log of a sanitizer run is free of reports."""
    found = {}
    for log in sorted(a.output.glob('*/server.log')):
        text = log.read_text(errors='replace')
        hits = [marker for marker in SANITIZER_MARKERS if marker in text]
        if hits:
            found[str(log)] = hits
    assert not found, found
    return 'clean'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--mode', choices=('1s', '2s'), default='1s')
    parser.add_argument('--net-io', choices=('uring', 'epoll'), default='uring')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--suite', default='core',
                        choices=('core', 'placement', 'lifecycle', 'controllers', 'busy',
                                 'sigterm', 'short'),
                        help='core: sequential, storms, parity, lifecycle, unix, tls, maxclients '
                             'storm, reset storm, mixed storm (both knobs); controllers: the '
                             'shipped balancers on; busy: fused busy script; sigterm: SIGTERM '
                             'during a connect storm; short: sanitizer subset (sequential, '
                             '256 storm, parity); placement / lifecycle: the two halves of core')
    parser.add_argument('--server-env', action='append', default=[],
                        help='NAME=VALUE for the server process (sanitizer options)')
    parser.add_argument('--only', default='', help='comma-separated case-name prefixes (diagnosis)')
    parser.add_argument('--launcher', default='',
                        help='comma-separated prefix for the server command (e.g. setarch,x86_64,-R)')
    a = parser.parse_args()
    assert len(cpus(a.cores)) >= 8, 'at least eight server CPUs required'
    assert 1 <= a.port < 65535
    a.binary = str(Path(a.binary).resolve())
    a.output = a.output.resolve()
    assert a.output.is_relative_to(Path('build').resolve()), 'scratch outside build root'
    a.output.mkdir(parents=True, exist_ok=True)
    a.controllers = a.suite == 'controllers'
    a.server_env = dict(item.split('=', 1) for item in a.server_env)
    a.launcher = [x for x in a.launcher.split(',') if x]
    results, errors = {}, []
    only = [x for x in a.only.split(',') if x]
    def run(name, fn):
        if only and not any(name.startswith(x) for x in only):
            return None
        try:
            result = fn()
            results[name] = dict(status='ok', result=result)
            print('ok', name, flush=True)
            return result
        except Exception:
            errors.append(name)
            results[name] = dict(status='FAIL', error=traceback.format_exc())
            print('FAIL', name, results[name]['error'], flush=True)
        finally:
            (a.output / 'results.json').write_text(json.dumps(results, indent=2, default=str) + '\n')
    if a.suite in ('busy', 'sigterm'):
        case = busy_script if a.suite == 'busy' else sigterm_storm
        for knob in (0, MARGIN):
            run(f'{a.suite}-{knob}', lambda: case(a, knob))
        assert not errors, errors
        return
    placement = a.suite in ('core', 'placement', 'controllers', 'short')
    rest = a.suite in ('core', 'lifecycle', 'controllers', 'short')
    if placement:
        run('sequential', lambda: sequential(a))
        if a.mode == '1s' and not a.controllers:
            run('sequential-reorder', lambda: sequential(a, ['--reorder', '1']))
        for n in [256] if a.suite == 'short' else [256, 1024]:
            run(f'storm-8x{n // 8}', lambda: storms(a, n, 'storm'))
        if a.suite != 'short':
            run('storm-single-256', lambda: storms(a, 256, 'single'))
    if rest:
        parity_results, refusals = {}, {}
        for knob in (0, MARGIN):
            parity_results[knob] = run(f'parity-{knob}', lambda: parity(a, knob))
            if a.suite == 'short':
                continue
            refusals[knob] = run(f'lifecycle-{knob}', lambda: lifecycle(a, knob))
            run(f'maxclients-storm-{knob}', lambda: maxclients_storm(a, knob))
            if a.suite in ('core', 'lifecycle'):
                run(f'tls-{knob}', lambda: tls_check(a, knob))
                run(f'reset-storm-{knob}', lambda: reset_storm(a, knob))
                run(f'mixed-storm-{knob}', lambda: mixed_storm(a, knob))
        if a.suite in ('core', 'lifecycle'):
            run('storm-single-256-unix', lambda: storms(a, 256, 'single', unix=True))
        run('reply-parity', lambda: require_equal(parity_results, 'deterministic replies'))
        if a.suite != 'short':
            run('protected-parity', lambda: require_equal(refusals, 'protected mode refusal'))
    if a.suite == 'short':
        run('sanitizer-logs', lambda: tsan_log_check(a))
    assert not errors, errors


def require_equal(values, label):
    assert values[0] is not None and values[MARGIN] is not None, label + ': missing arm'
    assert values[0] == values[MARGIN], label + ': arms differ'
    return 'identical'


if __name__ == '__main__':
    main()
