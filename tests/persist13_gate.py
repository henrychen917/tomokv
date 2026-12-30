#!/usr/bin/env python3
"""The six reply rules of the append-only file, cell by cell (PERSIST.2).

README: with a healthy log an ordinary write, and a read that shows it, have these gates.

  order    appendfsync  write reply waits for            read showing the change waits for
  default  always       sync                             sync
  default  everysec     nothing                          nothing
  default  no           nothing                          nothing
  strict   always       sync of the ordered prefix       sync
  strict   everysec     write of the ordered prefix      write
  strict   no           write of the ordered prefix      write

As built, the default engine under everysec held EVERY reply of EVERY worker (PING and reads of
untouched keys too) until the one writer had written whatever anybody had posted, and under always
and in the strict engine a read of a key nobody had written waited for other workers' writes.

The writer is the last worker. While a script keeps it busy nothing is written or synced, so a
reply that arrives meanwhile did not wait for the log, and one that the rule makes wait arrives
only when the writer is back. Probes, each on a connection of its own, on three other workers:

  A  SET of a key of worker 0, on worker 0          the write
  D  GET of that key, on worker 0, after A is sent  the read that shows the change
  B  PING on worker 1                                shows nothing
  C  GET of an untouched key of worker 2             shows no change

B and C never wait, under any rule. A and D wait exactly where the table says. The last arm
counts the waits of ordinary operation: none at all in the two rows that promise none."""
import argparse
from pathlib import Path
import sys
import threading
import time
import traceback

import _lib
from persist13_lib import LEGS, Busy, Run, Server

WAITS = {  # (strict, policy) -> does the write / the read showing it wait for the log
    (False, 'always'): True, (False, 'everysec'): False, (False, 'no'): False,
    (True, 'always'): True, (True, 'everysec'): True, (True, 'no'): True,
}


class Probe(threading.Thread):
    def __init__(self, conn, *command):
        super().__init__(daemon=True)
        self.conn, self.command, self.reply, self.took = conn, command, None, None
        self.sent = None

    def run(self):
        self.sent = time.monotonic()
        try:
            self.reply = self.conn.cmd(*self.command)
        except (OSError, EOFError, TimeoutError) as error:
            self.reply = error
        self.took = time.monotonic() - self.sent


def cell(run, leg, extra, policy, pause):
    strict = '--strict-order' in extra
    label = '%s-%s' % (leg, policy)
    args = ['--appendonly', 'yes', '--appendfsync', policy, '--key-lb', '0', '--client-lb', '0',
            '--busy-reply-threshold', '600000'] + extra
    with Server(run, label, args) as server:
        table = server.owners()
        writer = max(table)
        workers = sorted(o for o in table if o != writer)
        if len(workers) < 3:
            run.check(label + ': needs three workers beside the writer', len(workers), 3)
            return
        key = lambda owner, n: [k for shard in table[owner].values() for k in shard][n]
        a, d = server.on(workers[0], timeout=pause * 20 + 60, count=2)
        b = server.on(workers[1], timeout=pause * 20 + 60)
        c = server.on(workers[2], timeout=pause * 20 + 60)
        # Warm every path, and leave the log with nothing to do.
        for conn in (a, d, b, c):
            assert conn.cmd('PING') == b'PONG'
        assert a.cmd('SET', key(workers[0], 0), 'before') == b'OK'
        time.sleep(1.2 if policy == 'everysec' else .2)
        busy = Busy(server, key(writer, 0), pause).start()
        probes = dict(A=Probe(a, 'SET', key(workers[0], 0), 'after'),
                      B=Probe(b, 'PING'),
                      C=Probe(c, 'GET', key(workers[2], 5)),
                      D=Probe(d, 'GET', key(workers[0], 0)))
        probes['A'].start()
        time.sleep(.05)  # the write has run before the read that is to show it
        for name in 'BCD':
            probes[name].start()
        for probe in probes.values():
            probe.join(timeout=pause * 20 + 60)
        held = busy.join()
        left = {name: held - (probe.sent - busy.started) for name, probe in probes.items()}
        print('%s: writer t%d busy %.2f s; %s' % (label, writer, held, ', '.join(
            '%s %.3f s %r' % (name, probe.took, probe.reply) for name, probe in probes.items())),
            flush=True)
        run.check(label + ': the probes ran while the writer was busy',
                  min(left.values()), lambda s: s > pause * .4)
        replies = {name: probe.reply for name, probe in probes.items()}
        run.check(label + ': replies', (replies['A'], replies['B'], replies['C'], replies['D']),
                  (b'OK', b'PONG', None, b'after'))
        for name, what in (('B', 'PING'), ('C', 'a read that shows no change')):
            run.check('%s: %s does not wait for the log' % (label, what), probes[name].took,
                      lambda s: s < .2)
        for name, what in (('A', 'the write'), ('D', 'the read that shows the change')):
            if WAITS[strict, policy]:
                # It left only when the writer was back, and that took the rest of the pause.
                run.check('%s: %s waits for the log' % (label, what), probes[name].took,
                          lambda s, rest=left[name]: s >= rest * .8)
            else:
                run.check('%s: %s does not wait for the log' % (label, what), probes[name].took,
                          lambda s: s < .2)
        for conn in (a, b, c, d):
            conn.close()
        run.check(label + ': clean stop', server.stop(), 0)


