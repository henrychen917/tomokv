#!/usr/bin/env python3
"""Serverless controls for the linked owner-loop inventory and CPU-clock walker."""
import contextlib
import io
import unittest
from unittest.mock import patch

import perfex_checks as check


def inventory():
    names = []
    for ns in ('tomo', 'tomo_db0', 'tomo_strict', 'tomo_strict_db0'):
        for name in ('run_loop', 'r7_run_loop'):
            for tls in ('false', 'true'):
                for ep in ('false', 'true'):
                    names.append(f'void {ns}::IoLoop::{name}<true, {tls}, {ep}, true>()')
    return [(n * 16, 16, name) for n, name in enumerate(names)]


class ClockControls(unittest.TestCase):
    def test_inventory_fails_closed(self):
        rows = inventory()
        with patch.object(check, 'symbols', return_value=rows):
            self.assertEqual(len(check.clock_inventory('unused')), 32)
        for i, (_, _, name) in enumerate(rows):
            with self.subTest(missing=name), patch.object(check, 'symbols', return_value=rows[:i] + rows[i+1:]):
                with self.assertRaisesRegex(AssertionError, 'inventory changed'):
                    check.clock_inventory('unused')
        wrong = rows[0][2].replace('<true,', '<false,')
        for bad in ([(0, 16, wrong)] + rows[1:], rows + [rows[0]],
                    rows + [(999, 16, 'tomo::ExLoop::run()')]):
            with self.subTest(inventory=bad), patch.object(check, 'symbols', return_value=bad):
                with self.assertRaisesRegex(AssertionError, 'inventory changed'):
                    check.clock_inventory('unused')

    def test_sampling_edge_negative_control(self):
        # Signal false returns; true samples CPU time and returns to the beat.
        code = [(0, 'call', 'tomo::ThreadCtx::sample_depth(unsigned long)'),
                (1, 'test', '%al,%al'), (2, 'je', '6'),
                (3, 'mov', '$0x3,%edi'), (4, 'call', 'clock_gettime@plt'),
                (5, 'jmp', '0'), (6, 'ret', '')]
        with patch.object(check, 'symbols', return_value=inventory()), \
             patch.object(check, 'instructions', return_value=code), \
             contextlib.redirect_stdout(io.StringIO()):
            check.clock_check('unused')
            code.insert(2, (7, 'mov', '%eax,%ebp'))
            check.clock_check('unused')
            code[2] = (7, 'add', '$0x1,%eax')
            with self.assertRaisesRegex(AssertionError, 'unknown signal-beat branch'):
                check.clock_check('unused')
            code.pop(2)
            # Remove the beat guard: the false edge now reaches the CPU clock.
            code[2] = (2, 'je', '3')
            with self.assertRaisesRegex(AssertionError, 'CPU clock reachable without signal beat'):
                check.clock_check('unused')

    def test_register_save_before_test_and_negative_controls(self):
        def body(before=(), after=()):
            ops = [('call', 'tomo::ThreadCtx::sample_depth(unsigned long)'),
                   *before, ('test', '%al,%al'), *after, ('je', ''),
                   ('mov', '$0x3,%edi'), ('call', 'clock_gettime@plt'),
                   ('jmp', '0'), ('ret', '')]
            branch = 2 + len(before) + len(after)
            ops[branch] = ('je', f'{len(ops) - 1:x}')
            return [(i, *op) for i, op in enumerate(ops)]

        save = ('mov', '%eax,%ebp')
        test = ('test', '%al,%al')
        call = ('call', 'unrelated_helper()')
        with patch.object(check, 'clock_inventory', return_value=inventory()), \
             patch.object(check, 'symbols', return_value=[]), \
             contextlib.redirect_stdout(io.StringIO()):
            for before, after in (([], []), ([save], []), ([], [save]), ([save], [save])):
                with self.subTest(accepted=(before, after)), \
                     patch.object(check, 'instructions', return_value=body(before, after)):
                    check.clock_check('unused')
            cases = {
                'test twice': ([], [test]),
                'save then test twice': ([save], [test]),
                'test twice around save': ([], [save, test]),
                'intervening call': ([call], []),
                'save then intervening call': ([save, call], []),
                'call after test': ([save], [call]),
                'two saves before test': ([save, save], []),
                'save unrelated register': ([('mov', '%ecx,%ebp')], []),
                'clobber return': ([('mov', '%ebp,%eax')], []),
                'memory store': ([('mov', '%eax,(%rbp)')], []),
                'memory load': ([('mov', '(%rax),%ebp')], []),
                'overwrite stack': ([('mov', '%eax,%esp')], []),
                'arithmetic before test': ([('add', '$0x1,%eax')], []),
                'arithmetic after test': ([save], [('add', '$0x1,%ebp')]),
                'nop before test': ([('nop', '')], []),
            }
            for label, (before, after) in cases.items():
                with self.subTest(rejected=label), \
                     patch.object(check, 'instructions', return_value=body(before, after)):
                    with self.assertRaisesRegex(AssertionError, 'unknown signal-beat (result test|branch)'):
                        check.clock_check('unused')


class BatchControls(unittest.TestCase):
    def test_inventory_and_zero_fill_fail_closed(self):
        rows = []
        for ns in ('tomo', 'tomo_db0'):
            for prefix in ('', 'r7_'):
                for fused in ('true',):
                    rows.append((len(rows) * 16, 16,
                        f'unsigned int {ns}::ExLoop::{prefix}drain_tasks<32u, false>(bool)'))
                rows.append((len(rows) * 16, 16,
                    f'unsigned int {ns}::ExLoop::{prefix}drain_tasks_read_local_interleaved<false>(bool, bool&)'))
        with patch.object(check, 'instructions', return_value=[(0, 'ret', '')]), contextlib.redirect_stdout(io.StringIO()):
            with patch.object(check, 'symbols', return_value=rows):
                check.batch_check('unused')
            # Every body is mandatory, ordinary and armed, in both images.
            for index in range(len(rows)):
                for bad in (rows[:index] + rows[index+1:], rows + [rows[index]],
                            rows + [(999, 16, rows[index][2].replace('<false>', '<false, false>'))]):
                    with patch.object(check, 'symbols', return_value=bad):
                        with self.assertRaisesRegex(AssertionError, 'inventory changed'):
                            check.batch_check('unused')
                def code(_binary, row):
                    return [(0, 'call', 'memset@plt')] if row == rows[index] else [(0, 'ret', '')]
                with patch.object(check, 'symbols', return_value=rows), patch.object(check, 'instructions', side_effect=code):
                    with self.assertRaisesRegex(AssertionError, 'zero their batch'):
                        check.batch_check('unused')


if __name__ == '__main__':
    unittest.main()
