#!/usr/bin/env python3
"""Pass-cap fairness: continuously pending pipelines, equal service and bounded gaps.

Owns one loopback listener, stopped by PID. Gate modes: 1s reorder 0/1 and
2s reorder 0, each on uring/epoll. The forced cap covers two maximum-size
parser visits (32 frames fused, 64 split), exposing the fixed-prefix bias.
"""
import json
import selectors
import socket
import time
from _iofix import Listener, arguments, emit, encode, info


def run(args):
    cap = 64 if args.mode == '1s' else 128
    with Listener(args, 'server', extra=['--databases', '1', '--pass-requests', str(cap),
                                        '--reorder', str(args.reorder)]) as server:
        admin = server.connect()
        target = admin.cmd('DEBUG', 'IO-THREAD')
        # Keep accept-balance misses open: closing them would keep the least-
        # loaded IO unchanged. Concentrate the load on one proven IO so the
        # Python producer cannot leave an eight-core gate mostly uncapped.
        conns = []
        for _ in range(args.connections * 128):
            conn = server.connect()
            if conn.cmd('DEBUG', 'IO-THREAD') == target:
                conns.append(conn)
                if len(conns) == args.connections:
                    break
        assert len(conns) == args.connections, 'could not populate the target IO'
        owners = [target] * len(conns)
        groups = [list(range(len(conns)))]
        # Use a remote owner in fused mode too. This keeps the epoll control
        # independent of the separate single-worker, local-GET stall.
        for i in range(256):
            key_name = f'passrot:key:{i}'
            key_owner = admin.cmd('DEBUG', 'SHARDS', key_name)[0][1]
            if (key_owner == target) == args.local_owner:
                break
        else:
            raise AssertionError('could not find a key on the required owner')
        assert admin.cmd('SET', key_name, 'v') == b'OK'
        before = info(admin)
        request = encode('GET', key_name)
        response = b'$1\r\nv\r\n'
        selector = selectors.DefaultSelector()
        counts = [0] * len(conns)
        gaps = [0.0] * len(conns)
        buffers = [b''] * len(conns)
        pending = [b''] * len(conns)
        # All sockets receive a deep backlog before the observation starts.
        # It is replenished per reply throughout the timed window, not drained once.
        for i, conn in enumerate(conns):
            conn.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            conn.sock.sendall(request * args.depth)
            conn.sock.setblocking(False)
            selector.register(conn.sock, selectors.EVENT_READ, i)
        started = time.monotonic()
        last = [started] * len(conns)
        deadline = started + args.seconds + .25
        window = [0] * len(conns)
        window_total = 0
        window_target = len(conns) * (32 if args.mode == '1s' else 64) * 8
        window_peaks = []
        measuring = False
        try:
            while time.monotonic() < deadline:
                for key, events in selector.select(.05):
                    i, sock = key.data, key.fileobj
                    if events & selectors.EVENT_READ:
                        data = sock.recv(65536)
                        assert data, ('connection closed', i)
                        data = buffers[i] + data
                        n, tail = divmod(len(data), len(response))
                        assert data[:n * len(response)] == response * n, ('bad reply', i)
                        buffers[i] = data[-tail:] if tail else b''
                        if n:
                            now = time.monotonic()
                            gaps[i] = max(gaps[i], now - last[i])
                            last[i] = now
                            if now >= started + .25 and not measuring:
                                measuring = True
                                counts = [0] * len(conns)
                                gaps = [0.0] * len(conns)
                                last = [now] * len(conns)
                            if measuring:
                                counts[i] += n
                                window[i] += n
                                window_total += n
                            pending[i] += request * n
                    if pending[i]:
                        try:
                            sent = sock.send(pending[i])
                            pending[i] = pending[i][sent:]
                        except BlockingIOError:
                            pass
                    selector.modify(sock, selectors.EVENT_READ |
                                    (selectors.EVENT_WRITE if pending[i] else 0), i)
                if window_total >= window_target:
                    window_peaks.append(max(max(window[i] for i in group) /
                                            max(1, sum(window[i] for i in group) / len(group))
                                            for group in groups))
                    window = [0] * len(conns)
                    window_total = 0
        finally:
            selector.close()
        ended = time.monotonic()
        gaps = [max(gap, ended - prev) for gap, prev in zip(gaps, last)]
        # Stop producing first, then read counters on the independent observer.
        after = info(admin)
        counters = {}
        for key, value in after.items():
            if not key.startswith(b'pass_requests_thread_'):
                continue
            old = dict(item.split(b'=') for item in before.get(key, b'').split(b',') if b'=' in item)
            new = dict(item.split(b'=') for item in value.split(b',') if b'=' in item)
            counters[key.decode()] = {k.decode(): int(v) - int(old.get(k, 0))
                                      for k, v in new.items()
                                      if k in (b'passes', b'requests', b'capped', b'deferred')}
        result = dict(binary=args.binary, mode=args.mode, engine=args.net_io,
                      reorder=args.reorder, cap=cap, connections=len(conns), depth=args.depth,
                      target_io=target, key_owner=key_owner, owners=owners, owner_service_ratios=[
                          max(counts[i] for i in group) / max(1, min(counts[i] for i in group))
                          for group in groups],
                      seconds=ended-started-.25, window_peak=max(window_peaks, default=0),
                      windows=len(window_peaks), completed=counts, min_completed=min(counts),
                      max_completed=max(counts), service_ratio=max(counts)/max(1, min(counts)),
                      max_gap_ms=1000*max(gaps), per_connection_gap_ms=[1000*g for g in gaps],
                      counters=counters)
        (args.output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        emit(**{k: v for k, v in result.items() if k not in ('completed', 'per_connection_gap_ms', 'owners')})
        assert min(counts) >= 1000, 'not all connections received sustained service'
        if args.net_io == 'uring':
            observed = counters[f'pass_requests_thread_{target}']
            assert observed['capped'] >= 1000 and observed['deferred'] >= 10000, (
                'cap window never opened', observed)
            assert observed['capped'] >= .8 * observed['passes'], (
                'target IO did not stay capped', observed)
        else:
            assert not counters, 'epoll unexpectedly allocated a pass budget'
        assert len(window_peaks) >= 10, 'too few full fairness windows'
        assert result['window_peak'] <= 4.0, ('burst service monopolized a window', result['window_peak'])
        assert max(result['owner_service_ratios']) <= 2.0, (
            'unequal per-connection service on one IO', result['owner_service_ratios'])
        assert result['max_gap_ms'] <= 250, ('connection stalled', result['max_gap_ms'])
        emit(result='PASS passrot fairness')


if __name__ == '__main__':
    p = arguments(__doc__)
    p.add_argument('--connections', type=int, default=128)
    p.add_argument('--depth', type=int, default=128)
    p.add_argument('--seconds', type=float, default=3)
    p.add_argument('--local-owner', action='store_true',
                   help='diagnose the separate local-GET liveness issue (not a gate leg)')
    p.add_argument('--reorder', type=int, choices=(0, 1), default=0)
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    run(args)
