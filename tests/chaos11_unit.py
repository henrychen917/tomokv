#!/usr/bin/env python3
"""No server, filesystem fixture or third-party dependency."""
import random
import unittest
import collections
import socket
import contextlib
import io
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from _chaos11_core import (Error, Expiry, Incomplete, ProtocolError, ToolLimit, StringModel, bank_judge,
                           counter_judge, encode, parse, session_db, signature, tagged_value, token_judge, Wire, Violation, Broken)
from _chaos11_streams import blocking_judge, mark_seen, pubsub_judge
from chaos11 import options


class FakeSocket:
    def __init__(self, chunks):
        self.chunks = iter(chunks)
        self.sent = bytearray()

    def settimeout(self, value):
        self.timeout = value

    def send(self, value):
        n = min(7, len(value))
        self.sent.extend(value[:n])
        return n

    def recv(self, limit):
        chunk = next(self.chunks, b'')
        if isinstance(chunk, Exception):
            raise chunk
        return chunk

    def close(self):
        pass


def fake_wire(chunks):
    w = Wire.__new__(Wire)
    w.sock, w.timeout, w.name, w.db, w.client_id = FakeSocket(chunks), 1, 'unit', 0, 99
    w.buf, w.ring, w.scenario = bytearray(), collections.deque(maxlen=8), 'unit'
    return w


class TransportTests(unittest.TestCase):
    def test_failed_reconnect_is_a_connection_violation(self):
        w = fake_wire([])
        w.host, w.port, w.commands, w.observed, w.sent = '127.0.0.1', 22000, [('PING',)], [], 14
        with patch('_chaos11_core.socket.create_connection', side_effect=ConnectionRefusedError()):
            with self.assertRaises(Violation) as caught:
                w.connect()
        self.assertEqual(caught.exception.witness['class'], 'connection-loss')

    def test_out_file_is_usage_error(self):
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as caught:
                options(['--out', str(Path(__file__))])
        self.assertEqual(caught.exception.code, 2)

    def test_short_sends_and_fragmented_replies(self):
        w = fake_wire([b'$', b'3\r\nx', b'\0', b'y\r', b'\n'])
        self.assertEqual(w.call([('GET', b'key')]), [b'x\0y'])
        self.assertEqual(bytes(w.sock.sent), encode(('GET', b'key')))

    def test_eof_preserves_observed_prefix(self):
        w = fake_wire([b':1\r\n', b''])
        with self.assertRaises(Broken):
            w.call([('INCR', 'a'), ('INCR', 'a')])
        self.assertEqual(w.observed, [1])

    def test_unexpected_error_in_observed_prefix_keeps_its_class(self):
        w = fake_wire([b'-ERR value is not an integer or out of range\r\n', b''])
        with self.assertRaises(Broken):
            w.call([('INCR', 'a'), ('GET', 'b')], expected=[1, None],
                   allowed=(b'ERR value is not an integer or out of range',))
        with self.assertRaises(Violation) as caught:
            w.check(w.observed[0], 1, 'order')
        self.assertEqual(caught.exception.witness['class'], 'error-reply')

    def test_timeout_is_hang_not_unknown(self):
        w = fake_wire([socket.timeout()])
        with self.assertRaises(Violation) as caught:
            w.call([('PING',)])
        self.assertEqual(caught.exception.witness['class'], 'hang')

    def test_trickling_bytes_do_not_extend_deadline(self):
        w = fake_wire([b'+P', b'O', b'NG\r\n'])
        # Initial deadline, two short writes, then progressively later reads.
        with patch('_chaos11_core.time.monotonic', side_effect=[0, .1, .2, .3, .9, 1.01]):
            with self.assertRaises(Violation) as caught:
                w.call([('PING',)])
        self.assertEqual(caught.exception.witness['class'], 'hang')

    def test_nested_error_is_not_hidden_by_exec(self):
        w = fake_wire([b'*1\r\n-ERR failure\r\n'])
        with self.assertRaises(Violation) as caught:
            w.call([('EXEC',)])
        self.assertEqual(caught.exception.witness['class'], 'error-reply')

    def test_surplus_reply(self):
        w = fake_wire([b'+OK\r\n+OK\r\n'])
        with self.assertRaises(Violation) as caught:
            w.call([('SET', 'a', 'x')])
        self.assertEqual(caught.exception.witness['class'], 'reply-count')


