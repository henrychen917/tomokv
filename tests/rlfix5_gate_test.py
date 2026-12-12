#!/usr/bin/env python3
"""Exercise the real RL5 gate's fixture selection without starting any server."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class FixtureSelection(unittest.TestCase):
    def selection(self, *, release=0, split=0, build=0, fresh=0, external=''):
        source = (ROOT / 'tests/gate.sh').read_text()
        body = source[source.index('job_rlfix5(){'):source.index('\njob_rlfix3_info(){')]
        # Stop at the first row, before the oracle or any listener is started.
        mocks = r'''
py(){ return 0; }
cmp(){ return 0; }
tools/build_fresh.sh(){ return "$RELEASE_RC"; }
make(){
  case "$*" in *TOMO_SPLIT_BUILD=1*) return "$SPLIT_RC";; esac
  return "$FRESH_RC"
}
pausable(){
  printf '%s\n' "$@" > "$TMPDIR/build-argv"
  return "$BUILD_RC"
}
row_begin(){ printf '%s\n' "$unit_root"; exit 0; }
'''
        with tempfile.TemporaryDirectory(prefix='rlfix5-gate-') as directory:
            env = dict(os.environ, TMPDIR=directory, RUN_DIR=directory, PORT='21500',
                       RELEASE_RC=str(release), SPLIT_RC=str(split), BUILD_RC=str(build), FRESH_RC=str(fresh),
                       GATE_RLFIX5_UNITS=external, LC_ALL='C')
            result = subprocess.run(['bash', '-c', mocks + body + '\njob_rlfix5 monotonic'],
                                    cwd=ROOT, env=env, text=True, capture_output=True, check=True)
            if not external and release == 0 and split == 0:
                argv = (Path(directory) / 'build-argv').read_text().splitlines()
                self.assertIn('RLFIX5_BUILD_DIR=' + directory + '/rlfix5/counts', argv)
                self.assertIn('RLFIX5_REPORT_DIR=' + directory + '/rlfix5/reports', argv)
                self.assertIn('RLFIX5_STAMP=' + directory + '/rlfix5/scopes.stamp', argv)
                self.assertIn('-o', argv)
                self.assertEqual(argv[argv.index('-o') + 1], 'build/tomokv')
            selected = result.stdout.strip()
            return selected, directory + '/missing'

    def test_current_fixture(self):
        selected, missing = self.selection()
        self.assertEqual(selected, str(Path(missing).parent / 'rlfix5/counts/scopes/post'))

    def test_failed_build_rejects_old_fixture(self):
        actual, missing = self.selection(build=1)
        self.assertEqual(actual, missing)

    def test_stale_fixture_rejected(self):
        actual, missing = self.selection(fresh=1)
        self.assertEqual(actual, missing)

    def test_stale_release_rejected(self):
        actual, missing = self.selection(release=1)
        self.assertEqual(actual, missing)

    def test_stale_split_objects_rejected(self):
        actual, missing = self.selection(split=1)
        self.assertEqual(actual, missing)

    def test_explicit_pre_fixture(self):
        self.assertEqual(self.selection(external='/explicit/pre')[0], '/explicit/pre')


class ReleaseFreshness(unittest.TestCase):
    def check_graphs(self, strict_rc=0, default_rc=0):
        with tempfile.TemporaryDirectory(prefix='rlfix5-fresh-') as directory:
            make = Path(directory) / 'make'
            make.write_text('''#!/bin/bash
printf '%s\\n' "$*" >> "$CHECK_LOG"
case "$*" in
  *strict-engine-objects) exit "$STRICT_RC";;
  '-q -o strict-engine all') exit "$DEFAULT_RC";;
  *) exit 99;;
esac
''')
            make.chmod(0o755)
            log = Path(directory) / 'calls'
            env = dict(os.environ, PATH=directory + ':' + os.environ['PATH'],
                       CHECK_LOG=str(log), STRICT_RC=str(strict_rc),
                       DEFAULT_RC=str(default_rc), LC_ALL='C')
            result = subprocess.run(['tools/build_fresh.sh'], cwd=ROOT, env=env)
            return result.returncode, log.read_text().splitlines()

    def test_both_object_graphs_must_be_current(self):
        rc, calls = self.check_graphs()
        self.assertEqual(rc, 0)
        self.assertEqual(len(calls), 2)
        self.assertIn('TOMO_STRICT_ENGINE=1', calls[0])
        self.assertEqual(calls[1], '-q -o strict-engine all')

    def test_stale_strict_objects_rejected(self):
        rc, calls = self.check_graphs(strict_rc=1)
        self.assertEqual(rc, 1)
        self.assertEqual(len(calls), 1)

    def test_stale_default_objects_rejected(self):
        rc, calls = self.check_graphs(default_rc=1)
        self.assertEqual(rc, 1)
        self.assertEqual(len(calls), 2)


if __name__ == '__main__':
    unittest.main()
