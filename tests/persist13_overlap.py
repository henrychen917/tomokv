#!/usr/bin/env python3
"""The log of a shard goes on while groups overlap there, and it stays in commit order.

What a shard logs behind an undecided group (an MSET or EXEC over several shards) waits for it, because the log
of a shard is in commit order. It used to wait until no group at all was undecided on that shard. Clients that
send groups without a pause keep that moment away: nothing of the shard reached the log until they paused, for
17 s in one run, with 1.8 GB of memory, and a crash took all of it, on a fast disk too. As long as every reply
waited for the log the groups could not overlap for long. Now a record waits only for the groups that were made
before it had committed.

  progress  MSETs over eight shards without a pause. A single write is safe after about its second (WAITAOF) on every
            worker, memory does not grow, and a kill -9 takes no more than the policy allows.
  order     counters that single INCRs and transactions over three shards count up together, with nothing to keep them
            apart. In the log the values of each counter only rise, record by record, and a restart has the last ones."""
import argparse
from pathlib import Path
import signal
import sys
import threading
import time
import traceback

import _lib
import aof_frames
import persist13_late
from persist13_lib import Load, Run, Server

ARGS = ['--appendonly', 'yes', '--auto-aof-rewrite-percentage', '0', '--key-lb', '0', '--client-lb', '0']


class Pipeline(threading.Thread):
    """The same commands again and again, one batch behind the other."""

    def __init__(self, conn, commands, replies):
        super().__init__(daemon=True)
        self.conn, self.request, self.replies = conn, b''.join(_lib.encode(*c) for c in commands), replies
        self.stop, self.batches, self.errors = False, 0, []

    def run(self):
        try:
            while not self.stop:
                self.conn.raw(self.request)
                for _ in range(self.replies):
                    reply = self.conn.read()
                    if isinstance(reply, Exception): self.errors.append(str(reply)[:80])
                self.batches += 1
        except (OSError, EOFError):
            pass  # killed