class RESPTests(unittest.TestCase):
    def test_resource_caps_are_tool_errors_not_server_violations(self):
        for frame in (b'$67108865\r\n', b'*1000001\r\n', b'*1\r\n' * 66 + b':1\r\n'):
            with self.assertRaises(ToolLimit):
                parse(frame)
    def test_fragmentation(self):
        examples = [(b'+OK\r\n', b'OK'), (b'-ERR failed\r\n', Error(b'ERR failed')),
                    (b':-42\r\n', -42), (b':+42\r\n', 42), (b':-0\r\n', 0),
                    (b'$0\r\n\r\n', b''), (b'$-1\r\n', None),
                    (b'*-1\r\n', None), (b'*0\r\n', []),
                    (b'*3\r\n:1\r\n$3\r\na\x00b\r\n*1\r\n+yes\r\n', [1, b'a\0b', [b'yes']])]
        for frame, value in examples:
            for cut in range(len(frame)):
                with self.assertRaises(Incomplete):
                    parse(frame[:cut])
            self.assertEqual(parse(frame), (value, len(frame)))

    def test_pipeline(self):
        data = b':1\r\n$1\r\nx\r\n+OK\r\n'
        values, pos = [], 0
        while pos < len(data):
            value, pos = parse(data, pos)
            values.append(value)
        self.assertEqual(values, [1, b'x', b'OK'])

    def test_invalid(self):
        for frame in (b'$-2\r\n', b'*-9\r\n', b':+-1\r\n', b':x\r\n', b'$+1\r\nx\r\n',
                      b'$1\r\nx!!', b':--1\r\n', b':9223372036854775808\r\n', b'?foo\r\n'):
            with self.assertRaises(ProtocolError, msg=repr(frame)):
                parse(frame)

    def test_encoder(self):
        command = ('SET', b'a\0b', b'\r\n\xff')
        self.assertEqual(parse(encode(command))[0], [b'SET', b'a\0b', b'\r\n\xff'])


