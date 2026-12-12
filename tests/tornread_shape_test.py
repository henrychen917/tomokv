#!/usr/bin/env python3
"""Drive the real tornread reader with a seeded new-a/old-b reply history."""
import queue
import threading
import unittest
from unittest.mock import patch
import tornread as probe


class Shapes(unittest.TestCase):
    def check_shape(self, strict, mode, sequential, want_violation, iop=False):
        stop = threading.Event(); counters = [0] * probe.NF; events = queue.Queue()
        class Connection:
            def __init__(self, *_): self.replies = iter([b'w0:2', [b'w0:1', b'w0:1']] if mode == 'getmget' else [b'w0:2', b'w0:1'])
            def send(self, _): pass
            def reply(self):
                value = next(self.replies)
                if value == b'w0:1' or isinstance(value, list): stop.set()
                return value
            def close(self): pass
        cfg = dict(host='unused',port=0,read_mode=mode,depth=1,order='ab',t0=0,
                   xread_pair=False,getmget_sequential=sequential,
                   key_order=probe.key_order_for_shape(strict,mode,sequential,iop))
        with patch.object(probe, 'Conn', Connection):
            probe.reader_proc(0,0,cfg,[(b'a',b'b',b'c')],stop,counters,events)
        self.assertEqual(counters[probe.F_ERR],0)
        self.assertEqual(counters[probe.F_OPS],1)
        self.assertEqual(bool(counters[probe.F_VIOL]),want_violation)
        self.assertEqual(bool(counters[probe.F_TORN]),want_violation)

    def test_roundtrip_rejects_torn_pair_in_every_mode(self):
        for strict in (False,True):
            for mode,seq in [('seq',False),('getmget',True)]:
                with self.subTest(strict=strict,mode=mode): self.check_shape(strict,mode,seq,True)

    def test_pipeline_is_cross_key_only_when_strict(self):
        for strict in (False,True):
            for mode in ('pipe','split','getmget'):
                with self.subTest(strict=strict,mode=mode): self.check_shape(strict,mode,False,strict)

    def test_negative_control_old_selector_accepts_roundtrip_tear(self):
        with patch.object(probe,'key_order_for_shape',lambda *_:True):
            with self.assertRaises(AssertionError): self.check_shape(False,'seq',False,True)
            with self.assertRaises(AssertionError): self.check_shape(False,'getmget',True,True)

    def test_iop_pipeline_and_reply_waits(self):
        for mode in ('pipe','split','getmget'):
            with self.subTest(mode=mode): self.check_shape(True,mode,False,False,iop=True)
        self.check_shape(True,'seq',False,True,iop=True)
        self.check_shape(True,'getmget',True,True,iop=True)


if __name__ == '__main__': unittest.main()
