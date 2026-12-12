#!/usr/bin/env python3
"""recvstall live reproduction: io_uring multishot receive starvation after ENOBUFS.

Each connection sends its WHOLE pipeline (depth frames) in one go and then waits for every reply
before it sends the next pipeline, so once its bytes sit in the server's socket it sends nothing
more until it is answered. Many such connections per IO thread on a small provided-buffer ring
make every pass end most multishot requests with ENOBUFS. Before the fix the kernel served each
pass's batch of re-arms in submission order and one or two requests took the whole ring, so a
connection could lose the race on every pass for hundreds of milliseconds (receipts:
docs/net/recvstall/). The gate is per-connection starvation: a pipeline that takes longer than
--bound-ms while the OTHER connections complete at least --starve-factor x connections pipelines
(on average a whole pipeline each) is starved; a gated leg fails on any starved pipeline, on any
pipeline over --cap-ms, and when the trigger is absent (ENOBUFS terminations < --min-enobufs: the
leg would be vacuous). A pause that slows every connection at once is reported, not counted.

Legs (each boots its own server, LC_ALL=C, CPU-pinned, stopped by its PID):
  strict-mset32-ring16   strict engine, 32-key MSET (256 B values, ~8.9 KB frames), ring 16  [gate]
  strict-mset32-auto     strict engine, same load, default ring (auto 64 x 4 KiB)          [gate]
  default-set9k-ring16   default engine, single-key SET with ~8.9 KB values, ring 16        [gate]
  default-set9k-auto     default engine, same load, default ring                            [gate]
  default-mset32-ring16  default engine, 32-key MSET, ring 16                       [gate: cap]
  default-mset32-auto    default engine, 32-key MSET, default ring                  [gate: cap]
  default-mset32-epoll   default engine, 32-key MSET, --net-io epoll                [gate: cap]
  default-mset32-at0     default engine, 32-key MSET, --atomic 0, default ring      [gate: cap]
  default-mset32-at0-epoll  default engine, 32-key MSET, --atomic 0, epoll          [gate: cap]
  strict-mset32-blmove   strict engine (lean), 32-key MSET bursts on a 64-credit window (--shards 4) and
                         resumed BLMOVE wake rounds beside them                     [gate: cap + move]
The default engine's MSET legs (bugs9) are gated on the default stall the recvstall receipts found
independent of the receive path: frames refused for capacity (a full atomic window at --atomic 1,
full owner inboxes at --atomic 0) were retried after each pass's fresh frames took the capacity,
and a connection could wait up to 10 s (docs/fix/bugs9). Their gate ("cap"): no pipeline over
--cap-ms (2 s) and every key read back exactly; per-connection starvation is reported. Their
trigger witness: on images that report it, io_capacity_waits (frames refused by a full window or
full owner inboxes) must move, else the leg is vacuous; atomic_window_stalls is reported.
The strict-mset32-blmove leg (INT10A) is the burst form of blockwake f8 for the lean strict engine,
whose own STRICT7STARVE waiver covered only frames with an origin client: its resumed blocking moves
had none. MSET bursts from --blmove-conns connections (lean: at most two groups per connection) keep
the 64-credit window above its limit with full-window waivers, and a mover thread runs f8 rounds
(BLMOVE on an empty list, wait until it is blocked, LPUSH, time the resumed move; src and dst on two
shards so the move is an atomic group). Gate ("move"): the cap gate above, plus every round's wake
under --move-bound-ms with the pushed element, no round starved past 2 s, and at least
--move-min-rounds rounds; the window must have refused (atomic_window_stalls), else vacuous.
Run the driver itself pinned to client CPUs, e.g. taskset -c 80-81 python3 tests/recvstall_live.py ...
"""
import argparse
import json
import os
from pathlib import Path
import selectors
import signal
import socket
import subprocess
import sys
import threading
import time