def moved(run, strict, rounds=12, size=48 << 20):
    """A write whose sync takes long, because a large record is in front of it. Meanwhile its shard moves
    to another worker, and somebody reads the value there. Under always the new owner answers for what
    the old one has logged: the read's reply leaves with the sync, not before the write is acknowledged.
    (With the syscall engine no shard can move during a sync: its worker sits in the call.)"""
    label = '%s-moved' % ('strict' if strict else 'default')
    args = ['--appendonly', 'yes', '--appendfsync', 'always', '--key-lb', '0', '--client-lb', '0',
            '--auto-aof-rewrite-percentage', '0', '--strict-order', '1' if strict else '0']
    with Server(run, label, args) as server:
        table = server.owners()
        writer = max(table)
        first, second, bystander = sorted(o for o in table if o != writer)[:3]
        shard = next(iter(table[first]))
        key = table[first][shard][0]
        big = next(k for keys in table[bystander].values() for k in keys)
        ahead, a, reader = server.on(bystander, 60), server.on(first, 60), server.on(bystander, 60)
        control = server.on(second, 60)
        count = lambda: int(_lib.info(control, 'stats').get('handoff_moved') or
                            _lib.info(control, 'all').get('handoff_moved', 0))
        blob = b'x' * size
        armed, early, wrong, gaps, taker = 0, [], [], [], second
        for turn in range(rounds):
            value = b'round%d' % turn
            before = count()
            acked = {}
            ahead.send('SET', big, blob)
            # Its worker serializes it for a while. The small write is to run when the writer has it.
            time.sleep(.02 * (turn % 6))
            a.send('SET', key, value)

            def wait_for(conn=a, box=acked):
                box['reply'], box['at'] = conn.read(), time.monotonic()
            waiter = threading.Thread(target=wait_for, daemon=True)
            waiter.start()
            # A handoff that some worker delays past its deadline is lifted. Then it is asked for again.
            while count() == before and 'at' not in acked:
                if 'already owns' in str(control.cmd('DEBUG', 'HANDOFF', shard, taker)):
                    if count() != before: break
                    taker = first if taker == second else second
                time.sleep(.001)
            at_move = time.monotonic()
            shown = reader.cmd('GET', key)
            at_read = time.monotonic()
            waiter.join(timeout=60)
            assert ahead.read() == b'OK' and acked['reply'] == b'OK'
            # The case counts when the shard had moved, and the read was sent, well before the sync.
            if at_move < acked['at'] - .005 and shown == value:
                armed += 1
                gaps.append(round((acked['at'] - at_read) * 1000, 1))
                if at_read < acked['at'] - .003:
                    early.append((turn, '%.1f ms before the acknowledgement' % ((acked['at'] - at_read) * 1000)))
        print('%s: %d of %d rounds read the value at the new owner before its sync; the read came back '
              '%s ms before the acknowledgement' % (label, armed, rounds, gaps), flush=True)
        # The strict engine keeps a shard until its writes are done, and they wait for the log: there the
        # case cannot be met, and the check below is all there is to say.
        if not strict:
            run.check(label + ': the case was met', armed, lambda n: n >= 2)
        run.check(label + ': no read at the new owner shows a write before its sync', early, [])
        for conn in (ahead, a, reader, control):
            conn.close()
        run.check(label + ': clean stop', server.stop(), 0)


def counts(run, leg, extra, policy):
    """Ordinary operation: writers and a reader on the other workers for two seconds."""
    strict = '--strict-order' in extra
    label = '%s-%s-ordinary' % (leg, policy)
    args = ['--appendonly', 'yes', '--appendfsync', policy, '--key-lb', '0', '--client-lb', '0'] + extra
    with Server(run, label, args) as server:
        table = server.owners()
        stop = threading.Event()
        done = []

        def writer(conn, keys):
            n = 0
            while not stop.is_set():
                assert conn.cmd('SET', keys[n % len(keys)], n) == b'OK'
                n += 1
            done.append(n)

        def reader(conn, keys):
            n = 0
            while not stop.is_set():
                conn.cmd('GET', keys[n % len(keys)])
                n += 1
            done.append(n)

        threads = []
        owners = sorted(table)
        for owner in owners[:2]:
            keys = [k for shard in table[owner].values() for k in shard][:64]
            threads.append(threading.Thread(target=writer, args=(server.on(owner), keys), daemon=True))
        keys = [k for shard in table[owners[-1]].values() for k in shard][64:128]
        threads.append(threading.Thread(target=reader, args=(server.on(owners[0]), keys), daemon=True))
        for t in threads:
            t.start()
        time.sleep(2.0)
        stop.set()
        for t in threads:
            t.join(timeout=30)
        c = server.conn()
        waits = int(_lib.info(c, 'persistence').get('aof_send_gate_waits', -1))
        c.close()
        print('%s: %d commands, aof_send_gate_waits=%d' % (label, sum(done), waits), flush=True)
        run.check(label + ': commands ran', sum(done), lambda n: n > 1000)
        if WAITS[strict, policy]:
            run.check(label + ': replies wait for the log, as the rule says', waits, lambda n: n > 0)
        else:
            run.check(label + ': no reply waits for the log', waits, 0)
        run.check(label + ': clean stop', server.stop(), 0)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--pause', type=float, default=1.5)
    p.add_argument('--legs', default=','.join(LEGS))
    p.add_argument('--policies', default='always,everysec,no')
    p.add_argument('--moved', type=int, default=1, help='also the shard that moves while a sync is held')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    for leg in filter(None, args.legs.split(',')):
        for policy in args.policies.split(','):
            try:
                cell(run, leg, LEGS[leg], policy, args.pause)
                if leg in ('uring', 'strict'):
                    counts(run, leg, LEGS[leg], policy)
            except Exception:
                traceback.print_exc()
                run.check('%s-%s: completed' % (leg, policy), False, True)
    if args.moved:
        for strict in (False, True):
            try:
                moved(run, strict)
            except Exception:
                traceback.print_exc()
                run.check('%s-moved: completed' % ('strict' if strict else 'default'), False, True)
    return bool(run.finish('persist13_gate'))


if __name__ == '__main__':
    sys.exit(main())
