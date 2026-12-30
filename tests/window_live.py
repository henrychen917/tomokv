#!/usr/bin/env python3
"""How much multi-key work may be open (src/core/atomic_admission.h, docs/design/multi-key-commands.md#how-much-may-be-open).

A worker lets in one batch of groups, and more only as the server has found it to pay. So with a low limit a
group that hangs behind a long command would keep every other group of its worker out. The first part holds
one: a script runs for a second and a half on worker X, one connection waits for it with an MSET, and other
connections of the same worker send MSETs that have nothing to do with X. Each of them has to be answered soon.
The second part sends more batches at once than workers: the limit has to be tried, everything is answered, and
the trying ends with the load. On fresh boots, reads alone must fill the window, and reads
must still proceed while a save or FLUSH keeps groups out."""
import argparse
from contextlib import ExitStack
import select
from pathlib import Path
import sys
import threading
import time
import traceback

from authfix import Run, Server
from step_sleep import SPIN, connect_off, owned_keys
from versions_kept import frame, stat, wait


def rows(client, name):
    text = client.cmd('INFO', 'stats').decode()
    return [dict(kv.split('=') for kv in line.split(':', 1)[1].split(','))
            for line in text.split('\r\n') if line.startswith(name)]


def window(client, home):
    return {k: int(v) for k, v in rows(client, f'multikey_window_thread_{home}:')[0].items()}


def empty(client):
    return all(int(r['open_groups']) == int(r['open_reads']) == 0
               for r in rows(client, 'multikey_window_thread_'))


def beside_barrier(run, label, server, action):
    """Keep one blind MSET undecided. SAVE waits for its decision, FLUSH for its claim.
    On an otherwise empty worker a second MSET has to join the line, a new reader must
    pass it and a second reader must get a patience turn with both groups still held."""
    with ExitStack() as stack:
        ctl = stack.enter_context(server.client())
        home = ctl.cmd('DEBUG', 'IO-THREAD')
        where = sorted({who for _, who in ctl.cmd('DEBUG', 'SHARDS', *[f'k{i}' for i in range(400)])})
        assert len(where) >= 3
        others = [w for w in where if w != home]

        def on(worker):
            c = connect_off(server, -1, [w for w in where if w != worker])
            return stack.enter_context(c)

        holder, fence = on(others[0]), on(others[1])
        barred, first, second, last = [on(home) for _ in range(4)]
        x, a, u = owned_keys(ctl, home, 3)
        y, b, v = owned_keys(ctl, others[0], 3)
        read = frame('MGET', a, b)
        # Set the first measured round trip before refusing anyone. The held
        # read below outlasts two such trips. A fresh server starts with limit 1.
        assert ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 250000) == b'OK'
        assert first.cmd('MGET', a, b) == [None, None]
        assert ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0) == b'OK'
        start = window(ctl, home)
        assert start['limit_keys'] == 1 and start['took_us'] > 0, start
        assert ctl.cmd('DEBUG', 'ATOMIC-COMMIT-HOLD', 1) == b'OK'
        try:
            holder.sock.sendall(frame('MSET', x, 1, y, 1))
            assert wait(lambda: stat(ctl, 'atomic_pending_entries')[0] >= 2, 2), 'no blind group'
            fence.sock.sendall(frame(action))
            if action == 'SAVE':
                assert wait(lambda: stat(ctl, 'snapshot_cuts_waited')[0] > 0, 2), 'save did not wait'
            else:
                assert wait(lambda: stat(ctl, 'atomic_inflight')[0] == 2, 2), 'no FLUSH beside MSET'
            joins, = stat(ctl, 'io_capacity_waits')
            barred.sock.sendall(frame('MSET', u, 1, v, 1))
            assert wait(lambda: stat(ctl, 'io_capacity_waits')[0] > joins, 2), 'no barred group'
            # No preceding work on this IO, no full owner inbox, and no refusal for room.
            held = window(ctl, home)
            assert held['open_groups'] == held['open_reads'] == 0 and held['stalls'] == start['stalls'], held
            assert ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 2000000) == b'OK'
            # The first refusal lets the search look at more than its limit. The second visit fills
            # that, or waits before it. Either way only patience can admit the survivor.
            depth = 8
            first.sock.sendall(read * depth)
            assert wait(lambda: window(ctl, home)['open_reads'] == depth, 1), 'new read waited for a group'
            second.sock.sendall(read * depth)
            assert wait(lambda: stat(ctl, 'io_capacity_waits')[0] >= joins + 2, 1), 'the second visit was not refused'
            time.sleep(.05)
            held = window(ctl, home)
            assert ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0) == b'OK'
            last.sock.sendall(read)
            assert wait(lambda: window(ctl, home)['stalls'] > held['stalls'], 1), 'survivor not refused'
            assert stat(ctl, 'io_capacity_waits')[0] >= joins + 3, 'survivor never joined the line'
            assert last.read() == [None, None]
            after = window(ctl, home)
            assert after['hung'] > held['hung'] and after['open_reads'] == held['open_reads'] and not after['open_groups'], after
            assert not select.select([first.sock, fence.sock, barred.sock, holder.sock], [], [], 0)[0]
            for c in (first, second):
                assert [c.read() for _ in range(depth)] == [[None, None]] * depth
        finally:
            assert ctl.cmd('DEBUG', 'ATOMIC-COMMIT-HOLD', 0) == b'OK'
            assert ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0) == b'OK'
        assert holder.read() == fence.read() == barred.read() == b'OK'
        assert last.cmd('MGET', u, v) == [b'1', b'1']
        run.check(f'{label} {action}: new and queued reads passed a barred group',
                  wait(lambda: empty(ctl), 3), True)


