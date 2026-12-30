"""Force the strict multikey writer schedule without a server or timing sleeps."""
import threading
import unittest
from unittest.mock import patch

from strict3mget_live import Reads


class Connection:
    def read(self):
        return b'OK'

    def close(self):
        pass


class ScheduledReads(Reads):
    def __init__(self, *schedule):
        self.schedule = iter(schedule)
        self.connections, self.rows, self.reads = [], [], []

    def conn(self):
        self.connections.append(Connection())
        return self.connections[-1]

    def atomic(self, writer, commands):
        # The seed must reset both keys on each new pair of connections.
        assert writer is self.connections[-2] and commands == [('SET', 'b', 0), ('SET', 'a', 0)]
        self.outcome = next(self.schedule)
        self.reads.append(0)
        self.entered, self.release = threading.Event(), threading.Event()
        self.again, self.finished = threading.Event(), threading.Event()

    def send(self, writer, *commands):
        assert writer is self.connections[-2]
        if self.entered.is_set():
            self.again.set()  # The first cycle has been acknowledged and counted.
            return
        self.entered.set()
        assert self.release.wait(5)
        if self.outcome == 'error':
            raise RuntimeError('writer failed during join')

    def read_pair(self, reader):
        assert reader is self.connections[-1] and self.entered.wait(5)
        self.reads[-1] += 1
        if self.outcome == 'early' and self.reads[-1] == 1:
            self.release.set()
            assert self.finished.wait(5)
        if self.outcome == 'armed' and self.reads[-1] == 2:
            self.release.set()
            assert self.again.wait(5)
        return [b'0', b'1'] if self.outcome == 'torn' else [b'0', b'0']

    def exercise(self):
        class Writer(threading.Thread):
            def run(thread):
                super().run()
                self.finished.set()

            def join(thread, timeout=None):
                self.release.set()  # Late completions must never arm a finished window.
                super().join(timeout)

        def cycle(v):
            return [('SET', 'a', 1), ('SET', 'b', 1)] if v else [('SET', 'b', 0), ('SET', 'a', 0)]

        def valid(pair):
            if self.outcome == 'after' and self.reads[-1] == 48:
                self.release.set()  # All replies have arrived, but validation is still running.
                assert self.finished.wait(5)
            return pair != [b'0', b'1']

        with patch('strict3mget_live.threading.Thread', Writer):
            self.cell('read-only EXEC MP', cycle, self.read_pair, valid, pipeline=True)


class ArmingTests(unittest.TestCase):
    def test_late_write_requires_fresh_attempt(self):
        probe = ScheduledReads('late', 'armed')
        probe.exercise()
        self.assertEqual(probe.reads, [48, 48])
        self.assertEqual(len(set(probe.connections)), 4)
        row, = probe.rows
        self.assertEqual((row['attempts'], row['reads']), (2, 48))
        self.assertGreater(row['completed_atomic_writes'], 0)

    def test_exhaustion_never_passes(self):
        probe = ScheduledReads(*(['early', 'late', 'after', 'late'] * 2))
        with self.assertRaisesRegex(AssertionError, 'concurrent writer never ARMED'):
            probe.exercise()
        self.assertEqual(probe.reads, [48] * 8)
        self.assertFalse(probe.rows)

    def test_no_second_chance_for_bad_reply_or_writer_error(self):
        for failure, diagnostic in [('torn', r"b'0', b'1'"), ('error', 'writer failed during join')]:
            probe = ScheduledReads(failure, 'armed')
            with self.subTest(failure=failure), self.assertRaisesRegex(AssertionError, diagnostic):
                probe.exercise()
            self.assertEqual(len(probe.reads), 1)
            self.assertFalse(probe.rows)


if __name__ == '__main__':
    unittest.main()