def progress(run, label, extra, policy='everysec'):
    label = 'progress-%s-%s' % (label, policy)
    with Server(run, label, ARGS + ['--appendfsync', policy] + extra) as server:
        table = server.owners(candidates=4000)
        shards = [keys for owner in table.values() for keys in owner.values()]
        width, clients = 8, 10
        groups = [Pipeline(server.conn(60), [
            ['MSET'] + [w for k in range(width) for w in (shards[(i * 5 + j + k * (len(shards) // width)) % len(shards)][0], 'x' * 40)]
            for j in range(64)], 64) for i in range(clients)]
        singles = [Load(server.on(owner, 60), {sid: keys[2:6] for sid, keys in table[owner].items()}, 0, 1, 40) for owner in list(table)[:2]]
        probes = {owner: server.on(owner, 60) for owner in table}
        monitor = server.conn(60)
        for t in groups: t.start()
        time.sleep(1)
        empty = server.rss()
        for t in singles: t.start()
        begin, slowest = time.monotonic(), 0
        while time.monotonic() < begin + 3:
            for owner, conn in probes.items():
                key = next(iter(table[owner].values()))[1]
                at = time.monotonic()
                assert conn.cmd('SET', key, 'probe') == b'OK'
                if policy == 'everysec':
                    assert conn.cmd('WAITAOF', 1, 0, 8000)[0] in (0, 1)
                    slowest = max(slowest, time.monotonic() - at)
                if time.monotonic() > begin + 4: break
        grown = (server.rss() - empty) >> 20
        p = _lib.info(monitor, 'persistence')
        killed = time.monotonic()
        server.stop(sig=signal.SIGKILL)
        for t in groups: t.stop = True
        for t in groups + singles: t.join(30)
        done = sum(t.batches for t in groups) * 64
    with Server(run, label, ARGS + ['--appendfsync', policy] + extra, boot=60) as server:
        c = server.conn(60)
        losses = [persist13_late.lost(load, lambda key: c.cmd('GET', key), killed) for load in singles]
        c.close()
        server.stop()
    for t in groups + singles: t.conn.close()
    age = max(x[0] for x in losses)
    print('%s: %d groups; a single write was safe after %.2f s at most; memory +%d MB; the oldest write that a kill took %.2f s before it; owners held %s and %s times' % (
        label, done, slowest, grown, age, p.get('aof_holds_memory'), p.get('aof_holds_late')), flush=True)
    run.check(label + ': nobody was refused', [e for t in groups + singles for e in t.errors][:3], [])
    if policy == 'everysec':
        run.check(label + ': a single write is safe in its time beside groups that overlap', round(slowest, 2), lambda s: s < 2.5)
    run.check(label + ': what waits for a group does not pile up (MB)', grown, lambda mb: mb < 200)
    run.check(label + ': a kill takes no more than the policy allows (s)', round(age, 2), lambda s: s < 2.25)


def history(path, counters):
    """The values of every counter as a replay would apply them, in the order of its shard's frames."""
    frames, committed, streams = aof_frames.read_frames(str(path))[0], set(), {}
    for frame in frames:
        for kind, _, _, ticket, _ in frame.records():
            if frame.control and kind == 7: committed.add(ticket)
    for frame in frames:
        if not frame.control: streams.setdefault(frame.sid, []).append(frame)
    values = {}
    for sid, mine in streams.items():
        assert [f.sequence for f in mine] == sorted(f.sequence for f in mine), 'frames of a shard'
        for frame in mine:
            for kind, key, length, ticket, pos in frame.records():
                if key in counters and (kind == 1 or (kind == 5 and ticket in committed)):
                    at = pos + aof_frames.RECORD_HEADER_BYTES + len(key)
                    data = frame.payload[at:at + length]
                    values.setdefault(key, []).append(int.from_bytes(data, 'little') if frame.payload[pos + 6] else int(data))
    return values


def order(run, label, extra):
    label = 'order-%s' % label
    with Server(run, label, ARGS + ['--appendfsync', 'everysec'] + extra) as server:
        table = server.owners(prefix='n:', candidates=4000)
        shards = [keys for owner in table.values() for keys in owner.values()]
        keys = [keys[0] for keys in shards][:12]  # few: everybody meets at them
        clients = []
        for i in range(9):
            commands, replies = [], 0
            for j in range(24):
                three = [keys[(i + j * 5 + k * 4) % len(keys)] for k in range(3)]
                if i % 3: commands += [['MULTI']] + [['INCR', k] for k in three] + [['EXEC']]
                else: commands += [['INCR', k] for k in three]
                replies += 5 if i % 3 else 3
            clients.append(Pipeline(server.conn(60), commands, replies))
        for t in clients: t.start()
        time.sleep(1.2)
        for t in clients: t.stop = True
        for t in clients: t.join(60)
        c = server.conn(60)
        last = {k: int(c.cmd('GET', k)) for k in keys}
        run.check(label + ': no error', [e for t in clients for e in t.errors][:3], [])
        for owner in table:  # each has everything of its own worker in the log
            conn = server.on(owner, 60)
            assert conn.cmd('SET', next(iter(table[owner].values()))[1], 'end') == b'OK' and conn.cmd('WAITAOF', 1, 0, 20000)[0] == 1
            conn.close()
        for t in clients + [argparse.Namespace(conn=c)]: t.conn.close()
        server.stop(sig=signal.SIGKILL)
        found = history(next((server.directory / 'appendonlydir').glob('*.incr.tomo')), {k.encode() for k in keys})
    wrong = [(k, a, b) for k in keys for a, b in zip(found.get(k.encode(), []), found.get(k.encode(), [])[1:]) if a >= b]
    print('%s: %d counts, %d records of them in the log' % (label, sum(last.values()), sum(len(v) for v in found.values())), flush=True)
    run.check(label + ': the values of a counter only rise in the log', wrong[:4], [])
    with Server(run, label, ARGS + extra, boot=60) as server:
        c = server.conn(60)
        run.check(label + ': a restart has the last ones', {k: int(c.cmd('GET', k)) for k in keys}, last)
        c.close()
        server.stop()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, memory=True)
    engines = (('uring', []), ('epoll', ['--net-io', 'epoll']), ('db1', ['--databases', '1']), ('readlocal', ['--read-local', '1']), ('strict', ['--strict-order', '1']))
    cases = [lambda name=name, extra=extra: progress(run, name, extra) for name, extra in engines]
    cases += [lambda: progress(run, 'uring', [], 'no')]
    cases += [lambda name=name, extra=extra: order(run, name, extra) for name, extra in engines]
    for case in cases:
        try:
            case()
        except Exception:
            traceback.print_exc()
            run.check('completed', False, True)
    return run.finish('persist13_overlap')


if __name__ == '__main__':
    sys.exit(main())