def only_reads(run, label, server):
    """A full line of real reads, including an atomic-off boot. No group can wake the climb."""
    with ExitStack() as stack:
        ctl = stack.enter_context(server.client())
        home = ctl.cmd('DEBUG', 'IO-THREAD')
        where = sorted({w for _, w in ctl.cmd('DEBUG', 'SHARDS', *[f'k{i}' for i in range(400)])})
        others = [w for w in where if w != home]
        clients = [stack.enter_context(connect_off(server, -1, others)) for _ in range(8)]
        keys = owned_keys(ctl, home, 4) + owned_keys(ctl, others[0], 4)
        # EXISTS also takes the scatter path on read-local boots.
        wire = frame('EXISTS', *keys) * 8
        victim = stack.enter_context(connect_off(server, -1, others))
        victim_id = victim.cmd('CLIENT', 'ID')
        groups = stat(ctl, 'atomic_groups')
        # Give patience a real sample. CLIENT KILL fans out to all workers, so
        # run it here, away from the IO occupied by the synchronous SAVE above.
        assert ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 250000) == b'OK'
        assert ctl.cmd('EXISTS', *keys) == 0
        before = window(ctl, home)
        joins, = stat(ctl, 'io_capacity_waits')
        assert ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 1500000) == b'OK'
        clients[0].sock.sendall(wire)
        assert wait(lambda: window(ctl, home)['open_reads'] == 8, 1), 'read visit did not open whole'
        # The first refusal lets the search look at more than its limit. That gets filled as well.
        for c in clients[1:6]:
            c.sock.sendall(wire)
        assert wait(lambda: window(ctl, home)['open_reads'] > 8, .3), 'the search did not look ahead'
        assert wait(lambda: stat(ctl, 'io_capacity_waits')[0] >= joins + 5, .3), 'somebody is not in the line'
        joins, = stat(ctl, 'io_capacity_waits')
        assert ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0) == b'OK'
        victim.sock.sendall(frame('EXISTS', *keys))
        assert wait(lambda: stat(ctl, 'io_capacity_waits')[0] > joins, 1), 'victim never joined the line'
        assert ctl.cmd('CLIENT', 'KILL', 'ID', victim_id) == 1, 'victim did not die'
        assert victim.sock.recv(1) == b'' and window(ctl, home)['hung'] == before['hung']
        for c in clients[6:]:
            c.sock.sendall(wire)
        assert wait(lambda: window(ctl, home)['stalls'] > before['stalls'] + 1, 2), 'no refusal'
        for c in clients:
            assert [c.read() for _ in range(8)] == [0] * 8
        assert stat(ctl, 'atomic_groups') == groups and not stat(ctl, 'atomic_inflight')[0]
        assert wait(lambda: empty(ctl), 3)
        search = rows(ctl, 'multikey_window:')[0]
        assert int(search['trying']) or int(search['search_us']), 'no search'
        run.check(label + ' reads alone used the shared window', window(ctl, home)['open_reads'], 0)