class ModelTests(unittest.TestCase):
    def setUp(self):
        self.m = StringModel([b'a', b'b'])

    def test_strings(self):
        rows = [(('GET', b'a'), None), (('SET', b'a', b''), b'OK'),
                (('EXISTS', b'a', b'a'), 2), (('APPEND', b'a', b'abc'), 3),
                (('GETRANGE', b'a', -2, -1), b'bc'), (('GETRANGE', b'a', -99, -99), b'a'),
                (('GETRANGE', b'a', -147, -200), b''),
                (('GETRANGE', b'a', 2, 1), b''), (('SETRANGE', b'a', 5, b'z'), 6),
                (('GET', b'a'), b'abc\0\0z'), (('STRLEN', b'a'), 6),
                (('GETSET', b'a', b'10'), b'abc\0\0z'), (('INCR', b'a'), 11),
                (('GETDEL', b'a'), b'11'), (('DEL', b'a', b'a'), 0)]
        for cmd, want in rows:
            self.assertEqual(self.m.apply(cmd), want, cmd)

    def test_multi(self):
        self.assertEqual(self.m.apply(('MSET', b'a', b'x', b'b', b'y')), b'OK')
        self.assertEqual(self.m.apply(('MGET', b'b', b'a', b'b')), [b'y', b'x', b'y'])
        self.assertEqual(self.m.apply(('DEL', b'a', b'a', b'b')), 2)

    def test_integer_errors_are_nonmutating(self):
        for value in (b'', b'01', b'+1', b' 1', b'abc', b'9223372036854775808'):
            self.m.apply(('SET', b'a', value))
            self.assertEqual(self.m.apply(('INCR', b'a')), Error(b'ERR value is not an integer or out of range'))
            self.assertEqual(self.m.apply(('GET', b'a')), value)

    def test_integer_limits(self):
        self.m.apply(('SET', b'a', b'9223372036854775807'))
        self.assertEqual(self.m.apply(('INCR', b'a')), Error(b'ERR increment or decrement would overflow'))
        self.assertEqual(self.m.apply(('GET', b'a')), b'9223372036854775807')
        self.m.apply(('SET', b'a', b'-9223372036854775808'))
        self.assertEqual(self.m.apply(('INCR', b'a')), -9223372036854775807)

    def test_empty_setrange_does_not_create(self):
        self.assertEqual(self.m.apply(('SETRANGE', b'a', 10, b'')), 0)
        self.assertIsNone(self.m.apply(('GET', b'a')))

    def test_fingerprints_distinguish_absence_empty_and_boundaries(self):
        self.assertNotEqual(signature({b'a': None}), signature({b'a': b''}))
        self.assertNotEqual(signature({b'a': b'bc'}), signature({b'ab': b'c'}))

    def test_unknown_prefix_not_per_key_cartesian_product(self):
        self.m.apply(('MSET', b'a', b'0', b'b', b'0'))
        allowed = {signature(self.m.values)}
        self.m.apply(('SET', b'a', b'1'))
        allowed.add(signature(self.m.values))
        self.m.apply(('SET', b'b', b'1'))
        allowed.add(signature(self.m.values))
        self.assertNotIn(signature({b'a': b'0', b'b': b'1'}), allowed)

    def test_tag_sizes(self):
        for size in (0, 1, 44, 100000):
            self.assertEqual(len(tagged_value('1.2', 3, size)), size)
        self.assertNotEqual(tagged_value('1.2', 3, 44), tagged_value('2.1', 3, 44))


