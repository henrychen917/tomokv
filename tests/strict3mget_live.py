#!/usr/bin/env python3
"""STRICTORDER3 L2b correctness probes; bounded concurrent transactions, no rates.
Every boot uses LC_ALL=C and is stopped by its owned PID.
"""
import argparse
import json
import re
from pathlib import Path
import threading
import time
import _lib
from strict_boot import launch
from strict3gate_live import Witnesses, counters


class Reads(Witnesses):
    def versioned_allowed(self):
        """A parked unrelated MGET retains the actual version records.

        INFO stats is used only in this separate diagnostic campaign: its
        existing plain-counter TSAN race needs the repository's cmd_info
        suppression. The main multikey campaign remains unsuppressed.
        """
        from strictplumb_live import await_count
        def pending():
            text = self.ctl.must('INFO', 'stats')
            match = re.search(rb'atomic_pending_entries:(\d+)\r\n', text)
            assert match, 'missing retained-record witness'
            return int(match[1])
        self.ids = {}
        # MKOPT: a lean MGET holds no cut slot, so it cannot retain versions; the parked retaining
        # reader is LCS (a synthetic read-only EXEC that registers a cut).
        pin_verb, pin_reply = 'LCS', b''
        try:
            for kind in ('MP', 'LB'):
                reached = False
                for attempt in range(8):
                    self.ctl.must('FLUSHDB')
                    self.until(lambda: pending() == 0, 'fresh versioned state')
                    k, sh = self.keys(); pin_keys, pin_sh = self.keys()
                    p, q, pin = self.conn(), self.conn(), self.conn()
                    for key in k[:2]: self.ctl.must('SET', key, 0)
                    self.hold(pin, pin_sh[0], True)
                    self.send(pin, (pin_verb, *pin_keys[:2]))
                    await_count(self.ctl, 1)
                    self.ctl.must('MSET', k[0], 0, k[1], 0)
                    assert pending() >= 2, 'both seed MVCC records must survive'
                    if kind == 'MP':
                        self.hold(q, sh[1], True)
                        self.send(q, ('GET', k[1]), ('GET', k[0]))
                        await_count(self.ctl, 2); time.sleep(.03)
                        p.must('SET', k[0], 1); p.must('SET', k[1], 1)
                        retained = pending()
                        assert retained >= 4, 'both version chains must survive the writes'
                        self.quiet(pin)
                        self.hold(q, sh[1], False)
                        observed = (q.read(), q.read())
                        reached = observed == (b'1', b'0')
                    else:
                        self.hold(p, sh[0], True); self.hold(q, sh[1], True)
                        self.send(p, ('GET', k[0]), ('SET', k[1], 1))
                        self.send(q, ('GET', k[1]), ('SET', k[0], 1))
                        await_count(self.ctl, 3)
                        self.until(lambda: self.ctl.must('GET', k[0]) ==
                                   self.ctl.must('GET', k[1]) == b'1', 'versioned LB writes')
                        retained = pending()
                        assert retained >= 4, 'both version chains must survive the writes'
                        self.quiet(pin)
                        self.hold(p, sh[0], False); self.hold(q, sh[1], False)
                        observed = (p.read(), q.read())
                        assert p.read() == q.read() == b'OK'
                        reached = observed == (b'1', b'1')
                    self.hold(pin, pin_sh[0], False)
                    assert pin.read() == pin_reply
                    await_count(self.ctl, 0)
                    if reached: break
                assert reached, (kind, 'versioned ALLOW never opened on eight fresh states', observed)
                self.row(kind + '-pipelined-VERSIONED', target=1, attempts=attempt + 1,
                         retained_records=retained)
            return dict(status='PASS', rows=self.rows)
        finally:
            for c in self.connections: c.close()

    def atomic(self, writer, commands):
        self.send(writer, ('MULTI',), *commands, ('EXEC',))
        assert writer.read() == b'OK'
        for _ in commands:
            assert writer.read() == b'QUEUED'
        answer = writer.read()
        assert isinstance(answer, list) and not any(isinstance(x, Exception) for x in answer), answer

    def cell(self, name, setup, read, valid, pipeline=False):
        # As in versioned_allowed, retry only an unobserved window. Each
        # attempt resets the pair atomically on fresh connections.
        reads = 48
        for attempt in range(1, 9):
            completed = self._read_window(name, setup, read, valid, pipeline, reads)
            if completed:
                self.row(name, reads=reads, completed_atomic_writes=completed, attempts=attempt)
                return
        raise AssertionError((name, 'concurrent writer never ARMED', attempt, 'fresh attempts'))

    def _read_window(self, name, setup, read, valid, pipeline, reads):
        writer, reader = self.conn(), self.conn()
        self.atomic(writer, setup(0))
        stop, start = threading.Event(), threading.Event()
        failures, count = [], [0]
        def mutate():
            try:
                start.wait()
                while not stop.is_set() and count[0] < 2000:
                    commands = setup((count[0] + 1) & 1)
                    if pipeline:
                        self.send(writer, *commands)
                        for _ in commands:
                            assert not isinstance(writer.read(), Exception)
                    else:
                        self.atomic(writer, commands)
                    count[0] += 1
            except BaseException as error:
                failures.append(repr(error)); stop.set()
        def check_read(i):
            value = read(reader)
            assert valid(value), (name, i, value)

        thread = threading.Thread(target=mutate)
        thread.start(); start.set()
        try:
            # Bracket progress with checked reads. Even a completion during
            # final reply validation would be too late to arm this window.
            check_read(0)
            first = count[0]
            for i in range(1, reads - 1):
                check_read(i)
            completed = count[0] - first
            check_read(reads - 1)
        finally:
            stop.set(); thread.join(timeout=20)
            assert not thread.is_alive(), (name, 'writer did not finish')
        assert not failures, (name, failures)
        if not completed:
            writer.close()
            reader.close()
        return completed

    def run_reads(self):
        try:
            keys, _ = self.keys(); a, b = keys[:2]
            pair = lambda v: [('MSET', a, v, b, v)]
            equal = lambda v: isinstance(v, list) and len(v) == 2 and v[0] == v[1]
            self.cell('MGET atomic group', pair, lambda c: c.must('MGET', b, a), equal)
            def roexec(c):
                self.send(c, ('MULTI',), ('GET', a), ('GET', b), ('EXEC',))
                assert [c.read(), c.read(), c.read()] == [b'OK', b'QUEUED', b'QUEUED']
                return c.read()
            self.cell('read-only EXEC', pair, roexec, equal)
            body = 'return {redis.call("GET",KEYS[1]),redis.call("GET",KEYS[2])}'
            sha = self.ctl.must('SCRIPT', 'LOAD', body)
            for verb, code in [('EVAL_RO', body), ('EVALSHA_RO', sha)]:
                self.cell(verb, pair, lambda c, v=verb, x=code: c.must(v, x, 2, a, b), equal)
            # Two directions of one pipeline cycle; (a=0,b=1) never exists.
            mp = lambda v: ([('SET', a, 1), ('SET', b, 1)] if v else
                            [('SET', b, 0), ('SET', a, 0)])
            no_gap = lambda value: value != [b'0', b'1']
            self.cell('MGET MP', mp, lambda c: c.must('MGET', a, b), no_gap, pipeline=True)
            self.cell('read-only EXEC MP', mp, roexec, no_gap, pipeline=True)
            self.cell('RO script MP', mp, lambda c: c.must('EVAL_RO', body, 2, a, b),
                      no_gap, pipeline=True)
            self.ctl.must('FUNCTION', 'LOAD', 'REPLACE',
                '#!lua name=strict3mget\nredis.register_function{function_name="strict3mget_ro",'
                'callback=function(keys,args) return {redis.call("GET",keys[1]),'
                'redis.call("GET",keys[2])} end,flags={"no-writes"}}')
            self.cell('FCALL_RO', pair, lambda c: c.must('FCALL_RO', 'strict3mget_ro', 2, a, b), equal)
            self.cell('LCS', pair, lambda c: c.must('LCS', a, b), lambda v: v in (b'0', b'1'))
            lcs_mp = lambda v: ([('SET', a, 'z'), ('SET', b, 'x')] if v else
                                [('SET', b, 'y'), ('SET', a, 'x')])
            self.cell('LCS MP', lcs_mp, lambda c: c.must('LCS', a, b),
                      lambda value: value == b'', pipeline=True)
            membership = lambda v: [('MSET', a, 1, b, 1)] if v else [('DEL', a, b)]
            for verb in ('EXISTS', 'TOUCH'):
                self.cell(verb, membership, lambda c, v=verb: c.must(v, a, b), lambda v: v in (0, 2))
            sets = lambda v: [('DEL', a, b), ('SADD', a, v), ('SADD', b, v)]
            for verb in ('SUNION', 'SINTER', 'SDIFF', 'SINTERCARD'):
                args = (2, a, b) if verb.endswith('CARD') else (a, b)
                valid = (lambda v: v == 1) if verb.endswith('CARD') else (
                    (lambda v: v == []) if verb == 'SDIFF' else
                    (lambda v: isinstance(v, list) and len(v) == 1 and v[0] in (b'0', b'1')))
                self.cell(verb, sets, lambda c, v=verb, x=args: c.must(v, *x), valid)
            templates, _ = self.keys(); tx, ty = templates[:2]
            self.ctl.must('SADD', tx, 'x'); self.ctl.must('SADD', ty, 'y')
            set_mp = lambda v: ([('SUNIONSTORE', a, ty), ('SUNIONSTORE', b, tx)] if v else
                                [('SUNIONSTORE', b, ty), ('SUNIONSTORE', a, tx)])
            self.cell('SUNION MP', set_mp, lambda c: c.must('SUNION', a, b),
                      lambda value: set(value) in ({b'x', b'y'}, {b'y'}), pipeline=True)
            zsets = lambda v: [('DEL', a, b), ('ZADD', a, 1, v), ('ZADD', b, 1, v)]
            for verb in ('ZUNION', 'ZINTER', 'ZDIFF', 'ZINTERCARD'):
                valid = (lambda v: v == 1) if verb.endswith('CARD') else (
                    (lambda v: v == []) if verb == 'ZDIFF' else
                    (lambda v: isinstance(v, list) and len(v) == 1 and v[0] in (b'0', b'1')))
                self.cell(verb, zsets, lambda c, v=verb: c.must(v, 2, a, b), valid)
            hll = lambda v: [('DEL', a, b), ('PFADD', a, v), ('PFADD', b, v)]
            self.cell('PFCOUNT', hll, lambda c: c.must('PFCOUNT', a, b), lambda v: v == 1)
            prefix = a.rsplit(':', 1)[0] + ':'
            source = prefix + 'source'
            self.ctl.must('RPUSH', source, a.rsplit(':', 1)[1], b.rsplit(':', 1)[1])
            for verb in ('SORT', 'SORT_RO'):
                self.cell(verb + ' BY GET', pair,
                    lambda c, v=verb: c.must(v, source, 'BY', prefix + '*', 'GET', prefix + '*'), equal)
            sort_mp = lambda v: ([('SET', a, 1), ('SET', b, 0)] if v else
                                 [('SET', b, 1), ('SET', a, 0)])
            self.cell('SORT BY GET MP', sort_mp,
                      lambda c: c.must('SORT', source, 'BY', prefix + '*', 'GET', prefix + '*'),
                      lambda value: value in ([b'0', b'1'], [b'1', b'1']), pipeline=True)
            streams = lambda v: [('DEL', a, b), ('XADD', a, '1-0', 'v', v), ('XADD', b, '1-0', 'v', v)]
            def stream_equal(value):
                return (isinstance(value, list) and len(value) == 2 and
                        value[0][1][0][1] == value[1][1][0][1])
            self.cell('XREAD', streams, lambda c: c.must('XREAD', 'STREAMS', a, b, 0, 0), stream_equal)
            self.cell('XREAD BLOCK ready', streams,
                lambda c: c.must('XREAD', 'BLOCK', 1000, 'STREAMS', a, b, 0, 0), stream_equal)
            # A real parked lifetime, then one atomic wake across both owners.
            for trial in range(8):
                wake_keys, _ = self.keys(); x, y = wake_keys[:2]
                waiter = self.conn()
                self.send(waiter, ('XREAD', 'BLOCK', 5000, 'STREAMS', x, y, '$', '$'))
                self.until(lambda: b'blocked_clients:1\r\n' in self.ctl.must('INFO', 'clients'),
                           'XREAD parked on both owners')
                self.atomic(self.ctl, [('XADD', x, '1-0', 'v', trial),
                                       ('XADD', y, '1-0', 'v', trial)])
                assert stream_equal(waiter.read()), 'resumed XREAD tore the atomic wake'
                assert waiter.must('PING') == b'PONG', 'blocking barrier leaked'
                self.until(lambda: b'blocked_clients:0\r\n' in self.ctl.must('INFO', 'clients'),
                           'XREAD lifetime retired')
            self.row('XREAD BLOCK resumed', parked_atomic_wakes=8)
            # A read's bookkeeping completion is not a write acknowledgement.
            # Every answer must arrive while a peer's installed versions are
            # above M; releasing the hold to obtain the answer would be vacuous.
            gap_keys, _ = self.keys(); x, y = gap_keys[:2]
            self.ctl.must('MSET', x, 0, y, 0)
            producer = self.conn()
            self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
            before = counters(self.ctl)['strict_order_m_drawn']
            self.send(producer, ('MSET', x, 1, y, 1))
            self.until(lambda: counters(self.ctl)['strict_order_m_drawn'] > before,
                       'installed atomic group above M')
            assert self.ctl.must('MGET', y, x) == [b'0', b'0']
            self.send(self.ctl, ('MULTI',), ('GET', x), ('GET', y), ('EXEC',))
            assert [self.ctl.read() for _ in range(4)] == [b'OK', b'QUEUED', b'QUEUED', [b'0', b'0']]
            assert self.ctl.must('EVAL_RO', body, 2, x, y) == [b'0', b'0']
            self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'off')
            assert producer.read() == b'OK'
            self.row('read replies through unrelated M gap', readers=['MGET', 'EXEC', 'EVAL_RO'])
            # Broad readers include negative/missing observations. The unique
            # prefix isolates this pair from the preceding reader fixtures.
            self.ctl.must('FLUSHDB')
            broad_keys, _ = self.keys(); x, y = broad_keys[:2]
            pattern = x.rsplit(':', 1)[0] + ':*'
            present = lambda v: [('MSET', x, 1, y, 1)] if v else [('DEL', x, y)]
            self.cell('KEYS', present, lambda c: c.must('KEYS', pattern),
                      lambda value: len(value) in (0, 2))
            self.ctl.must('DEL', x, y)
            base = self.ctl.must('DBSIZE')
            self.cell('DBSIZE', present, lambda c: c.must('DBSIZE'),
                      lambda value: value in (base, base + 2))
            self.cell('DBSIZE NOW', present, lambda c: c.must('DBSIZE', 'NOW'),
                      lambda value: value in (base, base + 2))
            def keyspace_count(c):
                match = re.search(rb'db0:keys=(\d+),', c.must('INFO', 'keyspace'))
                return int(match[1]) if match else 0
            self.cell('INFO KEYSPACE', present, keyspace_count, lambda value: value in (0, 2))
            # SCAN is one invocation, not one full cursor traversal. It can
            # return either key independently, but never duplicates a key.
            self.cell('SCAN single invocation', present,
                      lambda c: c.must('SCAN', 0, 'MATCH', pattern, 'COUNT', 10000),
                      lambda value: len(value) == 2 and len(value[1]) == len(set(value[1])))
            one_key = lambda v: [('DEL', x, y), ('SET', x if v else y, 1)]
            self.cell('RANDOMKEY', one_key, lambda c: c.must('RANDOMKEY'),
                      lambda value: value in (x.encode(), y.encode()))
            # Real publication/owner execution split with a retained MVCC candidate.
            self.ids = {}; keys, shards = self.keys(); a, b = keys[:2]
            self.ctl.must('MSET', a, 0, b, 0)
            reader, writer = self.conn(), self.conn()
            self.hold(reader, shards[0], True)
            self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
            self.send(writer, ('MSET', a, 1, b, 1))
            from strictplumb_live import await_count
            self.until(lambda: counters(self.ctl)['strict_order_m_drawn'] >
                       counters(self.ctl)['strict_m_hold_ticket'], 'versioned writer')
            self.send(reader, ('GET', a))
            await_count(self.ctl, 1)
            self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'off')
            assert writer.read() == b'OK'
            self.hold(reader, shards[0], False)
            assert reader.read() == b'1', 'publication cut resurrected old version'
            self.row('current M at owner execution', records=True)
            return dict(status='PASS', rows=self.rows)
        finally:
            for c in self.connections:
                c.close()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True); p.add_argument('--output', required=True)
    p.add_argument('--cores', default='0-7'); p.add_argument('--port', type=int, default=38020)
    p.add_argument('--reorder', type=int, default=0); p.add_argument('--read-local', type=int, default=0)
    p.add_argument('--versioned-allow-only', action='store_true')
    a = p.parse_args(); out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    args = ['--port', a.port, '--shards', 16, '--thread-mode', '1s', '--strict-order', 1,
            '--atomic', 1, '--read-local', a.read_local, '--reorder', a.reorder,
            '--net-io', 'epoll', '--key-lb', 0, '--client-lb', 0, '--save', '',
            '--enable-debug-command', 'yes']
    with launch(Path(a.binary).resolve(), args, a.cores, out, a.port) as process:
        witness = Reads(a.port, process.pid)
        result = witness.versioned_allowed() if a.versioned_allow_only else witness.run_reads()
    (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')


if __name__ == '__main__':
    main()
