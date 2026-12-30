#!/usr/bin/env python3
"""Replies that are ready do not wait behind a command that waits for somebody else.

What arrived together leaves together, in one send. That holds a ready reply back for as long as the
commands behind it take, so it must end when one of them turns out to wait: for the decision of an
MSET, for the claims of a transaction, for another part of its own unit. Its owner knows that, and
nobody else does. A long script on one worker keeps an MSET undecided or holds a write claim
on another worker. Before every round the kind is run until its owners take it
for a short one, as only those are waited for. In every round the replies before the waiting command have to
arrive long before it is through."""
import argparse
from pathlib import Path
import sys
import time
import traceback

from authfix import Run, Server
from step_sleep import SPIN, connect_off, owned_keys
from versions_kept import frame

FEW = ('INCRBY', 'MSET', 'EXEC', 'EXEC on one worker', 'EVAL')  # on the other legs
ADD = "local r for i=1,#KEYS do r=redis.call('INCRBY',KEYS[i],1) end return r"
CLAIM = "redis.call('SET',KEYS[2],1) " + SPIN


def kinds(y, z):
    return {
        'SET': [('SET', y, 5)],
        'INCRBY': [('INCRBY', y, 1)],
        'APPEND': [('APPEND', y, 1)],
        'DEL of two': [('DEL', y, z)],
        'MSET': [('MSET', y, 1, z, 1)],
        'MSETNX': [('MSETNX', y, 1, z, 1)],
        'EXEC': [('MULTI',), ('INCRBY', y, 1), ('INCRBY', z, 1), ('EXEC',)],
        'EXEC on one worker': [('MULTI',), ('INCRBY', y, 1), ('EXEC',)],
        'EVAL': [('EVAL', ADD, 2, y, z)],
        'EVAL on one worker': [('EVAL', ADD, 1, y)],
        'COPY': [('COPY', y, z, 'REPLACE')],
        'RENAME': [('RENAME', y, z)],
        'BITOP': [('BITOP', 'OR', z, y, z)],
    }


def failed(reply):
    # EXEC can succeed as a command and still return an error for a child.
    return isinstance(reply, dict) or (isinstance(reply, list) and any(map(failed, reply)))