def one_hangs(run, label, server):
    with server.client() as ctl:
        ctl.sock.settimeout(30)
        workers = sorted({who for _shard, who in ctl.cmd('DEBUG', 'SHARDS', *[f'k{i}' for i in range(400)])})
        if len(workers) < 3:
            run.check(f'{label} one hangs: three workers', len(workers), lambda n: n >= 3)
            return
        busy, *others = workers
        (hot, stuck), clean, clean2 = owned_keys(ctl, busy, 2), owned_keys(ctl, others[0], 40), owned_keys(ctl, others[1], 40)
        started = time.monotonic()
        ctl.cmd('EVAL', SPIN, 1, hot, 10_000_000)
        loops = int(1.5 / max(time.monotonic() - started, 1e-4) * 10_000_000)
        # All on one worker that neither runs the script nor owns the clean keys, if there are four.
        home = others[2] if len(others) > 2 else others[1]
        clients = [connect_off(server, busy, [w for w in others if w != home]) for _ in range(6)]
        script = connect_off(server, busy, [])
        try:
            script.sock.sendall(frame('EVAL', SPIN, 1, hot, loops))
            time.sleep(.1)
            clients[0].sock.sendall(frame('MSET', stuck, 1, clean[0], 1))
            time.sleep(.02)
            begin, slow, n = time.monotonic(), [], 0
            while time.monotonic() - begin < 1:
                for i, c in enumerate(clients[1:]):  # five at once on the worker whose first group hangs
                    c.sock.sendall(frame('MSET', clean[1 + i], n, clean2[1 + i], n))
                at = time.monotonic()
                for c in clients[1:]:
                    c.read()
                slow.append(time.monotonic() - at)
                n += 1
            script.read()
            clients[0].read()
            slow.sort()
            run.check(f'{label} one hangs: the others are answered (rounds of five in a second)', n, lambda x: x >= 100)
            run.check(f'{label} one hangs: none of them waits long (ms: middle, longest)',
                      [round(1000 * slow[len(slow) // 2], 1), round(1000 * slow[-1], 1)], lambda v: v[0] < 5 and v[1] < 100)
        finally:
            for c in clients + [script]:
                c.__exit__(None, None, None)


def is_tried(run, label, server, seconds):
    failed, done = [], [0]
    stop = time.monotonic() + seconds

    def client(seed):
        try:
            with server.client() as c:
                c.sock.settimeout(30)
                n = 0
                while time.monotonic() < stop:
                    batch = [('MSET', *sum(([f'w{seed}:{(n + i + j) % 50}', n] for j in range(8)), [])) if i % 2 == 0
                             else ('MGET', *[f'w{seed}:{(n + i + j) % 50}' for j in range(8)]) for i in range(16)]
                    c.sock.sendall(b''.join(frame(*x) for x in batch))
                    for _ in batch:
                        c.read()
                    n += 1
                    done[0] += len(batch)
        except Exception as error:
            failed.append(f'{seed}: {error!r}')

    with server.client() as ctl:
        stalls, = stat(ctl, 'atomic_window_stalls')
        start = rows(ctl, 'multikey_window:')[0]
        threads = [threading.Thread(target=client, args=(i,)) for i in range(24)]
        for t in threads:
            t.start()
        seen = []
        while any(t.is_alive() for t in threads):
            seen.append(rows(ctl, 'multikey_window:')[0])
            time.sleep(.1)
        for t in threads:
            t.join()
        run.check(f'{label} many batches: every command is answered', [failed, done[0] > 1000], [[], True])
        run.check(f'{label} many batches: nothing is left open',
                  wait(lambda: empty(ctl), 5), True)
        if stat(ctl, 'atomic_window_stalls')[0] == stalls:
            return False  # no contention on this placement, try a fresh boot

        def quiet():
            ctl.cmd('MSET', 'x', 1, 'y', 1)  # a turn ends when a worker comes along
            return rows(ctl, 'multikey_window:')[0]['trying'] == '0'
        run.check(f'{label} many batches: the trying ends with the load', wait(quiet, 10), True)
        end = rows(ctl, 'multikey_window:')[0]
        # A whole search can fit between two INFO samples. Require a completed
        # search on this boot and either a visible probe or a recorded step.
        tried = (int(end['search_us']) > int(start['search_us']) and
                 (any(r['limit_keys'] != start['limit_keys'] for r in seen + [end]) or
                  any(end[k] != start[k] for k in ('raised', 'lowered'))))
        run.check(f'{label} many batches: two limits are tried by turns', tried, True)
        return True


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--seconds', type=float, default=2)
    p.add_argument('--legs', default='uring-0-16-0,epoll-0-1-0,uring-1-16-0,uring-0-16-1',
                   help='engine-strict-databases-readlocal, comma separated')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    for leg in args.legs.split(','):
        engine, strict, databases, read_local = leg.split('-')
        args.databases = int(databases)
        label = f'{engine}-strict{strict}-db{databases}-rl{read_local}'
        extra = ['--net-io', engine, '--strict-order', strict, '--read-local', read_local, '--enable-debug-command', 'yes',
                 '--client-lb', '0', '--key-lb', '0']
        try:
            if strict == '0':
                with Server(run, label + '-reads', '1s', extra=extra + ['--atomic', '0']) as server:
                    only_reads(run, label, server)
                if read_local == '0':
                    for action in ('SAVE', 'FLUSHALL'):
                        with Server(run, label + '-' + action, '1s', extra=extra) as server:
                            beside_barrier(run, label, server, action)
            with Server(run, label, '1s', extra=extra) as server:
                one_hangs(run, label, server)
            for attempt in range(3):
                with Server(run, f'{label}-search-{attempt}', '1s', extra=extra) as server:
                    if is_tried(run, label, server, args.seconds):
                        break
            else:
                run.check(f'{label} many batches: no frame was refused in three boots', False, True)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed', False, True)
    failures = run.finish()
    print(f'window_live: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
