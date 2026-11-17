#!/usr/bin/env python3
"""Serverless: the kill fault's EOF attribution (chaosnew11 N2).

The fault process publishes a kill mark before CLIENT KILL ID so that the victim's EOF is
attributable. A registry entry can be stale: the victim's worker may be inside another session's
request (a slow BLMOVE) and has not seen its EOF or reconnected yet, so a later kill can pick the
same, already killed ID. Redis 7.4 answers that second CLIENT KILL ID with 0 (the client is gone),
which must not erase the mark left by the first, successful kill. A kill that kills nothing and
found no earlier mark must still remove its own mark, so an unexplained EOF stays a violation.
"""
import queue
import threading
import time
import unittest
from types import SimpleNamespace
from unittest.mock import patch

import _chaos11_faults


def run_kills(registry, killmarks, replies):
    """Drive the real fault_process with only the kill fault; CLIENT KILL answers from `replies`."""
    stop, finished, events = threading.Event(), threading.Event(), queue.Queue()
    sent = []

    class ScriptedWire:
        def __init__(self, host, port, timeout, name, db=0):
            self.scenario = None

        def call(self, commands, **_):
            command = commands[0]
            if command[:3] != ('CLIENT', 'KILL', 'ID'):
                raise AssertionError('unexpected command %r' % (command,))
            sent.append(command[3])
            if len(sent) == len(replies):
                stop.set()
            return [replies[len(sent) - 1]]

        def fail(self, *args, **kwargs):
            raise AssertionError('fault process failed: %r %r' % (args, kwargs))

        def close(self):
            pass

    o = SimpleNamespace(seed=110117, fault_names=['kill'], deadline=time.monotonic() + 30,
                        host='127.0.0.1', port=1, reply_timeout=1, workers=1, conns_per_worker=1)
    with patch.object(_chaos11_faults, 'Wire', ScriptedWire):
        _chaos11_faults.fault_process(o, registry, killmarks, [queue.Queue()], events, stop, finished)
    done = []
    while not events.empty():
        done.append(events.get_nowait())
    return sent, done, finished.is_set()


class KillMarkTests(unittest.TestCase):
    def test_stale_second_kill_keeps_the_first_kills_mark(self):
        # Session 3.2 = client 70: killed (1), then picked again while its worker is busy (0).
        registry, killmarks = {'3.2': 70}, {}
        sent, done, finished = run_kills(registry, killmarks, [1, 0])
        self.assertEqual(sent, [70, 70])
        self.assertTrue(finished)
        self.assertEqual([kind for kind, _ in done], ['fault_done'])
        self.assertEqual(done[0][1]['counts'].get('kill'), 1)
        self.assertIn(70, killmarks, 'the EOF of client 70 was caused by the first CLIENT KILL; '
                                     'a later zero reply must not make it a connection-loss')

    def test_kill_that_kills_nothing_removes_its_own_mark(self):
        registry, killmarks = {'3.2': 70}, {}
        sent, done, finished = run_kills(registry, killmarks, [0])
        self.assertEqual(sent, [70])
        self.assertTrue(finished)
        self.assertEqual(done[0][1]['counts'].get('kill', 0), 0)
        self.assertNotIn(70, killmarks, 'an EOF that no kill explains must remain a violation')


if __name__ == '__main__':
    unittest.main()