def case(run, server, label, busy_ms):
    with server.client() as c:
        c.sock.settimeout(30)
        workers = sorted({who for _, who in c.cmd('DEBUG', 'SHARDS', *(f'k{i}' for i in range(400)))})
        assert len(workers) >= 4, 'at least four workers'
        busy, other, third = workers[:3]
        x, ready = owned_keys(c, busy, 1)[0], owned_keys(c, workers[3], 1)[0]
        y, z = owned_keys(c, other, 1)[0], owned_keys(c, third, 1)[0]
        assert c.cmd('SET', ready, 'r') == b'OK'
    # No admission wait behind another connection on the same IO.
    with connect_off(server, busy, ()) as script, \
            connect_off(server, busy, (script.cmd('DEBUG', 'IO-THREAD'),)) as holder, \
            connect_off(server, busy, (script.cmd('DEBUG', 'IO-THREAD'),
                                       holder.cmd('DEBUG', 'IO-THREAD'))) as piped:
        for conn in (script, holder, piped): conn.sock.settimeout(30)
        # How long the script takes to spin for so many milliseconds.
        began = time.monotonic()
        script.cmd('EVAL', SPIN, 1, x, 2000000)
        spins = int(2000000 * busy_ms / 1000 / (time.monotonic() - began))
        for name, commands in kinds(y, z).items():
            text = b''.join(frame(*command) for command in commands)
            if name not in (run.args.kinds.split(',') if run.args.kinds else FEW if label != 'uring' else kinds(y, z)): continue

            # cost::shape selects a verb AND the bit width of its argument bytes.
            # EXEC has none. Its queued children still determine the owners.
            row, *args = commands[-1]
            width = sum(len(str(arg).encode()) for arg in args).bit_length()
            two = any(z in command[1:] for command in commands)
            owners = {other, third} if two else {other}
            # A plain write or another MSET can precede an undecided MSET.
            # Only units that need its decision must wait. For the others
            # (and without atomic MSET) let the script itself claim y.
            decision = label != 'atomic0' and row != 'MSET' and (two or row == 'EXEC')

            def short(report=False):
                rows = [line.split() for line in script.cmd('DEBUG', 'REORDER-LEARN', 'TABLE').decode().splitlines()]
                cells = {int(r[1]): r[4:] for r in rows if r[0] == 'owner' and r[2] == row
                         and int(r[3]) == width and int(r[1]) in owners}
                if cells.keys() == owners and all(cell[0] == '1' for cell in cells.values()): return True
                if report:
                    print(f'{label} {name} width {width} expected owners {sorted(owners)}, saw {cells}', flush=True)
                return False

            def train():
                # A cross-owner MSET before every command makes the owners
                # handle versions and decisions throughout training. Measure
                # ordinary service first. Only the probe needs a conflict.
                reset = [('SET', y, 1)] + ([('SET', z, 1)] if two else [])
                batch = (b''.join(frame(*command) for command in reset) + text) * 50
                attempts = 100
                for attempt in range(attempts):
                    last = attempt + 1 == attempts
                    piped.sock.sendall(batch)
                    for _ in range(50 * (len(reset) + len(commands))):
                        reply = piped.read()
                        assert not failed(reply), reply
                    if not short(report=last): continue
                    if row == 'MSETNX':
                        # An existing key on either owner can refuse NX immediately.
                        assert piped.cmd('DEL', y, z) == 2
                    else:
                        assert piped.cmd('MSET', y, 1, z, 1) == b'OK'
                    if short(report=last): return True
                return False
            probe = frame('PING') + frame('GET', ready) + frame('ECHO', 'e') + text
            prefix = [b'PONG', b'r', b'e']
            waited, trained = [], []
            for _ in range(5):
                # A late start can miss the hold. Rearm with fresh values
                # and a new script, never retry a slow prefix in a real hold.
                for _ in range(3):
                    armed = train()
                    if not armed: break
                    if decision:
                        script.sock.sendall(frame('EVAL', SPIN, 1, x, spins))
                        time.sleep(.02)
                        holder.sock.sendall(frame('MSET', x, 1, y, 1))
                    else:
                        script.sock.sendall(frame('EVAL', CLAIM, 2, x, y, spins))
                    time.sleep(.02)
                    began = time.monotonic()
                    piped.sock.sendall(probe)
                    received = [piped.read() for _ in prefix]
                    got = time.monotonic() - began
                    replies = [piped.read() for _ in commands]
                    elapsed = time.monotonic() - began
                    assert received == prefix, received
                    assert not failed(replies), replies
                    if decision: assert holder.read() == b'OK'
                    assert script.read() == spins
                    if elapsed * 1000 > busy_ms / 2:
                        waited.append((round(got * 1000), round(elapsed * 1000)))
                        break
                trained.append(armed)
            run.check(f'{label}: {name}: a short kind in every round', trained, lambda v: all(v))
            run.check(f'{label}: {name}: ready after ms, command through after ms, {len(waited)} of 5 waited', waited,
                      lambda v: len(v) == 5 and all(ready < busy_ms / 4 for ready, _ in v))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--milliseconds', type=int, default=200)
    p.add_argument('--legs', default='')
    p.add_argument('--kinds', default='')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    legs = [('uring', 1, []), ('epoll', 16, ['--net-io', 'epoll']), ('readlocal', 1, ['--read-local', '1']),
            ('reorder', 16, ['--reorder', '1']), ('atomic0', 1, ['--atomic', '0']), ('strict', 1, ['--strict-order', '1'])]
    for label, args.databases, extra in legs:
        if args.legs and label not in args.legs.split(','): continue
        try:
            # Keep the selected busy worker and the measured owner cells stable.
            with Server(run, label, '1s', extra=extra + ['--enable-debug-command', 'yes',
                                                        '--key-lb', '0', '--client-lb', '0']) as server:
                case(run, server, label, args.milliseconds)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed every case', False, True)
    failures = run.finish()
    print(f'ready_replies: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