# name: (server flags, op, gate, small ring). gate True: starvation + cap (receive legs);
# 'cap': no pipeline over --cap-ms + read-back (bugs9 default MSET legs).
LEGS = {
    'strict-mset32-ring16': (['--strict-order', '1', '--atomic', '1', '--uring-recv-ring', '16'], 'mset', True, True),
    'strict-mset32-auto': (['--strict-order', '1', '--atomic', '1'], 'mset', True, False),
    'default-set9k-ring16': (['--strict-order', '0', '--atomic', '1', '--uring-recv-ring', '16'], 'set', True, True),
    'default-set9k-auto': (['--strict-order', '0', '--atomic', '1'], 'set', True, False),
    'default-mset32-ring16': (['--strict-order', '0', '--atomic', '1', '--uring-recv-ring', '16'], 'mset', 'cap', True),
    'default-mset32-auto': (['--strict-order', '0', '--atomic', '1'], 'mset', 'cap', False),
    'default-mset32-epoll': (['--strict-order', '0', '--atomic', '1', '--net-io', 'epoll'], 'mset', 'cap', False),
    'default-mset32-at0': (['--strict-order', '0', '--atomic', '0'], 'mset', 'cap', False),
    'default-mset32-at0-epoll': (['--strict-order', '0', '--atomic', '0', '--net-io', 'epoll'], 'mset', 'cap', False),
    # INT10A: the lean strict engine's resumed blocking moves under a window its MSET groups hold
    # above the limit (gate 'move': cap + mover rounds). --shards 4: a 64-credit window.
    'strict-mset32-blmove': (['--strict-order', '1', '--atomic', '1', '--shards', '4',
                              '--enable-debug-command', 'yes'], 'mset', 'move', False),
}
BASE = ['--bind', '127.0.0.1', '--thread-mode', '1s', '--read-local', '0', '--reorder', '0',
        '--wb-policy', '2', '--wb-small-pipe', '64', '--wb-complete-visits', '3', '--shards', '-1',
        '--net-io', 'uring', '--flip-auto', '0', '--tcp-backlog', '4096', '--save', '',
        '--appendonly', 'no', '--tls-port', '0', '--maxmemory', '0', '--maxmemory-policy', 'noeviction',
        '--protected-mode', 'no', '--databases', '1']


def resp(*parts):
    out = [b'*%d\r\n' % len(parts)]
    for p in parts:
        p = p if isinstance(p, bytes) else str(p).encode()
        out.append(b'$%d\r\n%s\r\n' % (len(p), p))
    return b''.join(out)


def call(port, *parts, timeout=5.0):
    with socket.create_connection(('127.0.0.1', port), timeout=timeout) as s:
        s.sendall(resp(*parts))
        data = b''
        while True:
            chunk = s.recv(1 << 16)
            if not chunk:
                break
            data += chunk
            if data.startswith((b'+', b'-', b':')) and data.endswith(b'\r\n'):
                break
            if data.startswith(b'$'):
                head, _, rest = data.partition(b'\r\n')
                if len(rest) >= int(head[1:]) + 2:
                    break
        return data


def info(port):
    raw = call(port, 'INFO', 'all', timeout=10).decode(errors='replace')
    fields = {}
    for line in raw.split('\r\n'):
        if ':' in line and not line.startswith('#'):
            k, _, v = line.partition(':')
            fields[k] = v
    return fields


