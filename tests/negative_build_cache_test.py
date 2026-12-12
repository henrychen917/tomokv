#!/usr/bin/env python3
"""Cached mutant images must reject changed sources, fixtures and executable bytes."""
from contextlib import ExitStack
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import rl12pub_controls
import rl12strictfix_controls

ROOT = Path(__file__).resolve().parents[1]


class NegativeBuildCache(unittest.TestCase):
    def exercise(self, module, mutation):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as directory, ExitStack() as stack:
            root = Path(directory)
            for name in ('src', 'tests', 'third_party'):
                (root / name).mkdir()
            (root / 'Makefile').write_text('fixture build recipe\n')
            (root / 'src/fixture.cc').write_text('int guarded = 1;\n')
            (root / 'tests/fixture.inc').write_text('fixture assertion\n')
            stack.enter_context(patch.object(module, 'ROOT', root))
            stack.enter_context(patch.object(module, 'CONTROLS', {
                'fixture': [('src/fixture.cc', 'int guarded = 1;', 'int guarded = 0;')]}))
            stack.enter_context(patch.object(module, 'recipes', return_value=(
                [['fake-compiler', '-o', 'build/unit']], 'build/unit')))

            def compile_image(command, *, cwd, **kwargs):
                output = Path(cwd) / command[-1]
                output.parent.mkdir(parents=True, exist_ok=True)
                output.write_bytes(b'compiled mutant image')
                return SimpleNamespace(returncode=0)

            compiler = stack.enter_context(patch.object(module.subprocess, 'run', side_effect=compile_image))
            binary = module.build('fixture')
            self.assertEqual(compiler.call_count, 1)
            self.assertIn('int guarded = 0;', (binary.parents[1] / 'src/fixture.cc').read_text())
            compiler.reset_mock()
            if mutation in ('src/fixture.cc', 'tests/fixture.inc', 'Makefile'):
                with (root / mutation).open('a') as output:
                    output.write('changed\n')
            elif mutation == 'image':
                binary.write_bytes(b'wrong image')
            elif mutation == 'missing':
                binary.unlink()
            if mutation == 'none':
                self.assertEqual(module.build('fixture', cached_only=True), binary)
            else:
                with self.assertRaisesRegex(RuntimeError, 'fresh negative-control build required'):
                    module.build('fixture', cached_only=True)
            compiler.assert_not_called()

    def test_current_image_and_each_stale_input(self):
        for module in (rl12pub_controls, rl12strictfix_controls):
            for mutation in ('none', 'src/fixture.cc', 'tests/fixture.inc', 'Makefile', 'image', 'missing'):
                with self.subTest(module=module.__name__, mutation=mutation):
                    self.exercise(module, mutation)


if __name__ == '__main__':
    unittest.main()