class JudgeTests(unittest.TestCase):
    def test_database_assignment_preserves_shared_writers(self):
        o = SimpleNamespace(databases=16, conns_per_worker=4)
        self.assertEqual([session_db(o, 0, i) for i in range(4)], [0, 5, 10, 15])
        self.assertEqual([session_db(o, 1, i) for i in range(4)], [0, 5, 10, 15])
        o.databases = 1
        self.assertEqual([session_db(o, 7, i) for i in range(4)], [0, 0, 0, 0])

    def test_expiry_zero_tolerance_keeps_clock_quantization(self):
        e = Expiry(b'x', 10, 10, 1000)
        self.assertIsNone(e.judge(None, 10.9993, 10.9994, 0))
        e = Expiry(b'x', 10, 10, 1000)
        self.assertIsNone(e.judge(b'x', 11.0005, 11.0006, 0))
        self.assertEqual(e.judge(b'x', 11.002, 11.003, 0), 'expire-late')

    def test_pubsub_per_channel_not_global_order(self):
        last = {b'a': 0, b'b': 0}
        for channel, number in ((b'b', 1), (b'a', 1), (b'a', 2), (b'b', 2)):
            self.assertIsNone(pubsub_judge(last, [b'message', channel, str(number).encode()]))
        self.assertIsNotNone(pubsub_judge(last, [b'message', b'a', b'2']))
        self.assertIsNotNone(pubsub_judge(last, [b'message', b'a', b'4']))
        self.assertIsNotNone(pubsub_judge(last, [b'message', b'foreign', b'1']))

    def test_blocking_unknown_pop_is_one_slot_in_one_pair(self):
        produced = {'0.0': (0, bytes([2, 2]))}
        seen = {'0.0': bytes([0, 1])}
        self.assertIsNone(blocking_judge(produced, seen, {0: 1}, 2))
        self.assertEqual(blocking_judge(produced, seen, {1: 1}, 2)['reason'], 'lost')
        self.assertEqual(blocking_judge(produced, {'0.0': bytes([0, 0])}, {0: 1}, 2)['reason'], 'lost')

    def test_blocking_unknown_push_can_exist_once_or_not_at_all(self):
        produced = {'0.0': (0, bytes([1]))}
        self.assertIsNone(blocking_judge(produced, {}, {}, 2))
        self.assertIsNone(blocking_judge(produced, {'0.0': bytes([1])}, {}, 2))
        self.assertEqual(blocking_judge(produced, {'0.0': bytes([2])}, {0: 99}, 2)['reason'], 'duplicate-or-unsent')

    def test_blocking_identity_and_db_are_not_fungible(self):
        produced = {'0.0': (1, bytes([2]))}
        self.assertEqual(blocking_judge(produced, {}, {0: 1}, 2)['reason'], 'lost')
        self.assertEqual(blocking_judge(produced, {'foreign': bytes([1])}, {2: 1}, 2)['reason'], 'foreign-origin')
        self.assertEqual(blocking_judge(produced, {'0.0': bytes([0, 1])}, {2: 1}, 2)['reason'], 'foreign-sequence')

    def test_blocking_seen_compacts_and_retains_duplicates(self):
        seen = {}
        self.assertTrue(mark_seen(seen, '0.0', 9))
        self.assertFalse(mark_seen(seen, '0.0', 9))
        self.assertEqual(seen['0.0'], bytes(9) + b'\x02')

    def test_tokens_require_exact_multiplicity(self):
        self.assertTrue(token_judge([b'b', b'a'], [b'a', b'b']))
        self.assertFalse(token_judge([b'a', b'a', b'b'], [b'a', b'b']))
        self.assertFalse(token_judge([b'a'], [b'a', b'b']))

    def test_expiry_interval_arithmetic(self):
        # Execution is in [10, 10.2], deadline in [11, 11.2].
        e = Expiry(b'x', 10, 10.2, 1000)
        self.assertEqual(e.judge(None, 10.7, 10.89, .1), 'expire-early')
        self.assertIsNone(e.judge(b'x', 11.29, 12, .1))  # Delayed reply is not late expiry.
        self.assertEqual(e.judge(b'x', 11.31, 11.32, .1), 'expire-late')

    def test_expiry_missing_is_sticky(self):
        e = Expiry(b'x', 10, 10.1, 1000)
        self.assertIsNone(e.judge(None, 10.95, 11, .1))
        self.assertEqual(e.judge(b'x', 11, 11.1, .1), 'expire-resurrect')

    def test_unknown_set_may_not_have_executed(self):
        e = Expiry(b'x', 10, None, 1000)
        self.assertIsNone(e.judge(None, 10.1, 10.2, .1))
        self.assertIsNone(e.judge(b'x', 12, 12.1, .1))
        self.assertAlmostEqual(e.latest, 13.101)
        self.assertEqual(e.judge(b'x', 13.3, 13.4, .1), 'expire-late')

    def test_bank(self):
        self.assertTrue(bank_judge([b'9', b'11'], 2, 10))
        for values in ([b'9', b'10'], [b'20'], [None, b'20'], [b'x', b'20'], [9, 11]):
            self.assertFalse(bank_judge(values, 2, 10))

    def test_counter_bounds_are_inclusive_and_weighted(self):
        self.assertTrue(counter_judge(7, 7, 4))
        self.assertTrue(counter_judge(11, 7, 4))
        self.assertFalse(counter_judge(6, 7, 4))
        self.assertFalse(counter_judge(12, 7, 4))
        self.assertFalse(counter_judge(None, 7, 4))
        self.assertFalse(counter_judge(True, 1, 0))

    def test_every_execution_subset_is_inside_counter_bounds(self):
        # Independent enumeration: every lost reply may mean executed or not executed.
        weights = [1, 3, 7, 2]
        for mask in range(1 << len(weights)):
            value = 19 + sum(w for i, w in enumerate(weights) if mask & (1 << i))
            self.assertTrue(counter_judge(value, 19, sum(weights)))
        self.assertFalse(counter_judge(18, 19, sum(weights)))
        self.assertFalse(counter_judge(33, 19, sum(weights)))


if __name__ == '__main__':
    unittest.main()