def value_of(key, size):
    """Deterministic key-derived value, so a misplaced or reordered byte range shows on read-back."""
    unit = key + b'.'
    return (unit * (size // len(unit) + 1))[:size]


def frame_keys(op, cid, n, keys, value):
    if op == 'set':
        return [(b'k:%d:%d' % (cid, n), keys * (value + 22))]
    return [(b'k:%d:%d:%d' % (cid, n, i), value) for i in range(keys)]


def frame(op, cid, n, keys, value):
    pairs = frame_keys(op, cid, n, keys, value)
    parts = [b'SET' if op == 'set' else b'MSET']
    for k, size in pairs:
        parts += [k, value_of(k, size)]
    return resp(*parts)


def read_reply(f):
    line = f.readline()
    if not line.endswith(b'\r\n'):
        raise EOFError('short reply')
    kind, body = line[:1], line[1:-2]
    if kind == b'$':
        n = int(body)
        return None if n < 0 else f.read(n + 2)[:-2]
    if kind == b'*':
        return [read_reply(f) for _ in range(int(body))]
    if kind == b'-':
        raise RuntimeError(body.decode(errors='replace'))
    return body


def verify(port, op, conns, depth, keys, value, completed):
    """Read back every key of every connection that completed a pipeline; count wrong or missing values."""
    checked = wrong = 0
    with socket.create_connection(('127.0.0.1', port), timeout=30) as s:
        f = s.makefile('rb')
        for cid in range(conns):
            if not completed[cid]:
                continue
            pairs = [kv for n in range(depth) for kv in frame_keys(op, cid, n, keys, value)]
            for i in range(0, len(pairs), 256):
                chunk = pairs[i:i + 256]
                s.sendall(resp(b'MGET', *[k for k, _ in chunk]))
                got = read_reply(f)
                for (k, size), v in zip(chunk, got):
                    checked += 1
                    wrong += v != value_of(k, size)
    return {'keys_checked': checked, 'wrong_or_missing': wrong}


class Resp:
    """One persistent RESP connection (the mover thread's probe and feeder)."""

    def __init__(self, port, timeout=10.0):
        self.s = socket.create_connection(('127.0.0.1', port), timeout=timeout)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.f = self.s.makefile('rb')

    def send(self, *parts):
        self.s.sendall(resp(*parts))

    def cmd(self, *parts):
        self.send(*parts)
        return read_reply(self.f)

    def close(self):
        self.s.close()


def mover_keys(port):
    """src and dst on two different shards (DEBUG SHARDS), so the move is an atomic group."""
    c = Resp(port)
    try:
        names = [b'bm:%d' % i for i in range(64)]
        rows = c.cmd(b'DEBUG', b'SHARDS', *names)
        first = rows[0]
        for name, row in zip(names[1:], rows[1:]):
            if row[0] != first[0]:
                return names[0], name
        raise RuntimeError('no two keys on different shards: %r' % rows[:4])
    finally:
        c.close()


def mover(port, src, dst, bound_ms, stop, out):
    """f8 rounds beside the burst: BLMOVE src dst on an empty list, wait until it is blocked, LPUSH,
    time the resumed move. A move not woken within 2 s is starved (the round loop ends there)."""
    rounds, starved, errors = [], None, []
    probe = feeder = None
    try:
        probe, feeder = Resp(port), Resp(port)
        r = 0
        while not stop.is_set():
            feeder.cmd(b'DEL', src, dst)
            probe.send(b'BLMOVE', src, dst, b'LEFT', b'RIGHT', b'0')
            deadline = time.monotonic() + 2.0
            while True:
                fields = dict(l.split(':', 1) for l in feeder.cmd(b'INFO', b'clients').decode().split('\r\n')
                              if ':' in l)
                if int(fields.get('blocked_clients', 0)) >= 1:
                    break
                if time.monotonic() > deadline:
                    raise RuntimeError('round %d: BLMOVE never blocked' % r)
                time.sleep(0.0005)
            element = b'e%d' % r
            t0 = time.monotonic()
            feeder.cmd(b'LPUSH', src, element)
            probe.s.settimeout(2.0)
            try:
                reply = read_reply(probe.f)
            except (TimeoutError, socket.timeout):
                starved = {'round': r, 'waited_ms': round((time.monotonic() - t0) * 1e3, 1)}
                break
            ms = (time.monotonic() - t0) * 1e3
            rounds.append({'round': r, 'ms': round(ms, 2), 'ok': reply == element})
            r += 1
            time.sleep(0.005)
    except Exception as error:
        errors.append(repr(error))
    finally:
        if starved is not None and probe is not None:
            stop.wait()  # the burst is over: does the starved move complete now?
            try:  # raw recv: a buffered reader is unusable after its timeout
                probe.s.settimeout(10.0)
                late = probe.s.recv(65536)
                starved['late_reply'] = repr(late)
            except Exception as error:
                starved['late_reply'] = 'none: %r' % error
        for c in (probe, feeder):
            if c is not None:
                c.close()
    wake = sorted(x['ms'] for x in rounds)
    out.update(rounds=len(rounds), starved=starved, errors=errors,
               wrong=[x for x in rounds if not x['ok']][:4],
               over_bound=[x for x in rounds if x['ms'] >= bound_ms][:8],
               n_over_bound=sum(x['ms'] >= bound_ms for x in rounds),
               median_ms=wake[len(wake) // 2] if wake else None, max_ms=wake[-1] if wake else None,
               ge_20ms=sum(x >= 20 for x in wake))


def burst(port, op, conns, depth, keys, value, duration, bound_ms, starve_factor):
    """Closed whole-pipeline loop. Returns latency summary, over-bound and starved pipelines."""
    sel = selectors.DefaultSelector()
    cs = []
    for cid in range(conns):
        s = socket.create_connection(('127.0.0.1', port), timeout=5)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.setblocking(False)
        pipe = b''.join(frame(op, cid, n, keys, value) for n in range(depth))
        c = {'id': cid, 's': s, 'pipe': pipe, 'out': memoryview(pipe), 'got': 0, 'tail': b''}
        cs.append(c)
        sel.register(s, selectors.EVENT_READ | selectors.EVENT_WRITE, c)
    start = time.monotonic()
    for c in cs:
        c['start'] = c['last'] = start
        c['stalled'] = False
    lat, stalls, errors, done = [], [], [], []  # done: (completion time, connection)
    slow = []  # (start, end, connection, replies) of pipelines over the bound
    now = start
    while now - start < duration and not errors:
        for key, ev in sel.select(timeout=0.05):
            c = key.data
            if ev & selectors.EVENT_WRITE and len(c['out']):
                try:
                    c['out'] = c['out'][c['s'].send(c['out']):]
                except BlockingIOError:
                    pass
                if not len(c['out']):
                    sel.modify(c['s'], selectors.EVENT_READ, c)
            if ev & selectors.EVENT_READ:
                try:
                    data = c['s'].recv(1 << 16)
                except BlockingIOError:
                    continue
                if not data:
                    errors.append('connection %d closed by the server' % c['id'])
                    break
                buf = c['tail'] + data
                ends = buf.count(b'\r\n')
                if ends:
                    if buf.count(b'+OK\r\n') != ends:
                        errors.append('connection %d unexpected reply %r' % (c['id'], buf[:120]))
                        break
                    c['got'] += ends
                    c['tail'] = buf[buf.rfind(b'\r\n') + 2:]
                    c['last'] = time.monotonic()
                else:
                    c['tail'] = buf
                if c['got'] >= depth:
                    t = time.monotonic()
                    lat.append(t - c['start'])
                    done.append((t, c['id']))
                    if t - c['start'] > bound_ms / 1e3:
                        slow.append((c['start'], t, c['id'], depth))
                    c.update(got=0, out=memoryview(c['pipe']), start=t, last=t, stalled=False)
                    sel.modify(c['s'], selectors.EVENT_READ | selectors.EVENT_WRITE, c)
        now = time.monotonic()
        for c in cs:
            if not c['stalled'] and now - c['start'] > bound_ms / 1e3:
                c['stalled'] = True
                stalls.append({'connection': c['id'], 'at_s': round(now - start, 3),
                               'sent': len(c['pipe']) - len(c['out']), 'pipeline_bytes': len(c['pipe']),
                               'replies': c['got']})
    open_ms = max((now - c['start']) * 1e3 for c in cs)
    for c in cs:
        if now - c['start'] > bound_ms / 1e3:
            slow.append((c['start'], now, c['id'], c['got']))
    starved = []
    for begin, end, cid, replies in slow:
        others = sum(1 for t, who in done if who != cid and begin < t <= end)
        if others >= starve_factor * conns:
            starved.append({'connection': cid, 'start_s': round(begin - start, 3), 'wait_ms': round((end - begin) * 1e3, 1),
                            'replies_at_end': replies, 'other_pipelines_meanwhile': others})
    completed = [False] * conns
    for _, who in done:
        completed[who] = True
    for c in cs:
        c['s'].close()
    lat.sort()
    q = lambda p: round(lat[min(len(lat) - 1, int(p * len(lat)))] * 1e3, 2) if lat else None
    return {'pipelines': len(lat), 'frame_bytes': len(cs[0]['pipe']) // depth,
            'p50_ms': q(.5), 'p99_ms': q(.99), 'p999_ms': q(.999),
            'max_ms': round(lat[-1] * 1e3, 2) if lat else None, 'open_at_end_max_ms': round(open_ms, 1),
            'pipelines_over_bound': len(slow), 'first_stalls': stalls[:8], 'starved': len(starved),
            'first_starved': starved[:8], 'errors': errors, 'completed': completed}


def run_leg(a, name):
    flags, op, gate, small = LEGS[name]
    out = a.output / name
    out.mkdir(parents=True, exist_ok=False)
    (out / 'data').mkdir()
    argv = ['taskset', '-c', a.cores, str(a.binary), '--port', str(a.port), '--dir', str(out / 'data')]
    argv += BASE + flags
    (out / 'argv.json').write_text(json.dumps(argv))
    log = (out / 'server.log').open('w')
    proc = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT, env={**os.environ, 'LC_ALL': 'C'})
    (out / 'server.pid').write_text(str(proc.pid))
    conns = a.blmove_conns if gate == 'move' else a.conns
    result = {'leg': name, 'gate': gate, 'binary': str(a.binary), 'cores': a.cores, 'op': op,
              'connections': conns, 'depth': a.depth, 'duration_s': a.duration, 'bound_ms': a.bound_ms}
    try:
        deadline = time.monotonic() + 30
        while True:
            if proc.poll() is not None:
                raise RuntimeError('server exited at boot')
            try:
                if call(a.port, 'PING', timeout=0.5) == b'+PONG\r\n':
                    break
            except OSError:
                pass
            if time.monotonic() > deadline:
                raise RuntimeError('boot timeout')
            time.sleep(0.05)
        before = info(a.port)
        moves, stop, thread = {}, threading.Event(), None
        if gate == 'move':
            src, dst = mover_keys(a.port)
            result['mover_keys'] = [src.decode(), dst.decode()]
            thread = threading.Thread(target=mover, args=(a.port, src, dst, a.move_bound_ms, stop, moves),
                                      daemon=True)
            thread.start()
        try:
            result['load'] = burst(a.port, op, conns, a.depth, 32, 256, a.duration, a.bound_ms, a.starve_factor)
        finally:
            stop.set()
            if thread is not None:
                thread.join(30)
        if thread is not None:
            result['moves'] = moves
        after = info(a.port)
        result['integrity'] = verify(a.port, op, conns, a.depth, 32, 256, result['load'].pop('completed'))
        counters = {k[len('net_io_recv_multishot_'):]: int(after[k]) - int(before.get(k, 0))
                    for k in after if k.startswith('net_io_recv_multishot_') and after[k].isdigit()}
        result['multishot'] = counters
        # bugs9 capacity witnesses (io_capacity_waits / atomic_window_over exist on fixed images only)
        result['capacity'] = {k: int(after[k]) - int(before.get(k, 0)) for k in
                              ('atomic_window_stalls', 'atomic_window_over', 'io_capacity_waits') if k in after}
        result['server_alive'] = proc.poll() is None
        load = result['load']
        failures = []
        if load['errors']:
            failures += load['errors']
        if not result['server_alive']:
            failures.append('server died')
        if result['integrity']['wrong_or_missing'] or not result['integrity']['keys_checked']:
            failures.append('integrity: %(wrong_or_missing)d of %(keys_checked)d keys wrong or missing' % result['integrity'])
        epoll = '--net-io' in flags and flags[flags.index('--net-io') + 1] == 'epoll'
        if small and not epoll and counters.get('enobufs', 0) < a.min_enobufs:
            failures.append('trigger absent: %d ENOBUFS terminations < %d' % (counters.get('enobufs', 0), a.min_enobufs))
        if gate == 'cap':
            # Vacuity guard on images that count capacity refusals (window-full joins and full
            # owner inboxes); older images (the negative-control) report atomic_window_stalls only.
            cap = result['capacity']
            if 'io_capacity_waits' in cap and cap['io_capacity_waits'] < 1:
                failures.append('trigger absent: no capacity refusal (%s)' % cap)
        if gate == 'move':
            mv = result.get('moves') or {}
            if result['capacity'].get('atomic_window_stalls', 0) < 1:
                failures.append('trigger absent: the window never refused (%s)' % result['capacity'])
            if mv.get('errors'):
                failures += ['mover: ' + e for e in mv['errors']]
            if mv.get('starved'):
                failures.append('mover: resumed BLMOVE starved: %s' % mv['starved'])
            if mv.get('wrong'):
                failures.append('mover: wrong element %s' % mv['wrong'])
            if mv.get('n_over_bound'):
                failures.append('mover: %d wake(s) >= %d ms (max %s ms)' % (mv['n_over_bound'], a.move_bound_ms,
                                                                           mv.get('max_ms')))
            if not mv.get('starved') and mv.get('rounds', 0) < a.move_min_rounds:
                failures.append('mover: only %s rounds < %d' % (mv.get('rounds'), a.move_min_rounds))
        if load['starved'] and gate is True:
            failures.append('starvation: %d pipeline(s) over %d ms while the other connections completed >= %.1f x %d '
                            'pipelines (max %s ms)' % (load['starved'], a.bound_ms, a.starve_factor, a.conns, load['max_ms']))
        if (load['max_ms'] or 0) > a.cap_ms or load['open_at_end_max_ms'] > a.cap_ms:
            failures.append('bounded latency: max %s ms, open at end %s ms > cap %d ms' % (
                load['max_ms'], load['open_at_end_max_ms'], a.cap_ms))
        if not load['pipelines']:
            failures.append('no pipeline completed')
        result['failures'] = failures
        result['status'] = 'PASS' if not failures else ('FAIL' if gate else 'INFO-FAIL')
        if gate in ('cap', 'move') and load['starved']:
            result['starvation_report'] = '%d pipeline(s) over %d ms while the others completed >= %.1f x %d (reported)' % (
                load['starved'], a.bound_ms, a.starve_factor, a.conns)
    except Exception as error:  # boot or protocol failure is a failure of the leg
        result.update(status='FAIL', failures=[repr(error)])
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        log.close()
        result['exit_code'] = proc.returncode
    (out / 'result.json').write_text(json.dumps(result, indent=1))
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='64-65', help='server CPUs (two IO threads by default)')
    p.add_argument('--port', type=int, default=22600)
    p.add_argument('--legs', action='append', choices=sorted(LEGS))
    p.add_argument('--conns', type=int, default=64)
    p.add_argument('--depth', type=int, default=32)
    p.add_argument('--duration', type=float, default=10.0)
    p.add_argument('--bound-ms', type=float, default=250.0)
    p.add_argument('--starve-factor', type=float, default=1.0)
    p.add_argument('--cap-ms', type=float, default=2000.0)
    p.add_argument('--min-enobufs', type=int, default=1000)
    p.add_argument('--blmove-conns', type=int, default=96,
                   help='strict-mset32-blmove: MSET burst connections (window 64: above it, below twice it)')
    p.add_argument("--move-bound-ms", type=float, default=100.0, help="strict-mset32-blmove: wake bound per round")
    p.add_argument('--move-min-rounds', type=int, default=20, help='strict-mset32-blmove: rounds required')
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    legs = a.legs or list(LEGS)
    results = [run_leg(a, leg) for leg in legs]
    summary = {'binary': str(a.binary), 'legs': {r['leg']: {'status': r['status'], 'failures': r.get('failures'),
               'max_ms': (r.get('load') or {}).get('max_ms'), 'p999_ms': (r.get('load') or {}).get('p999_ms'),
               'over_bound': (r.get('load') or {}).get('pipelines_over_bound'), 'starved': (r.get('load') or {}).get('starved'),
               'pipelines': (r.get('load') or {}).get('pipelines'),
               'enobufs': (r.get('multishot') or {}).get('enobufs'), 'arms': (r.get('multishot') or {}).get('arms'),
               'moves': {k: (r.get('moves') or {}).get(k) for k in ('rounds', 'median_ms', 'max_ms', 'n_over_bound',
                                                                    'starved')} if r.get('moves') else None}
               for r in results}}
    (a.output / 'summary.json').write_text(json.dumps(summary, indent=1))
    for leg, s in summary['legs'].items():
        print('%-22s %-9s max %s ms p99.9 %s ms over %s starved %s pipelines %s enobufs %s arms %s %s%s' % (
            leg, s['status'], s['max_ms'], s['p999_ms'], s['over_bound'], s['starved'], s['pipelines'], s['enobufs'], s['arms'],
            '; '.join(s['failures'] or []), (' moves %s' % json.dumps(s['moves'])) if s['moves'] else ''), flush=True)
    sys.exit(0 if all(r['status'] in ('PASS', 'INFO-FAIL') for r in results) else 1)


if __name__ == '__main__':
    main()
