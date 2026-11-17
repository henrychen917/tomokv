#!/usr/bin/env python3
"""Observation lifetimes and loss remain fail-closed across STOP/re-ARM."""
import json
from pathlib import Path
import subprocess
import tempfile
import unittest

from lottery_windows import Windows
from lottery_evidence import trace

ROOT = Path(__file__).resolve().parents[1]


class WindowTests(unittest.TestCase):
    def test_body_and_stop_errors_keep_failed_receipts(self):
        with tempfile.TemporaryDirectory() as d:
            calls = []
            def observe(*args):
                calls.append(args)
                if args[-1] == 'STOP':
                    raise ValueError('incomplete trace')
                return b'OK'
            windows = Windows(observe, d, 4, 123)
            with self.assertRaisesRegex(ValueError, 'incomplete trace'):
                with windows.interval('broken'):
                    pass
            receipt = json.loads(next(Path(d).glob('*.json')).read_text())
            self.assertFalse(receipt['stopped'])
            self.assertEqual([c[2] for c in calls], ['ARM', 'STOP'])

    def test_scope_cannot_end_in_a_new_arm_and_overflow_still_fails(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            code = r'''
#include "tests/lottery_hooks.h"
#include <cassert>
int main(int argc, char** argv) {
    const std::string root = argv[1];
    assert(lottery::start(lottery::bit(2), root + "/first"));
    auto* scope = new lottery::Scope(lottery::bit(2), "read_begin", "read_end", 1);
    assert(lottery::stop());
    assert(lottery::start(lottery::bit(2), root + "/second"));
    delete scope;
    assert(lottery::stop());
    assert(lottery::start(lottery::bit(2), root + "/overflow"));
    lottery::recorded.store(lottery::max_events);
    lottery::event(lottery::bit(2), "lost");
    assert(!lottery::stop());
}
'''
            binary = d / 'hooks'
            subprocess.run(['g++', '-std=c++20', '-O2', '-pthread', '-I', str(ROOT),
                            '-x', 'c++', '-', '-o', str(binary)], input=code, text=True, check=True,
                           cwd=d)
            subprocess.run([str(binary), str(d)], check=True)
            pid = int((d / 'second').read_text().split()[1])
            self.assertEqual(trace(d / 'second', pid), [])
            self.assertEqual([e.kind for e in trace(d / 'first', pid)], ['read_begin'])
            with self.assertRaisesRegex(ValueError, 'overflow'):
                trace(d / 'overflow', pid)


if __name__ == '__main__':
    unittest.main()
