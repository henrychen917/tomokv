"""Mutation controls. Each check starts from the same verified tree."""
from pathlib import Path
import shutil
import tempfile
import unittest

import r7shadow_sync as sync


class Markers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(dir=sync.ROOT / 'build')
        cls.root = Path(cls.tmp.name)
        shutil.copytree(sync.ROOT / 'src', cls.root / 'src')
        cls.core = cls.root / 'src/core'
        sync.check_inputs(cls.root)
        cls.rendered, cls.decls = sync.envelopes()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def reject(self, path, before, after, check):
        old = path.read_text()
        self.assertEqual(old.count(before), 1, before)
        self.assertNotEqual(before, after)
        try:
            path.write_text(old.replace(before, after))
            with self.assertRaises(ValueError):
                check()
        finally:
            path.write_text(old)

    def test_source(self):
        for name, marker in (('io_loop.h', 'TOMO_TOOL_R7 begin'),
                             ('thread.h', 'TOMO_TOOL_BIND sample_depth'),
                             ('io_loop.h', 'TOMO_TOOL_FUNCTION parse_and_dispatch'),
                             ('io_loop.h', 'TOMO_TOOL_BIND run_loop'),
                             ('reorder_sites.r7', 'TOMO_TOOL_END service')):
            word = '/* ' + marker + ' */'
            for replacement in ('', word * 2):
                with self.subTest(marker=marker, replacement=replacement):
                    self.reject(self.core / name, word, replacement,
                                lambda: sync.check_inputs(self.root))
        marker = '/* TOMO_TOOL_R7 begin */'
        self.reject(self.core / 'io_loop.h', marker + ' if ', 'if ' + marker + ' ',
                    lambda: sync.check_inputs(self.root))
        marker = '/* TOMO_TOOL_BIND sample_depth */'
        self.reject(self.core / 'thread.h', 'bool ' + marker, marker + ' bool',
                    lambda: sync.check_inputs(self.root))

    def test_template_splice(self):
        path = self.core / 'reorder_sites.r7'
        marker = sync.ORIGINAL
        site = '(!fused_executor_ || ' + marker
        for replacement in ('(!fused_executor_ || ', site + marker,
                            marker + '(!fused_executor_ || ', site.replace('ORIGINAL', 'EDIT')):
            with self.subTest(replacement=replacement):
                self.reject(path, site, replacement, lambda: sync.check_inputs(self.root))

    def test_envelopes(self):
        for name, body in [('reorder.cc', self.rendered), *[
                (file, ''.join('    ' + line + '\n' for line in self.decls[owner].splitlines()))
                for file, owner in [('io_loop.h', 'IoLoop'), ('ex_loop.h', 'ExLoop')]]]:
            path = self.core / name
            check = lambda: sync.base.update(path, body, False)
            check()
            for marker in (sync.base.BEGIN, sync.base.END):
                for replacement in ('', marker * 2, marker + '// edited\n', '\n' + marker):
                    with self.subTest(file=name, marker=marker, replacement=replacement):
                        self.reject(path, marker, replacement, check)

    def test_strict(self):
        path = self.core / 'strict_order_r7.inc'
        strict = sync.strict_envelope(self.rendered)
        sync.update_strict(path, strict, False)
        self.reject(path, 'do not edit.',
                    'manual edit.', lambda: sync.update_strict(path, strict, False))


if __name__ == '__main__':
    unittest.main()
