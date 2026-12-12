#!/usr/bin/env python3
"""Server-less negative controls for the release gate's verdict logic.

These deliberately poison valid evidence. Run manually while developing the harness; they
do not add ledger rows or replace the live feature/performance cells.
"""
import contextlib
from concurrent.futures import ThreadPoolExecutor
import copy
import io
import json
import os
import queue
from pathlib import Path
import shlex
import shutil
import signal
import stat
import sys
import time
import tempfile
import subprocess
import unittest
from unittest.mock import patch
from types import SimpleNamespace

import feature_gate as feature
import perf_gate as perf


def feature_evidence():
    knobs = {'thread-mode': '2s', 'read-local': 1, 'reorder': 1,
             'flip-auto': 1, 'atomic': 1, 'key-lb': 1, 'client-lb': 1}
    keys = ('atomic_groups',
            'tomokv_keylb_ticks', 'tomokv_keylb_bucket_moves', 'tomokv_clientlb_moves',
            'flipctl_forced_triggers', 'flipctl_triggers')
    before = {key: '0' for key in keys}
    before.update(reorder='0', reorder_retired='1', read_local_active_threads='1',
                  tomokv_keylb_bucket_weight_spread_current='0',
                  tomokv_clientlb_weight_spread_current='0',
                  read_local_thread_0='role=ifid,shards=0,active=1,hits_total=0,mget_hits_total=0',
                  read_local_thread_1='role=ex,shards=16,active=0,hits_total=0,mget_hits_total=0')
    after = dict(before, **{key: '10' for key in keys})
    after['read_local_thread_0'] = 'role=ifid,shards=0,active=1,hits_total=9,mget_hits_total=8'
    after['tomokv_keylb_bucket_weight_spread_current'] = '3'
    after['tomokv_clientlb_weight_spread_current'] = '4'
    return before, after, knobs


def perf_evidence():
    row = dict(thread_mode='2s', read_local='0', atomic='1', flip_auto='0', reorder='0',
               keyspace_misses='0', rejected_connections='0', send_errors='0', peer_aborts='0',
               read_local_hits='0', read_local_mget_local_hits='0', cmdstat_get='calls=100')
    thread = dict(role='ex', clients=0, ops=100, busy_ns=1000, idle_ns=1000)
    before = dict(info=row, lb={'threads': {0: thread}}, dbsize=1000,
                  midpoint_ns=1000000000, collection_ns=1000)
    after = copy.deepcopy(before)
    after.update(midpoint_ns=2000000000)
    after['info']['cmdstat_get'] = 'calls=1000100'
    after['lb']['threads'][0].update(ops=1000100, busy_ns=999001000, idle_ns=1001000)
    return before, after


class FeatureFailures(unittest.TestCase):
    def test_r7_requires_fresh_permutations_and_disabled_storage_is_absent(self):
        b, a, knobs = feature_evidence()
        fields = ('reorder_batches', 'reorder_multi_client_runs', 'reorder_permuted_runs')
        for row, value in ((b, '0'), (a, '10')):
            row.update(reorder='1', reorder_retired='0', reorder_max_batch='32', schedule_stats_threads='2')
            row.update({field: value for field in fields})
        feature.check_activity(b, a, knobs, 2, True)
        for field in fields:
            broken = dict(a, **{field: b[field]})
            with self.subTest(field=field), self.assertRaises(AssertionError):
                feature.check_activity(b, broken, knobs, 2, True)
        with self.assertRaises(AssertionError):
            feature.check_activity(b, a, dict(knobs, reorder=0), 2, True)
        from abba_workloads import require_workload_witness
        cell = SimpleNamespace(op='REORDER', reorder=0, mode='2s')
        before = {'cmdstat_get': 'calls=10', 'cmdstat_bitcount': 'calls=10'}
        after = {'cmdstat_get': 'calls=100', 'cmdstat_bitcount': 'calls=20'}
        off = dict(reorder='0', reorder_retired='0')
        evidence = require_workload_witness(cell, before, after, off, off)
        self.assertEqual(evidence['reorder_witness'], 'R7 disabled, FIFO')
        with self.assertRaises(RuntimeError):
            require_workload_witness(cell, before, after, off,
                                     dict(off, reorder_permuted_runs='0'))
        cell.reorder = 1
        with self.assertRaises(RuntimeError):
            require_workload_witness(cell, before, after, off, off)

    def test_full_inventory_and_values(self):
        feature.inventory('8-15', '6:2')
        self.assertEqual(len(feature.CELLS), 23)
        self.assertEqual(sum(cell.endswith('-1') and cell.startswith('1s-')
                             for cell in feature.MATRIX), 8)
        saved = feature.MATRIX
        try:
            feature.MATRIX = saved[:-1]
            with self.assertRaisesRegex(AssertionError, 'lost a row'):
                feature.inventory('8-15', '6:2')
        finally:
            feature.MATRIX = saved

    def test_every_enabled_witness_must_fire(self):
        b, a, knobs = feature_evidence()
        feature.check_activity(b, a, knobs, 2, True)
        for key in ('atomic_groups',
                    'tomokv_keylb_ticks', 'flipctl_forced_triggers',
                    'tomokv_keylb_bucket_weight_spread_current', 'tomokv_clientlb_weight_spread_current'):
            with self.subTest(key=key), self.assertRaises(AssertionError):
                feature.check_activity(b, dict(a, **{key: '0'}), knobs, 2, True)

    def test_retired_overlap_fields_are_rejected(self):
        b, a, knobs = feature_evidence()
        feature.check_activity(b, a, knobs, 2, True)
        for key in ('overlap', 'overlap_enabled', 'overlap_schedule',
                    'overlap_passes', 'overlap_interleaved_passes'):
            with self.subTest(key=key), self.assertRaisesRegex(AssertionError, 'retired overlap'):
                feature.check_activity(b, dict(a, **{key: '0'}), knobs, 2, True)

    def test_reorder_off_has_no_schedule_storage(self):
        b, a, knobs = feature_evidence()
        knobs.update({'reorder': 0})
        feature.check_activity(b, a, knobs, 2, True)
        with self.assertRaisesRegex(AssertionError, 'schedule counters'):
            feature.check_activity(b, dict(a, schedule_stats_threads='2'), knobs, 2, True)
        missing = dict(a)
        del missing['reorder_retired']
        with self.assertRaisesRegex(AssertionError, 'missing reorder capability'):
            feature.check_activity(b, missing, knobs, 2, True)
        from abba_workloads import require_workload_witness
        tail = SimpleNamespace(op='REORDER', reorder=0, mode='1s')
        calls_before = {'cmdstat_get': 'calls=10', 'cmdstat_bitcount': 'calls=10'}
        calls_after = {'cmdstat_get': 'calls=100', 'cmdstat_bitcount': 'calls=20'}
        witness = require_workload_witness(tail, calls_before, calls_after, b, a)
        self.assertEqual(witness['reorder_witness'], 'retired, no-op')
        with self.assertRaisesRegex(RuntimeError, 'live legacy'):
            require_workload_witness(tail, calls_before, calls_after, {}, {})

    def test_reader_roles_and_each_hit_counter(self):
        b, a, knobs = feature_evidence()
        for old, new in (('active=1', 'active=0'), ('hits_total=9', 'hits_total=0'),
                         ('mget_hits_total=8', 'mget_hits_total=0')):
            poisoned = dict(a)
            poisoned['read_local_thread_0'] = poisoned['read_local_thread_0'].replace(old, new)
            with self.subTest(new=new), self.assertRaises(AssertionError):
                feature.check_activity(b, poisoned, knobs, 2, True)
        poisoned = dict(a)
        poisoned['read_local_thread_1'] = poisoned['read_local_thread_1'].replace('hits_total=0', 'hits_total=1')
        with self.assertRaisesRegex(AssertionError, 'nonreader'):
            feature.check_activity(b, poisoned, knobs, 2, True)

    def test_disabled_features_cannot_fire(self):
        b, a, knobs = feature_evidence()
        for key in ('atomic', 'key-lb', 'client-lb', 'flip-auto'):
            with self.subTest(key=key), self.assertRaises(AssertionError):
                feature.check_activity(b, a, dict(knobs, **{key: 0}), 2, True)


class PerformanceFailures(unittest.TestCase):
    def test_saturation_is_per_thread_and_p32_only(self):
        b, a = perf_evidence()
        result = perf.summarize_window(b, a, 'GET-p32-2s-rl0', 1000)
        result.update(cell='GET-p32-2s-rl0', instances=2, generator_max_cpu=.2)
        perf.capacity(result)
        # A busy peer must not hide an idle executor in a role-average percentage.
        b['lb']['threads'][1] = dict(b['lb']['threads'][0])
        a['lb']['threads'][1] = dict(a['lb']['threads'][0], busy_ns=1001000, idle_ns=999001000)
        result = perf.summarize_window(b, a, 'GET-p32-2s-rl0', 1000)
        result.update(cell='GET-p32-2s-rl0', instances=2, generator_max_cpu=.2)
        with self.assertRaisesRegex(AssertionError, 'could not saturate'):
            perf.capacity(result)
        result['cell'] = 'GET-p1-2s-rl0'
        perf.capacity(result)  # p1 must NOT inherit the p32 assertion.
        result['generator_max_cpu'] = .5
        perf.p1_validity(result, 64)
        result['generator_max_cpu'] = .99
        with self.assertRaisesRegex(AssertionError, 'headroom'):
            perf.p1_validity(result, 64)

    def test_population_counter_and_clock_tripwires(self):
        for mutation in ('empty', 'miss', 'no_work', 'frozen', 'missing_busy'):
            b, a = perf_evidence()
            if mutation == 'empty':
                a['dbsize'] = 0
            elif mutation == 'miss':
                a['info']['keyspace_misses'] = '1'
            elif mutation == 'no_work':
                a['info']['cmdstat_get'] = b['info']['cmdstat_get']
            elif mutation == 'frozen':
                a['lb']['threads'] = copy.deepcopy(b['lb']['threads'])
            else:
                del a['lb']['threads'][0]['busy_ns']
            with self.subTest(mutation=mutation), self.assertRaises((AssertionError, KeyError)):
                perf.summarize_window(b, a, 'GET-p32-2s-rl0', 1000)

    def test_null_derivation_rejects_noisy_or_non_null_experiments(self):
        samples = [dict(rate=1000000 + i % 2 * 1000, instances=2,
                        binary_sha256='same', timing_uncertainty=.00001) for i in range(12)]
        bound = perf.null_bound(samples)
        self.assertGreater(bound['loss_fraction'], .0009)
        self.assertLess(bound['loss_fraction'], .002)
        reference = dict(rate=1000000, bound=bound)
        perf.compare_rate('GET-p32-2s-rl0', 1000000, reference)
        with self.assertRaisesRegex(AssertionError, 'regression'):
            perf.compare_rate('GET-p32-2s-rl0', 980000, reference)
        samples[3]['rate'] *= .9
        with self.assertRaisesRegex(AssertionError, '2% box law'):
            perf.null_bound(samples)
        samples[3]['binary_sha256'] = 'different'
        with self.assertRaisesRegex(AssertionError, 'different binaries'):
            perf.null_bound(samples)

    def test_adjacent_null_pairs_cannot_hide_drift(self):
        # Each adjacent pair is exactly equal, but the experiment drifts by 5% overall.
        samples = [dict(rate=1000000 * (1 + .01 * (i // 2)), instances=2,
                        binary_sha256='same', timing_uncertainty=.00001) for i in range(12)]
        with self.assertRaisesRegex(AssertionError, '2% box law'):
            perf.null_bound(samples)

    def test_ladder_requires_both_saturation_and_plateau(self):
        with tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parent.parent / 'build') as tmp:
            for case in ('idle', 'gaining', 'p1'):
                cell = 'GET-p1-2s-rl0' if case == 'p1' else 'GET-p32-2s-rl0'
                args = SimpleNamespace(output=str(Path(tmp) / case), max_instances=4)
                reference = dict(rate=1000000, bound=dict(log_bound=.001, loss_fraction=.001))
                def fake_trial(args, cell, instances, tag):
                    return dict(cell=cell, instances=instances, saturated=case == 'gaining',
                                minimum_busy=1.0 if case == 'gaining' else .01,
                                generator_max_cpu=.2,
                                rate=1000000 * (instances if case == 'gaining' else 1))
                with patch.object(perf, 'trial', fake_trial), contextlib.redirect_stdout(io.StringIO()):
                    result = perf.collect(args, cell, reference)
                self.assertEqual(len(result['ladder']), 4)
                self.assertEqual(result['verdict'], 'ok' if case == 'p1' else 'FAIL')
                if case != 'p1':
                    self.assertIn('could not saturate / establish generator plateau', result['reason'])

    def test_missing_and_unarmed_refs_exit_three_loudly(self):
        # TemporaryDirectory is inside the worktree as required for this project.
        with tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parent.parent / 'build') as tmp:
            path = Path(tmp) / 'refs.json'
            for exists in (False, True):
                if exists:
                    path.write_text(json.dumps({'schema': 1, 'armed': False, 'reason': 'test'}))
                output = io.StringIO()
                with contextlib.redirect_stdout(output), self.assertRaises(SystemExit) as exc:
                    perf.load_reference(path)
                self.assertEqual(exc.exception.code, 3)
                self.assertIn('UNARMED', output.getvalue())

    def test_reference_cannot_omit_cells(self):
        with tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parent.parent / 'build') as tmp:
            path = Path(tmp) / 'refs.json'
            path.write_text(json.dumps({'schema': 1, 'armed': True, 'cells': {}}))
            with self.assertRaisesRegex(AssertionError, 'incomplete'):
                perf.load_reference(path)


class CorrectnessBudgetWiring(unittest.TestCase):
    def test_watchdogs_use_fixed_or_explicit_budgets_including_contextual_rows(self):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        helpers = gate[gate.index('say(){'):gate.index('\nledger_labels(){')]
        labels = ['Redis 7.4 differential matrix',
                  'Redis 7.4 differential matrix (armed fused + read-local)',
                  'mode equivalence part (all execution modes and knobs)', 'torture battery']
        labels += [f'Redis 7.4 differential part ({mode}, atomic {atomic})'
                   for mode in ('split', 'armed fused') for atomic in (0, 1)]
        cases = [(label, '') for label in labels]
        cases.append(('ABBA comparison + saturation negative controls', 'with-scheduler-controls'))
        cases.append(('at412 T6', ''))
        cases.append(('strictfix: every seeded defect fails its exact negative-control witness', ''))
        release_budgets = {
            'ASAN build': (1260,
                'gatefix28-rel12-5f7be975fc-2026-12-12-1907-898.94s-plus-40pct-rounded-'
                'includes-split-asan-since-gatefix23-B6'),
            'ACLKEYS3 last-owner-task wake': (1020,
                'gatefix28-rel12-5f7be975fc-2026-12-12-1907-710.85s-plus-40pct-rounded'),
            'strict default: function diff to the pre-split default 504a9967e1 '
            '(every changed function listed), negative-control; I-2 layouts, I-3 wire and INFO': (1020,
                'gatefix28-rel12-5f7be975fc-2026-12-12-1907-694.32s-plus-40pct-rounded'),
            'build dependency: make build/rl12strictfix/negative-build': (1560,
                'gatefix28-proof-2026-12-13-gate-run.mr4JRj-960.87s-cold-build-plus-40pct-'
                'rounded-1380s-max-consumer-1113.87s-end-to-end-1560s-floor'),
        }
        cases.extend((label, '') for label in release_budgets)
        stub = r'''
set -u
ROW_PLAN="$TMPDIR/plan.json"
quiet_wait(){ :; }
row_clock(){ ROW_NOW=100; }
row_watch(){ printf 'WATCH\t%s\t%s\n' "$ROW_TIMEOUT" "$ROW_BASIS"; }
row_begin "$FIXTURE_LABEL" "$FIXTURE_CONTEXT"
'''
        with tempfile.TemporaryDirectory(dir=root / 'build') as tmp:
            for label, context in cases:
                for basis, limit, expected in (('own-row-history', 456, 900), ('fixture', 1800, 1800),
                                               ('no-history-conservative-default', 900, 900)):
                    with self.subTest(label=label, context=context, basis=basis):
                        if label == 'ABBA comparison + saturation negative controls':
                            expected = 840
                        if label == 'at412 T6':
                            expected = 2400
                        if label.startswith('strictfix: every seeded defect'):
                            expected = 1560
                        if label in release_budgets:
                            expected = release_budgets[label][0]
                        plan = dict(schema=1, defaults=dict(fallback_seconds=900), rows={label: dict(
                            timeout_seconds=limit, median_seconds=114, basis=basis)})
                        (Path(tmp) / 'plan.json').write_text(json.dumps(plan))
                        result = subprocess.run(['bash', '-c', helpers + stub], cwd=root,
                            env=dict(os.environ, TMPDIR=tmp, FIXTURE_LABEL=label, FIXTURE_CONTEXT=context),
                            text=True, capture_output=True, timeout=5)
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                        self.assertIn(f'WATCH\t{expected}\t', result.stdout)
                        if label in release_budgets:
                            self.assertIn(f'WATCH\t{expected}\t{release_budgets[label][1]}', result.stdout)
                        if label == 'ABBA comparison + saturation negative controls':
                            self.assertIn('WATCH\t840\tabba-selftest-gatefix26-2026-12-12-589.78s-plus-40pct-rounded',
                                          result.stdout)
                        if label == 'at412 T6':
                            self.assertIn('WATCH\t2400\tat412-T6-75-storms-30.5s-each', result.stdout)
                        if label.startswith('strictfix: every seeded defect'):
                            self.assertIn('WATCH\t1560\tstrictfix-negative-1113.87s-end-to-end-plus-'
                                          '40pct-rounded', result.stdout)


class LedgerWiring(unittest.TestCase):
    instrument_helpers = ('tests/abbagate.py', 'tests/gate_quiet.py', 'tests/gate_measurements.py',
                          'tests/gate_receipt.py', 'tests/abba_instrument.py',
                          'tests/background_environment_test.py', 'tests/gate_history.py',
                          'tests/gate_process_test.py', 'tests/gates_test.py', 'tests/gate_subset_test.py',
                          'tests/negative_build_cache_test.py', 'tests/blockfix4_arming_test.py',
                          'tests/redis_tcl_test.py',
                          'tests/wb_policy.py', 'tests/lb_stationary.py', 'tests/netio.py',
                          'tests/gateprod.py', 'tests/tailgen_stall.py')

    def run_block(self, kind, rc=0, abba_rc=0, abba_helper='', cells=None):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        if kind == 'feature':
            start = gate.index('# ---- A. mandatory feature')
            # This fixture owns the feature matrix and comparator row. Multidb
            # has its own verdict control below; including its later collectors
            # made the round-1 addition fail here as an unknown stub job.
            marker = '\ncollect_job abba_selftest\n'
            end = gate.index(marker, start) + len(marker)
            self.assertLess(end, gate.index('if [ "$TIER" = quick ]; then'))
        else:
            marker = gate.index('# ---- B. mandatory headline performance')
            start = gate.index('python3 tests/gateprod.py --run "${ABBA_ARGS[@]}" --output "$ABBA_OUTPUT" &\n', marker)
            end = gate.index('\nesac', start) + len('\nesac')
        definitions = ''
        if kind == 'feature':
            definitions = gate[gate.index('job_feature_cell(){'):gate.index('job_asan_batteries(){')]
        # Execute the production shell verdict branches, replacing only the CPU-work boundary.
        # In the quick block the 23 feature rows and ABBA self-test remain separate assertions.
        prelude = '''PASS=0
FAIL=0
CORES=8-15
PORT=19000
CANDIDATE_BINARY=/unused
GATE_RATIO=6:2
ABBA_ARGS=()
ABBA_OUTPUT="$TMPDIR/abba"
FEATURE_OUTPUT="$GATE_FEATURE_OUTPUT"
collect_job(){
  case "$1" in
    feature-cell-*) job_feature_cell "$1";;
    abba_selftest) job_abba_selftest;;
    *) return 90;;
  esac
}
py(){
  # Feature failures and the shared comparator controls are independent rows.
  # New control helpers must not accidentally inherit the feature-cell verdict.
  case "$1" in
    tests/feature_gate.py) return "$WIRE_RC";;
    tests/abbagate.py|tests/gate_quiet.py|tests/gate_measurements.py|tests/gate_receipt.py|tests/abba_instrument.py|tests/background_environment_test.py|tests/gate_history.py|tests/gate_process_test.py|tests/gates_test.py|tests/gate_subset_test.py|tests/negative_build_cache_test.py|tests/blockfix4_arming_test.py|tests/redis_tcl_test.py|tests/wb_policy.py|tests/lb_stationary.py|tests/netio.py|tests/gateprod.py|tests/tailgen_stall.py)
      printf '%s\\n' "$1" >> "$WIRE_CONTROLS"
      if [ -z "$WIRE_ABBA_HELPER" ] || [ "$1" = "$WIRE_ABBA_HELPER" ]; then
        return "$WIRE_ABBA_RC"
      fi
      return 0;;
    *) return 90;;
  esac
}
python3(){
  # The block now calls python3 twice: the tier, then tests/abba_simple.py to decide the row.
  # Record the TIER's argv (what this harness is asserting about) and let the simple check run
  # for real against the fixture results.json, so the row's verdict is exercised end to end.
  if [ "$1" = tests/abba_simple.py ]; then command python3 "$@"; return $?; fi
  if [ "$WIRE_KIND" = performance ]; then
    printf '%s\\0' "$@" > "$WIRE_ARGV"
  fi
  return "$WIRE_ABBA_RC"
}
quiet_wait(){ :; }
row_begin(){ :; }
ok(){ printf 'ok\\t%s\\t\\n' "$1" >> "$WIRE_LEDGER"; }
bad(){ printf 'FAIL\\t%s\\t%s\\n' "$1" "${2:-}" >> "$WIRE_LEDGER"; }
say(){ :; }
'''
        with tempfile.TemporaryDirectory(dir=root / 'build') as directory:
            ledger = Path(directory) / 'rows.tsv'
            env = dict(os.environ, WIRE_RC=str(rc), WIRE_ABBA_RC=str(abba_rc),
                       WIRE_LEDGER=str(ledger), TMPDIR=directory, GATE_FEATURE_OUTPUT=directory,
                       WIRE_KIND=kind, WIRE_ARGV=str(Path(directory) / 'argv'),
                       WIRE_ABBA_HELPER=abba_helper, WIRE_CONTROLS=str(Path(directory) / 'controls'))
            if kind == 'performance':
                # The row's verdict now comes from tests/abba_simple.py reading this file, so the
                # fixture must exist: a clean comparison by default, or whatever the caller plants.
                abba_dir = Path(directory) / 'abba'
                abba_dir.mkdir(parents=True, exist_ok=True)
                clean = [{"cell": {"id": "c1", "depth": 32},
                          "rounds": [{"runs": [{"arm": a, "rate": 100.0} for a in ('A', 'B', 'B', 'A')]}]}]
                (abba_dir / 'results.json').write_text(json.dumps({"cells": cells if cells is not None else clean}))
            subprocess.run(['taskset', '-c', str(min(os.sched_getaffinity(0))), 'bash', '-uc',
                            prelude + definitions + gate[start:end]], cwd=root, env=env,
                           text=True, capture_output=True, check=True, timeout=10)
            if kind == 'feature':
                helpers = list(self.instrument_helpers)
                # Every independent control must run, including after a failure.
                # The callers still require the aggregate row to fail for every
                # nonzero helper result; later successes cannot erase it.
                self.assertEqual((Path(directory) / 'controls').read_text().splitlines(), helpers)
            if kind == 'performance':
                argv = (Path(directory) / 'argv').read_bytes().decode().rstrip('\0').split('\0')
                self.assertEqual(argv, ['tests/gateprod.py', '--run', '--output', str(Path(directory) / 'abba')])
            # A block that emits no row leaves no ledger file; that is the empty ledger.
            if not ledger.exists():
                return []
            return [line.split('\t') for line in ledger.read_text().splitlines()]

    def test_feature_rows_precede_quick_exit(self):
        for rc in (0, 1, 3):
            with self.subTest(rc=rc):
                rows = self.run_block('feature', rc)
                self.assertEqual([row[1] for row in rows[:-1]], ['feature ' + cell for cell in feature.CELLS])
                self.assertEqual([row[0] for row in rows[:-1]], ['FAIL' if rc else 'ok'] * 23)
                self.assertEqual(rows[-1][:2], ['ok', 'ABBA comparison + saturation negative controls'])

    def test_quick_abba_self_test_is_one_independent_failure_row(self):
        for rc in (1, 3):
            rows = self.run_block('feature', abba_rc=rc)
            self.assertEqual([row[0] for row in rows], ['ok'] * 23 + ['FAIL'])
            self.assertEqual(rows[-1][1], 'ABBA comparison + saturation negative controls')

    def test_multidb_rows_fail_independently(self):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        body = gate[gate.index('job_multidb(){'):gate.index('\nunit_ready(){')]
        stub = r'''
set -u
CANDIDATE_BINARY=/unused; PORT=19000; SRVLOG=/unused; CORES=112-119
row_begin(){ :; }
unit_ready(){ return "$UNIT_RC"; }
boot(){ return "$BOOT_RC"; }
boot_fused(){ boot; }
stop(){ :; }
ok(){ printf 'ok\n'; }
bad(){ printf 'FAIL\n'; }
py(){
  case "$1" in
    tests/mdbqsbr_live.py) return "$LIVE_RC";;
    tests/multidb.py) return "$MULTIDB_RC";;
    tests/multidb_serial.py) return "$SERIAL_RC";;
    tests/aclkeys_wake_state.py) return "$WAKE_RC";;
    *) return 90;;
  esac
}
'''
        for mode in ('1s', '2s'):
            # The wake row boots afresh and does not depend on unit_ready or the
            # earlier scripts. BOOT_RC applies to both of the independent boots.
            for boot, multidb, serial, live, unit, wake, wanted in (
                    (0, 0, 0, 0, 0, 0, ['ok', 'ok', 'ok']),
                    (1, 0, 0, 0, 0, 0, ['FAIL', 'FAIL', 'FAIL']),
                    (0, 1, 0, 0, 0, 0, ['FAIL', 'ok', 'ok']),
                    (0, 0, 1, 0, 0, 0, ['ok', 'FAIL', 'ok']),
                    (0, 0, 0, 1, 0, 0, ['FAIL', 'ok', 'ok']),
                    (0, 0, 0, 3, 0, 0, ['FAIL', 'ok', 'ok']),
                    (0, 0, 0, 0, 1, 0, ['FAIL', 'ok', 'ok']),
                    (0, 0, 0, 0, 0, 1, ['ok', 'ok', 'FAIL']),
                    (0, 0, 0, 0, 0, 3, ['ok', 'ok', 'FAIL'])):
                with self.subTest(mode=mode, boot=boot, multidb=multidb, serial=serial,
                                  live=live, unit=unit, wake=wake), \
                     tempfile.TemporaryDirectory(dir=root / 'build') as tmp:
                    env = dict(os.environ, TMPDIR=tmp, BOOT_RC=str(boot),
                               MULTIDB_RC=str(multidb), SERIAL_RC=str(serial),
                               LIVE_RC=str(live), UNIT_RC=str(unit), WAKE_RC=str(wake))
                    result = subprocess.run(['bash', '-c', stub + body +
                                             f'\njob_multidb multidb-{mode}-0-0\n'],
                                            cwd=root, env=env, text=True, capture_output=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout.splitlines(), wanted)

    def test_each_instrument_helper_failure_reaches_the_same_gate_row(self):
        # Every helper must be dispatched and propagate both failure and skip status. A
        # newly included scheduler suite must not be hidden behind a permanently red stub.
        for helper in self.instrument_helpers:
            for rc in (1, 3):
                with self.subTest(helper=helper, rc=rc):
                    rows = self.run_block('feature', abba_rc=rc, abba_helper=helper)
                    self.assertEqual([row[0] for row in rows], ['ok'] * 23 + ['FAIL'])
                    self.assertEqual(rows[-1][1], 'ABBA comparison + saturation negative controls')

    def test_headline_abba_emits_zero_scored_rows(self):
        # Headline reporting contributes no correctness row at any exit status.
        # Full/push/release certification separately requires a trusted comparison
        # and rc=0; gate_receipt's controls exercise that stronger condition.
        for rc in (0, 1, 2, 3):
            with self.subTest(rc=rc):
                rows = self.run_block('performance', abba_rc=rc)
                self.assertEqual(rows, [])


class QuietShellPreflight(unittest.TestCase):
    def run_check(self, *, listener='', busy_selected=False, busy_elsewhere=False, missing_selected=False):
        root = Path(__file__).resolve().parents[1]
        script = (root / 'tools/quietcheck.sh').read_text()
        # Keep the production ss decision and /proc/stat selection. Substitute only
        # the operating-system observations; tests must never wait for a quiet box.
        script = script.replace('/proc/stat;', '"$WIRE_STAT";')
        with tempfile.TemporaryDirectory(dir=root / 'build') as temporary:
            directory = Path(temporary)
            before = ''.join(f'cpu{cpu} 0 0 0 100 0 0 0 0\n' for cpu in range(4))
            after = ''.join(
                f'cpu{cpu} {100 if (busy_selected if cpu >= 2 else busy_elsewhere) else 0}'
                f' 0 0 {100 if (busy_selected if cpu >= 2 else busy_elsewhere) else 200} 0 0 0 0\n'
                for cpu in range(4))
            if missing_selected:
                after = '\n'.join(line for line in after.splitlines() if not line.startswith('cpu3 ')) + '\n'
            (directory / 'stat').write_text(before)
            (directory / 'after').write_text(after)
            env = dict(os.environ, WIRE_STAT=str(directory / 'stat'),
                       WIRE_AFTER=str(directory / 'after'), WIRE_LISTENER=listener)
            stub = '''ss(){
  [ "$*" = '-H -ltn sport = :19000' ] || return 87
  printf '%s' "$WIRE_LISTENER"
}
sleep(){ cp "$WIRE_AFTER" "$WIRE_STAT"; }
'''
            return subprocess.run(['bash', '-uc', stub + script, 'quietcheck.sh', '2-3', '19000'],
                                  cwd=root, env=env, text=True, capture_output=True, timeout=5)

    def test_listener_without_visible_pid_refuses_intended_port(self):
        result = self.run_check(listener='LISTEN 0 128 0.0.0.0:19000 0.0.0.0:*')
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn('port 19000 already listening', result.stderr)

    def test_only_selected_cores_contribute_cpu_activity(self):
        idle = self.run_check(busy_elsewhere=True)
        self.assertEqual(idle.returncode, 0, idle.stderr)
        busy = self.run_check(busy_selected=True)
        self.assertEqual(busy.returncode, 2, busy.stderr)
        self.assertIn('cpu2=100%', busy.stderr)
        self.assertIn('cpu3=100%', busy.stderr)

    def test_missing_selected_cpu_cannot_claim_quiet(self):
        result = self.run_check(missing_selected=True)
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('missing selected CPU counters', result.stderr)


class NICPrerequisites(unittest.TestCase):
    def run_section(self, *, override=None, override_kind='executable', system='executable',
                    tree='executable', missing='', link_rc=0, rate='1000', kernel='fixture-running'):
        root = Path(__file__).resolve().parents[1]
        gate = (root / 'tests/gate.sh').read_text()
        start = gate.index('# ---- 5. full tier: NIC regression cells vs pinned refs')
        section = gate[start:gate.index('\nphase end', start)]
        say = next(line for line in gate.splitlines() if line.startswith('say(){'))
        # Execute the real section and verdict, including the ordinary informational
        # printer. Only host observations and NIC work are fake; no namespace is touched.
        stub = r'''
PORT=25000; PERF_SERVER_CORES=96-103; PERF_LOAD_CORES=104-111; CANDIDATE_BINARY=/unused-server
candidate_identity(){ :; } # the candidate guard has its own failure controls
ROW_ID=
[(){
  if [[ $# = 3 && ( $1 = -f || $1 = -x ) && $2 = /usr/bin/redis-cli ]]; then
    case "$1:$WIRE_SYSTEM" in -f:executable|-f:nonexecutable|-x:executable|-x:directory) return 0;; esac
    return 1
  fi
  builtin [ "$@"
}
uname(){ printf '%s\n' "$WIRE_KERNEL"; }
row_begin(){ printf 'begin\n' >> "$TMPDIR/events"; }
row_unwatch(){ printf 'unwatch\n' >> "$TMPDIR/events"; }
ok(){ printf 'ok\n' >> "$TMPDIR/rows"; say "$1" ok; }
bad(){ printf 'FAIL\n' >> "$TMPDIR/rows"; say "$1" FAIL; }
sudo(){ echo 'unexpected NIC access' >&2; exit 98; }
python3(){
  # Resource remapping is outside this test: feed the synthetic reference row
  # through unchanged. The production -3% comparison still executes below.
  if [ "${4:-}" = tests/gate_refs.txt ]; then cat "$4";
  else command "$WIRE_PYTHON" "$@"; fi
}
'''
        niclib = r'''
NIC_SRV_IP=10.200.0.2
nic_assert_link(){
  printf 'link\n' >> "$TMPDIR/events"
  [ "$WIRE_LINK_RC" = 0 ] && return 0
  printf '  LINK-FAIL fixture link unavailable\n'
  return "$WIRE_LINK_RC"
}
nic_kill_srv(){ :; }
nic_tune(){ :; }
nic_boot(){
  printf '%s\n' "$NIC_CLI_BIN" >> "$TMPDIR/clients"
  printf '%s\0' "$@" > "$TMPDIR/boot-argv"
}
nic_memtier(){ printf 'Totals %s\n' "$WIRE_RATE"; }
'''
        with tempfile.TemporaryDirectory(prefix='nic-prereqs-', dir=root / 'build') as temporary:
            directory = Path(temporary)
            (directory / 'tests').mkdir()
            if missing != 'niclib':
                (directory / 'tests/niclib.sh').write_text(niclib)
            if missing != 'refs':
                (directory / 'tests/gate_refs.txt').write_text(
                    '# kernel: fixture-pinned\nfixture 96-103 6:2 16 1 104-111 8 32 0:1 1000\n')
            explicit = directory / 'client override'
            fallback = directory / 'Redis tree/src/redis-cli'
            for path, kind in ((explicit, override_kind), (fallback, tree)):
                path.parent.mkdir(parents=True, exist_ok=True)
                if kind == 'directory':
                    path.mkdir()
                elif kind != 'missing':
                    path.write_text('#!/bin/sh\nexit 99\n')
                    path.chmod(0o755 if kind == 'executable' else 0o644)
            for name in ('events', 'rows', 'clients'):
                (directory / name).touch()
            env = dict(os.environ, TMPDIR=temporary, REDIS74_ROOT=str(fallback.parents[1]),
                       WIRE_SYSTEM=system, WIRE_LINK_RC=str(link_rc), WIRE_RATE=rate,
                       WIRE_KERNEL=kernel, WIRE_PYTHON=sys.executable)
            env.pop('GATE_NIC_CLI', None)
            if override is not None:
                env['GATE_NIC_CLI'] = str(explicit) if override else ''
            result = subprocess.run(['bash', '-uc', say + '\n' + stub + section +
                                     '\nprintf "%s\\n" "$NIC_CHECKED" > "$TMPDIR/checked"\n'],
                                    cwd=directory, env=env, text=True, capture_output=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(result.stderr, '')
            return SimpleNamespace(stdout=result.stdout, explicit=str(explicit), fallback=str(fallback),
                checked=int((directory / 'checked').read_text()),
                boot_argv=((directory / 'boot-argv').read_bytes().decode().rstrip('\0').split('\0')
                           if (directory / 'boot-argv').exists() else []),
                **{name: (directory / name).read_text().splitlines()
                   for name in ('events', 'rows', 'clients')})

    def assert_not_run(self, result, reason, *, link=False):
        self.assertIn(f'  {"NIC regression cells":<52} NOT RUN ({reason})\n', result.stdout)
        self.assertEqual(result.stdout.count('NOT RUN'), 1, result.stdout)
        self.assertEqual(result.checked, 0)
        self.assertEqual(result.rows, [])
        self.assertEqual(result.clients, [])
        self.assertEqual(result.events, ['begin', 'link', 'unwatch'] if link else [])

    def test_client_resolution_order_without_session_scratchpad(self):
        for override, system, expected in (
                ('explicit', 'executable', 'explicit'),
                (None, 'executable', '/usr/bin/redis-cli'),
                (None, 'missing', 'fallback'),
                (None, 'nonexecutable', 'fallback'),
                (None, 'directory', 'fallback')):
            with self.subTest(override=override, system=system):
                result = self.run_section(override=override, system=system)
                self.assertEqual(result.clients, [getattr(result, expected, expected)])
                self.assertEqual(result.events, ['begin', 'link'])
                self.assertEqual(result.rows, ['ok'])
                self.assertEqual(result.checked, 1)
                self.assertNotIn('--ratio', result.boot_argv)
                self.assertIn('fused', result.boot_argv)
                self.assertNotIn('NOT RUN', result.stdout)

    def test_missing_prerequisites_are_named_without_ledger_rows(self):
        for missing, reason in (('niclib', 'missing tests/niclib.sh'),
                                ('refs', 'missing tests/gate_refs.txt')):
            with self.subTest(missing=missing):
                self.assert_not_run(self.run_section(missing=missing), reason)
        for tree in ('missing', 'nonexecutable', 'directory'):
            with self.subTest(tree=tree):
                self.assert_not_run(self.run_section(system='missing', tree=tree),
                                    'no NIC client binary; set GATE_NIC_CLI')
        result = self.run_section(link_rc=1)
        self.assert_not_run(result, 'NIC link check failed; see LINK-FAIL above', link=True)
        self.assertIn('LINK-FAIL fixture link unavailable', result.stdout)

    def test_invalid_explicit_client_fails_closed_with_working_fallbacks(self):
        for override, kind in (('explicit', 'missing'), ('explicit', 'nonexecutable'),
                               ('explicit', 'directory'), ('', 'executable')):
            with self.subTest(override=override, kind=kind):
                result = self.run_section(override=override, override_kind=kind)
                self.assert_not_run(result, 'GATE_NIC_CLI is not an executable file: ' +
                                    (result.explicit if override else '<empty>'))

    def test_existing_bound_kernel_warning_and_optional_row_count(self):
        for rate, verdict in (('970', 'ok'), ('969', 'FAIL'), ('', 'FAIL')):
            with self.subTest(rate=rate):
                result = self.run_section(rate=rate)
                self.assertEqual(result.rows, [verdict])
                self.assertEqual(result.checked, 1)
                self.assertIn('NIC refs kernel pin', result.stdout)
                self.assertIn("WARN (refs pinned on 'fixture-pinned', running fixture-running:",
                              result.stdout)
        result = self.run_section(kernel='fixture-pinned')
        self.assertNotIn('WARN', result.stdout)
        self.assertEqual(result.rows, ['ok'])
        self.assertEqual(result.checked, 1)


class NICOwnership(unittest.TestCase):
    def launch_cleanup(self, directory, *, listener='', body='exit 0'):
        root = Path(__file__).resolve().parents[1]
        gate = (root / 'tests/gate.sh').read_text()
        start = gate.index('    nic_gate_cleanup(){')
        cleanup = gate[start:gate.index('    nic_assert_link || exit 9', start)]
        # Namespace inspection is the only fake boundary. Keep the real ownership
        # record, PID/start check, signal, and production cancellation trap.
        stub = '''set -u
. tests/niclib.sh
NIC_PORT=19000
nsrv_root(){ printf '%s' "$WIRE_LISTENER"; }
'''
        env = dict(os.environ, BL_LOGDIR=str(directory), WIRE_LISTENER=listener)
        return subprocess.Popen(['bash', '-c', stub + cleanup + body], cwd=root, env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def test_unowned_listener_refuses_cleanup_without_signalling_its_pid(self):
        root = Path(__file__).resolve().parents[1]
        foreign = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])
        try:
            with tempfile.TemporaryDirectory(dir=root / 'build') as temporary:
                process = self.launch_cleanup(Path(temporary), listener=f'LISTEN pid={foreign.pid}')
                stdout, stderr = process.communicate(timeout=5)
                self.assertEqual(process.returncode, 1, stdout + stderr)
                self.assertIn('PORT-GUARD-FAIL unowned listener', stdout)
                self.assertIsNone(foreign.poll(), 'unowned listener was signalled')
        finally:
            foreign.terminate()
            foreign.wait(timeout=5)

    def test_cancellation_reclaims_recorded_process_outside_driver_ancestry(self):
        root = Path(__file__).resolve().parents[1]
        owned = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])
        foreign = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])
        process = None
        try:
            with tempfile.TemporaryDirectory(dir=root / 'build') as temporary:
                directory = Path(temporary)
                ticks = Path(f'/proc/{owned.pid}/stat').read_text().rsplit(')', 1)[1].split()[19]
                (directory / 'owned-19000.pid').write_text(f'{owned.pid} {ticks}\n')
                os.mkfifo(directory / 'pause')
                process = self.launch_cleanup(directory, body='''
exec 3<>"$BL_LOGDIR/pause"
: > "$BL_LOGDIR/ready"
read -r -t 60 -u 3 ignored || :
''')
                deadline = time.monotonic() + 5
                while not (directory / 'ready').exists() and process.poll() is None and time.monotonic() < deadline:
                    time.sleep(.01)
                self.assertTrue((directory / 'ready').exists(), 'NIC cancellation boundary never opened')
                process.terminate()
                # The fixture deliberately owns the target as a sibling of the driver,
                # modelling a namespace server reparented from run_cell's substitution.
                owned.wait(timeout=5)
                stdout, stderr = process.communicate(timeout=5)
                self.assertEqual(process.returncode, 130, stdout + stderr)
                self.assertFalse((directory / 'owned-19000.pid').exists())
                self.assertIsNone(foreign.poll(), 'foreign sibling was signalled')
        finally:
            for child in (process, owned, foreign):
                if child is not None:
                    if child.poll() is None:
                        child.kill()
                    child.wait(timeout=5)


class ABBATermination(unittest.TestCase):
    def test_terminating_gate_reaps_driver_and_owned_child_but_not_foreign_process(self):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        cleanup = gate[gate.index('reap_children(){'):gate.index('\nport_listeners(){')]
        marker = gate.index('# ---- B. mandatory headline performance')
        start = gate.index('python3 tests/gateprod.py --run "${ABBA_ARGS[@]}" --output "$ABBA_OUTPUT" &\n', marker)
        launch = gate[start:gate.index('\nesac', start) + len('\nesac')]
        with tempfile.TemporaryDirectory(dir=root / 'build') as tmp:
            directory = Path(tmp)
            driver = directory / 'mock-driver.py'
            # Only the measuring boundary is fake. The real ABBA Children class starts and
            # reaps a harmless sleeping child in its private session, exactly like a server.
            driver.write_text('''import json, os, signal, sys, time
from pathlib import Path
sys.path.insert(0, sys.argv[1])
from abbagate import Children, parse_args
sys.argv=['abbagate.py', *sys.argv[2:]]
args=parse_args(); out=args.output
assert out == Path(os.environ['WIRE_OUTPUT']), 'production output argument was lost'
(out/'dispatch.json').write_text(json.dumps({'argv':sys.argv}))
children=Children()
def interrupted(signum, frame):
    raise InterruptedError(signum)
signal.signal(signal.SIGTERM, interrupted)
try:
    child=children.start([sys.executable, '-c', 'import time; time.sleep(60)'], out/'child.log', out)
    (out/'ready.json').write_text(json.dumps({'driver':os.getpid(), 'child':child.pid}))
    while True: signal.pause()
except InterruptedError:
    pass
finally:
    children.close()
    (out/'cleaned').write_text('owned child reaped')
''')
            prelude = '''set -u
SRV=0; GLOBCASE_ORACLE=0; MMPID=0; PAUSABLE_PID=0; ABBA_PID=0; ABBA_ARGS=(); WORKER_PIDS=()
ABBA_OUTPUT="$WIRE_OUTPUT"
stop_workers(){ :; }
row_unwatch(){ :; }
python3(){
  if [ "$1" = tests/gateprod.py ]; then shift 2; exec "$WIRE_PYTHON" "$WIRE_DRIVER" "$WIRE_TESTS" "$@"
  else command "$WIRE_PYTHON" "$@"; fi
}
ok(){ printf 'ok\\n' >> "$WIRE_OUTPUT/verdict"; }
bad(){ printf 'FAIL\\n' >> "$WIRE_OUTPUT/verdict"; }
'''
            env = dict(os.environ, WIRE_PYTHON=sys.executable, WIRE_DRIVER=str(driver),
                       WIRE_TESTS=str(root / 'tests'), WIRE_OUTPUT=str(directory))
            foreign = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])
            process = subprocess.Popen(['bash', '-c', prelude + '\n' + cleanup + '\n' + launch],
                                       cwd=root, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            pids = {}
            try:
                deadline = time.monotonic() + 5
                ready = directory / 'ready.json'
                while time.monotonic() < deadline and process.poll() is None:
                    try:
                        pids = json.loads(ready.read_text())
                        break
                    except (FileNotFoundError, json.JSONDecodeError):
                        time.sleep(.01)
                if not pids and process.poll() is not None:
                    stdout, stderr = process.communicate(timeout=1)
                    self.fail(f'mock ABBA never reached its measurement boundary: {stdout!r} {stderr!r}')
                self.assertTrue(pids, 'mock ABBA never reached its measurement boundary')
                dispatch = json.loads((directory / 'dispatch.json').read_text())
                self.assertEqual(dispatch['argv'], ['abbagate.py', '--output', str(directory)])
                process.terminate()  # Only the gate PID receives TERM from the caller.
                stdout, stderr = process.communicate(timeout=5)
                self.assertEqual(process.returncode, 130, (stdout, stderr))
                self.assertTrue((directory / 'cleaned').exists(), 'gate left its ABBA driver running')
                self.assertFalse(Path(f"/proc/{pids['child']}").exists(), 'owned child was not reaped')
                self.assertFalse(Path(f"/proc/{pids['driver']}").exists(), 'owned driver was not reaped')
                self.assertIsNone(foreign.poll(), 'unrelated process received a signal')
                self.assertFalse((directory / 'verdict').exists(), 'interrupted measurement emitted a verdict')
            finally:
                # The negative version of this test leaves a driver behind. Reap only the PIDs
                # this fixture recorded, so a failed cleanup assertion cannot contaminate a run.
                if process.poll() is None:
                    process.kill()
                if pids and not (directory / 'cleaned').exists():
                    try:
                        os.kill(pids['driver'], signal.SIGTERM)
                    except ProcessLookupError:
                        pass
                    deadline = time.monotonic() + 5
                    while not (directory / 'cleaned').exists() and time.monotonic() < deadline:
                        time.sleep(.01)
                    if not (directory / 'cleaned').exists():
                        for pid in pids.values():
                            try:
                                os.kill(pid, signal.SIGKILL)
                            except ProcessLookupError:
                                pass
                process.communicate(timeout=5)
                foreign.terminate()
                foreign.wait(timeout=5)


def preserve_scheduler_failure(root, directory, script, stdout='', stderr=''):
    saved = Path(tempfile.mkdtemp(prefix='scheduler-failure-', dir=root / 'build'))
    # Write the command evidence first; a copy error must not erase the reason for preserving it.
    (saved / 'fixture.sh').write_text(script)
    (saved / 'command.stdout').write_text(stdout)
    (saved / 'command.stderr').write_text(stderr)

    def copy_artifact(source, target):
        mode = os.stat(source).st_mode
        if stat.S_ISFIFO(mode):
            # The scheduler's pause FIFO is a rendezvous object, with no file contents to read.
            os.mkfifo(target, stat.S_IMODE(mode))
            return target
        return shutil.copy2(source, target)

    try:
        shutil.copytree(directory, saved, dirs_exist_ok=True, copy_function=copy_artifact)
    except OSError as exc:
        raise RuntimeError(f'Scheduler failure artifacts partially preserved in {saved}: {exc}') from exc
    return saved


class WorkerCompletion(unittest.TestCase):
    def collect(self, completion, ledger='ok\t0.125000\tfixture\n'):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        collector = gate[gate.index('collect_job(){'):gate.index('\njoin_workers(){')]
        # Execute the real collector with already published artifacts. This isolates the
        # failure evidence boundary without starting workers or replacing verdict logic.
        stub = r'''
set -u
PASS=0; FAIL=0; WORKER_PIDS=()
LEDGER="$RUN_DIR/ledger"; TIMINGS="$RUN_DIR/timings"
: > "$LEDGER"; : > "$TIMINGS"
job_label(){ printf 'fixture\n'; }
bad(){ printf 'FAIL\t0\t%s\n' "$1" >> "$LEDGER"; FAIL=$((FAIL+1)); }
'''
        with tempfile.TemporaryDirectory(dir=root / 'build') as temporary:
            directory = Path(temporary)
            job = directory / 'jobs/fixture'
            job.mkdir(parents=True)
            (job / 'ledger').write_text(ledger)
            (job / 'timings').write_text(ledger)
            (job / 'output.log').write_text('fixture output\n')
            (job / 'done').write_text(completion)
            result = subprocess.run(['bash', '-c', stub + collector +
                                     '\ncollect_job fixture\nprintf "%s %s\\n" "$PASS" "$FAIL"\n'],
                                    cwd=root, env=dict(os.environ, RUN_DIR=temporary),
                                    text=True, capture_output=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            return tuple(map(int, result.stdout.splitlines()[-1].split())), (directory / 'ledger').read_text()

    def test_matching_completion_preserves_both_verdicts(self):
        self.assertEqual(self.collect('0\t1\t0\n')[0], (1, 0))
        self.assertEqual(self.collect('1\t0\t1\n', 'FAIL\t0.125000\tfixture\n')[0], (0, 1))

    def test_collection_preserves_each_rows_own_duration(self):
        # Collection happens in canonical order after arbitrary worker completion. The
        # coordinator must preserve the worker's measured spans, including a failed row;
        # collector time or time since the previous public row is unrelated to either.
        fragment = 'ok\t0.125000\tfirst\nFAIL\t1.750000\tsecond\n'
        counts, ledger = self.collect('1\t1\t1\n', fragment)
        self.assertEqual(counts, (1, 1))
        self.assertEqual(ledger, fragment)

    def test_explicit_failure_or_wrong_counts_cannot_be_hidden_by_a_passing_fragment(self):
        for completion in ('0\t1\t1\n', '0\t0\t1\n', '0\t2\t0\n', '0\t0\t0\n',
                           '1\t1\t0\n'):
            with self.subTest(completion=completion):
                counts, ledger = self.collect(completion)
                self.assertEqual(counts, (0, 1))
                self.assertEqual(ledger, 'FAIL\t0\tfixture\n')

    def test_completion_must_be_one_complete_record(self):
        for completion in ('', '0\t1\n', '0\t1\t0\n0\t0\t1\n', '0\t1\t0\n\n',
                           '256\t1\t0\n', '999999999999999999999999\t1\t0\n'):
            with self.subTest(completion=completion):
                self.assertEqual(self.collect(completion)[0], (0, 1))

    def test_empty_or_malformed_fragment_cannot_supply_passing_rows(self):
        for ledger in ('', 'ok\tfixture\n', 'ok\tNaN\tfixture\n', 'ok\t-1\tfixture\n',
                       'ok\t0.125000\t\n', 'ok\t0.125000\tfixture\nBROKEN\t0\tother\n'):
            with self.subTest(ledger=ledger):
                self.assertEqual(self.collect('0\t1\t0\n', ledger)[0], (0, 1))


def taskset_cpu_list(cpus):
    """The list `taskset -pc` prints (util-linux cpulist_create): a range only for three or more
    consecutive CPUs, so {22,23,88,89} is "22,23,88,89", never "22-23,88-89"."""
    ranges = []
    for cpu in sorted(set(cpus)):
        if ranges and ranges[-1][1] + 1 == cpu:
            ranges[-1][1] = cpu
        else:
            ranges.append([cpu, cpu])
    return ','.join(str(lo) if lo == hi else f'{lo},{hi}' if hi == lo + 1 else f'{lo}-{hi}'
                    for lo, hi in ranges)


# A 2026-09-11 full-inventory control retained a missing affinity observation before
# core_tsan_build's first witness (scheduler-failure-_zqi3thv), although the live gate's
# parallel control passed. Query the kernel through sched_getaffinity via taskset rather
# than walking /proc/status a line at a time. The exact CPU assertion stays mandatory;
# failed, missing and malformed observations still cannot publish a started witness.
SCHEDULER_AFFINITY_PROBE = r'''
  local affinity_pid=$BASHPID affinity_reply affinity_prefix
  if ! affinity_reply=$(LC_ALL=C taskset -pc "$affinity_pid"); then
    echo 'fixture affinity query failed' >&2
    exit 22
  fi
  affinity_prefix="pid $affinity_pid's current affinity list: "
  if [[ "$affinity_reply" != "$affinity_prefix"* ]]; then
    printf 'fixture affinity query malformed: %s\n' "$affinity_reply" >&2
    exit 22
  fi
  affinity=${affinity_reply#"$affinity_prefix"}
  [ "$affinity" = "$LOAD_CORES" ] || {
    echo "fixture slot affinity differs: $affinity/$LOAD_CORES" >&2
    exit 22
  }
'''


class SchedulerAffinity(unittest.TestCase):
    def test_one_slot_cpu_list_matches_taskset(self):
        # The one-slot scheduler control expects exactly this string from its affinity probe.
        # A slot with two load CPUs (landing gate-run.0IGVkV slot 2: 16-23 + 88-89) failed
        # every fixture job when two-CPU runs were written as ranges.
        self.assertEqual(taskset_cpu_list([88, 22, 89, 23]), '22,23,88,89')
        self.assertEqual(taskset_cpu_list([5, 6, 7, 85]), '5-7,85')
        self.assertEqual(taskset_cpu_list([3]), '3')
        owned = sorted(os.sched_getaffinity(0))
        pairs = [cpu for cpu in owned if cpu + 1 in owned]
        if pairs:  # Also ask util-linux itself whenever two adjacent CPUs are owned.
            pair = [pairs[0], pairs[0] + 1]
            # The outer taskset applies the pair before exec; the shell then reports its own pid.
            reply = subprocess.run(['taskset', '-c', ','.join(map(str, pair)), 'sh', '-c',
                                    'exec taskset -pc "$$"'], text=True, check=True,
                                   capture_output=True, env=dict(os.environ, LC_ALL='C')).stdout
            self.assertEqual(reply.strip().rsplit(': ', 1)[1], taskset_cpu_list(pair))

    def probe(self, response=None):
        cpu = min(os.sched_getaffinity(0))
        stub = '' if response is None else '''
taskset(){
  case "$AFFINITY_RESPONSE" in
    missing) return 0;;
    malformed) printf 'unrecognized output\\n';;
    wrong) printf "pid %s's current affinity list: -1\\n" "$2";;
    failed) printf "pid %s's current affinity list: %s\\n" "$2" "$LOAD_CORES"; return 1;;
  esac
}
'''
        script = stub + '\nprobe(){ local affinity=;\n' + SCHEDULER_AFFINITY_PROBE + '''
printf '%s\\n' "$affinity"
printf 'STARTED\\n'
}
probe
'''
        return subprocess.run(['taskset', '-c', str(cpu), 'bash', '-uc', script],
                              env=dict(os.environ, LOAD_CORES=str(cpu),
                                       AFFINITY_RESPONSE=response or ''),
                              text=True, capture_output=True, timeout=5), cpu

    def test_live_query_observes_the_exact_assigned_cpu(self):
        result, cpu = self.probe()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, f'{cpu}\nSTARTED\n')

    def test_missing_malformed_wrong_or_failed_observation_cannot_start(self):
        for response in ('missing', 'malformed', 'wrong', 'failed'):
            with self.subTest(response=response):
                result, _ = self.probe(response)
                self.assertEqual(result.returncode, 22, result.stdout + result.stderr)
                self.assertNotIn('STARTED', result.stdout)
                self.assertIn('fixture ', result.stderr)


class SchedulerWiring(unittest.TestCase):
    helper_jobs = frozenset(('production_units', 'core_tsan_build', 'waits_tsan_build', 'racefix_tsan_build', 'tailgen_build', 'redis_tcl'))

    # Enumerate the real collector loops, not a hand-maintained approximation of their inventory.
    # This invokes only collect_job stubs: no compiler, server, battery or benchmark is started.
    @classmethod
    def setUpClass(cls):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        quick = gate[gate.index('\nstart_workers\n'):gate.index('\n# One correctness row, before the quick exit.')]
        full = gate[gate.index('\ncollect_job asan_batteries\n'):gate.index('\n# Every worker has reaped')]
        stub = '''GATE_PARTIAL=0
start_workers(){ :; }
collect_job(){
  case "$1" in
    differ-split) printf '%s\\n' differ-split-0 differ-split-1 differ-equivalence;;
    differ-armed) printf '%s\\n' differ-armed-0 differ-armed-1;;
    *) printf '%s\\n' "$1";;
  esac
}
'''
        result = subprocess.run(['bash', '-uc', stub + quick + full], cwd=root,
                                text=True, capture_output=True, check=True)
        cls.canonical = result.stdout.splitlines()
        if len(cls.canonical) != len(set(cls.canonical)):
            raise AssertionError('collector inventory repeats a job')

        # Every scenario still executes the real scheduler over its COMPLETE
        # source-declared inventory. Prepare independent disposable fixtures on
        # disjoint CPU groups instead of serializing hundreds of Python starts
        # per scenario. Identical scenarios share one immutable class fixture.
        # Gate clients inherit only their slot's load CPUs. This serverless
        # fixture owns the same slot's otherwise idle server CPUs too: use that
        # explicit allocation, never the box-wide affinity or another slot.
        cpus = set(os.sched_getaffinity(0))
        if os.environ.get('GATE_RUN_ID') and os.environ.get('GATE_CORES'):
            from _gate_process import cpus as parse_cpus
            # Use the gate's explicit lease even if a host supervisor repins
            # this Python process after launch. Never claim that new affinity.
            cpus = set(parse_cpus(os.environ['GATE_CORES']))
            cpus.update(parse_cpus(os.environ['GATE_LOAD_CORES']))
        cls.fixture_cpus = sorted(cpus)
        cpus = cls.fixture_cpus
        # Three CPUs cover the explicit three-slot controls. Spread the whole
        # owned allocation across fixtures: fixed four-CPU chunks discarded two
        # CPUs in the normal 8+2 gate slot and serialized these independent
        # controls close to the unchanged enclosing row deadline.
        workers = min(4, max(1, len(cpus) // 3))
        cls.cpu_groups = queue.Queue()
        for index in range(workers):
            cls.cpu_groups.put(cpus[index::workers][:4])
        pool = ThreadPoolExecutor(max_workers=workers)
        cls.addClassCleanup(pool.shutdown, wait=True, cancel_futures=True)
        scenarios = [
            {}, dict(reverse=True), dict(slots=3, ordered=False),
            dict(slots=3, ordered=False, failure='core_tsan_build', behavior='before-affinity'),
            *(dict(failure='flipctl', behavior=kind) for kind in ('empty', 'red', 'return')),
            dict(failure=cls.canonical[-1], behavior='crash'),
            dict(slots=3, ordered=False, delayed_completion=True),
            dict(slots=3, ordered=False, delayed_completion=True, remove_atomic_publication=True),
            dict(slots=2, ordered=False, remove_atomic_dependency=True),
            dict(slots=2, ordered=False, failure='release', behavior='crash'),
            dict(slots=2, ordered=False, dependency_probe=True),
            dict(slots=2, ordered=False, dependency_probe=True, add_asan_dependency=True),
        ]
        probe = cls('test_one_slot_uses_the_same_queue_without_losing_coverage')
        # This control deliberately serializes the complete inventory, including
        # every real budget/watchdog/history process. Three other full fixtures
        # beside it made that serial critical path exceed its resource budget
        # after the inventory grew. Run it first on owned CPUs; retain all rows
        # and every concurrently scheduled negative control below. Waiting
        # through exception() preserves a failure for its test without skipping
        # the remaining scenarios.
        single_slot = pool.submit(probe._run_scheduler, slots=1, _cpus=cpus[-4:])
        single_slot.exception()
        cls.fixtures = {(('slots', 1),): single_slot}
        cls.fixtures.update({tuple(sorted(options.items())): pool.submit(probe.prepare_fixture, options)
                             for options in scenarios})

    def prepare_fixture(self, options):
        cpus = self.cpu_groups.get()
        try:
            return self._run_scheduler(_cpus=cpus, **options)
        finally:
            self.cpu_groups.put(cpus)

    def run_scheduler(self, **options):
        prepared = self.fixtures.get(tuple(sorted(options.items())))
        return copy.deepcopy(prepared.result() if prepared is not None else self.prepare_fixture(options))

    def _run_scheduler(self, *, reverse=False, slots=None, failure='', behavior='', ordered=True,
                      delayed_completion=False, dependency_probe=False,
                      remove_atomic_dependency=False, add_asan_dependency=False,
                      remove_atomic_publication=False, only_jobs=None, _cpus=None,
                      _gate_path=None):
        root = Path(__file__).resolve().parent.parent
        gate = (_gate_path or root / 'tests/gate.sh').read_text()
        canonical, helpers = self.canonical, self.helper_jobs
        if only_jobs is not None:
            from gate_subset_test import select
            selected = select(only_jobs)
            self.assertEqual(selected.returncode, 0, selected.stderr)
            jobs = selected.stdout.splitlines()
            helpers = self.helper_jobs.intersection(jobs)
            canonical = [job for job in jobs if job not in helpers]
        ledger_functions = gate[gate.index('say(){'):gate.index('\nledger_labels(){')]
        placement = gate[gate.index('set_slot(){'):gate.index('\nset_slot 0')]
        scheduler = gate[gate.index('WORKER_PIDS=()'):gate.index('# ---- 0. preflight:')]
        order = canonical[::-1] if reverse else canonical
        order = [name for name in order if name != 'atomic_batteries'] + (
            ['atomic_batteries'] if 'atomic_batteries' in canonical else [])
        # Extracted scheduler code must retain the real entry point's locale,
        # even when this standalone test starts with LC_ALL unset. The startup
        # prefix itself (including removal of this pin) is checked below.
        locale_pin = [line for line in gate.splitlines() if line.startswith('export LC_ALL=')]
        self.assertEqual(locale_pin, ['export LC_ALL=C'])
        prelude = locale_pin[0] + '\n' + '''set -u
PASS=0; FAIL=0; TIER=full; CORES=0; LOAD_CORES=0; PORT=19000; GATE_RATIO=6:2; ALL_BUILD_CORES=0
GATE_PARTIAL=${WIRE_PARTIAL:-0}
source tests/gate_subset.sh
LEDGER="$RUN_DIR/ledger"; TIMINGS="$RUN_DIR/timings"; ROW_T=$(date +%s.%N)
: > "$LEDGER"; : > "$TIMINGS"
mkdir -p "$RUN_DIR/jobs" "$RUN_DIR/started" "$RUN_DIR/completed"
mkfifo "$RUN_DIR/pause"; exec 3<>"$RUN_DIR/pause"
pause(){ read -r -t .02 -u 3 ignored || :; }
phase(){ :; }
quiet_wait(){ :; }
ROW_HISTORY="$RUN_DIR/history"; ROW_RUN_ID=test; ROW_PLAN="$RUN_DIR/plan.json"
export GATE_DIFFER_HISTORY="$RUN_DIR/differ-history"
python3 tests/gate_history.py prepare --history "$ROW_HISTORY" --output "$ROW_PLAN"
cleanup(){ row_unwatch; [ -z "${name:-}" ] || : > "$TMPDIR/cleaned"; }
reap_children(){ :; } # Real teardown is covered by gate_history's owned-process controls.
'''
        if delayed_completion:
            # The printf hook runs AFTER shell redirection opens the file but
            # BEFORE a single completion byte is written. Check the public name
            # synchronously in that exact window; it must still be absent. A
            # direct-to-done mutant below makes this fast assertion fail.
            # Optional timing stress retains the old 0.6s descheduling window:
            # TOMO_GATE_SLOW_PUBLICATION=1 python3 tests/gates_test.py
            # The gate does not set this opt-in; no default proof depends on sleep.
            # Filter the completion record's format/three integer fields BEFORE readlink: a
            # wrapper that forks for every printf adds work to every label/ledger operation.
            # With 97 fixture workers on one CPU that instrumentation itself exhausted 45s,
            # invoking timeout teardown while otherwise healthy rows were still completing.
            prelude += '''
mkdir "$RUN_DIR/delayed-publication"
printf(){
  local writer_pid=$BASHPID target
  if [ "${1-}" = '%s\\t%s\\t%s\\n' ] && [ "$#" = 4 ] &&
      [[ "$2" =~ ^[0-9]+$ && "$3" =~ ^[0-9]+$ && "$4" =~ ^[0-9]+$ ]]; then
    target=$(readlink "/proc/$writer_pid/fd/1")
    case "$target" in */done|*/done.tmp)
      local family=${target%/*}; family=${family##*/}
      # Exactly one marker per actual publication. Append exposes a duplicate finalizer;
      # checking markers below makes a narrowed hook that never opens the window fail.
      builtin printf '%s\\t%s\\t%s\\n' "$writer_pid" "$CLEANUP_OWNER" "$EPOCHREALTIME" \\
          >> "$RUN_DIR/delayed-publication/$family"
      if [ -e "$RUN_DIR/jobs/$family/done" ]; then
        echo 'completion visible before its record was written' >&2
        exit 29
      fi
      [ "${TOMO_GATE_SLOW_PUBLICATION:-0}" != 1 ] || sleep .6;;
    esac
  fi
  builtin printf "$@"
}
'''
        if remove_atomic_publication:
            old = '> "$TMPDIR/done.tmp"\n  mv "$TMPDIR/done.tmp" "$TMPDIR/done"'
            self.assertIn(old, scheduler)
            scheduler = scheduler.replace(old, '> "$TMPDIR/done"', 1)
        # File barriers force the opposite completion order without relying on sleep durations
        # or machine scheduling. No stub opens a socket or invokes a server/build/benchmark.
        stub = '''
candidate_identity(){ :; } # This fixture exercises scheduling; hash controls are separate.
job_body(){
  local current=$1 dependency affinity=
  if [ "$current" = "$FAILED_JOB" ] && [ "$FAILURE_BEHAVIOR" = before-affinity ]; then
    echo 'deliberate fixture failure before affinity witness' >&2
    return 17
  fi
__SCHEDULER_AFFINITY_PROBE__
  printf '%s\t%s\n' "$slot" "$affinity" > "$TMPDIR/fixture-affinity"
  : > "$RUN_DIR/started/$current"
  if ! job_ready "$current"; then echo "started $current before dependency completed" >&2; exit 18; fi
  if [ "$current" = atomic_batteries ]; then
    # This is the first operation of the unchanged production family: before its boot,
    # every other family must have published completion AFTER its owned-process cleanup.
    for dependency in "${JOB_NAMES[@]}"; do
      [ "$dependency" != "$current" ] || continue
      if [ ! -f "$RUN_DIR/jobs/$dependency/done" ] ||
          [ ! -f "$RUN_DIR/jobs/$dependency/cleaned" ]; then
        printf 'atomic boot preceded completion of %s\n' "$dependency" > "$RUN_DIR/exclusivity-failure"
        cat "$RUN_DIR/exclusivity-failure" >&2
        exit 19
      fi
    done
    : > "$RUN_DIR/atomic-boot-reached"
  fi
  case "$current" in
    production_units|core_tsan_build|waits_tsan_build|racefix_tsan_build|tailgen_build|redis_tcl)
      : > "$RUN_DIR/completed/$current"
      return 0;;
  esac
  if [ "$DEPENDENCY_PROBE" = 1 ]; then
    if [ "$current" = release ]; then
      while [ ! -f "$RUN_DIR/started/asan" ]; do pause; done
    elif [ "$current" = asan ]; then
      # The old fixture released ASAN at correctness START, then asserted correctness
      # COMPLETION preceded ASAN. Both legitimate completion orders were possible.
      # Hold ASAN until the post-verdict token, and prove the production readiness
      # predicate admits release correctness while this ASAN job is still unfinished.
      while [ ! -f "$RUN_DIR/jobs/release/done" ]; do pause; done
      : > "$RUN_DIR/dependency-probe-reached"
      if ! job_ready release_batteries; then
        printf 'release correctness blocked by unfinished ASAN\\n' > "$RUN_DIR/dependency-failure"
        cat "$RUN_DIR/dependency-failure" >&2
        exit 23
      fi
      while [ ! -f "$RUN_DIR/completed/release_batteries" ]; do pause; done
      [ ! -f "$TMPDIR/done" ] || exit 24
      : > "$RUN_DIR/dependency-handshake"
    fi
  fi
  # Start each row's real budget/watchdog in parallel. Only verdict completion
  # is ordered; serializing Python startup ahead of every FIFO token made the
  # synthetic critical path grow with the full inventory instead of slot count.
  row_begin "$(job_label "$current")"
  if [ "$GATE_SLOTS" != 1 ] && [ "$FORCE_ORDER" = 1 ] &&
      [ "$current" = "${COMPLETION_ORDER[0]}" ]; then
    # Synchronize the first wave; later jobs reuse these same bounded slots.
    # Their FIFO predecessor tokens still force the complete opposite orders.
    for dependency in "${COMPLETION_ORDER[@]:0:$GATE_SLOTS}"; do
      [ "$dependency" != atomic_batteries ] || continue
      while [ ! -f "$RUN_DIR/started/$dependency" ]; do pause; done
    done
  fi
  if [ "$GATE_SLOTS" != 1 ] && [ "$FORCE_ORDER" = 1 ] && [ "$current" != atomic_batteries ]; then
    # A single predecessor token enforces the same total order transitively. Polling
    # every unfinished predecessor from 97 shells consumed the fixture's 45s budget
    # on one CPU (retained controls reached 92--94 families before timeout).
    if [ "$current" != "${COMPLETION_ORDER[0]}" ]; then
      read -r dependency < "$RUN_DIR/order/$current" || exit 20
      [ "$dependency" = completed ] || exit 21
    fi
  fi
  if [ "$current" = "$FAILED_JOB" ] && [ "$FAILURE_BEHAVIOR" = crash ]; then exit 17; fi
  if [ "$current" = "$FAILED_JOB" ] && [ "$FAILURE_BEHAVIOR" = red ]; then
    bad "$(job_label "$current")" 'deliberately broken mechanism'
  elif [ "$current" != "$FAILED_JOB" ] || [ "$FAILURE_BEHAVIOR" != empty ]; then
    ok "$(job_label "$current")"
  fi
  printf '%s\\n' "$current" >> "$RUN_DIR/completion-order"
  : > "$RUN_DIR/completed/$current"
  if [ "$GATE_SLOTS" != 1 ] && [ "$FORCE_ORDER" = 1 ] && [ "$current" != atomic_batteries ]; then
    local found=0
    for dependency in "${COMPLETION_ORDER[@]}"; do
      [ "$dependency" != atomic_batteries ] || break
      if [ "$found" = 1 ]; then
        printf 'completed\\n' > "$RUN_DIR/order/$dependency"
        break
      fi
      [ "$dependency" != "$current" ] || found=1
    done
  fi
  if [ "$current" = "$FAILED_JOB" ] && [ "$FAILURE_BEHAVIOR" = return ]; then return 17; fi
  return 0
}
# Completion-order probes remove ordinary dependency edges but retain real atomic exclusivity.
# The separate two-slot probe exercises the complete graph. A negative control removes ONLY
# the new edge, proving the pre-boot assertion catches a dispatch overlap on the actual queue.
if [ "$FORCE_ORDER" = 1 ] || [ "$REMOVE_ATOMIC_DEPENDENCY" = 1 ]; then
  original_dependencies=$(declare -f job_dependencies)
  eval "${original_dependencies/job_dependencies/real_job_dependencies}"
  job_dependencies(){
    if [ "$1" = atomic_batteries ]; then
      if [ "$REMOVE_ATOMIC_DEPENDENCY" = 1 ]; then echo release
      else real_job_dependencies "$1"; fi
    elif [ "$FORCE_ORDER" != 1 ]; then real_job_dependencies "$1"
    fi
  }
fi
# Poison only the release-correctness edge. The held ASAN job calls the real
# readiness predicate above, emits an explicit failed row, then finalizes so
# the queue can drain. The negative control never depends on a sleep or deadlock.
if [ "$ADD_ASAN_DEPENDENCY" = 1 ]; then
  original_dependencies=$(declare -f job_dependencies)
  eval "${original_dependencies/job_dependencies/unpoisoned_job_dependencies}"
  job_dependencies(){
    unpoisoned_job_dependencies "$1"
    [ "$1" != release_batteries ] || echo asan
  }
fi
# Change dispatch priority only for completion-order probes. Retain exactly the
# real planner's registered jobs: adding a missing collector job here would hide
# a lost registration. The unordered probes retain the original dependency graph
# and priority, including atomic exclusivity and the release/ASAN handshake.
if [ "$FORCE_ORDER" = 1 ] && [ "$GATE_SLOTS" != 1 ]; then
  original_plan=$(declare -f plan_jobs)
  eval "${original_plan/plan_jobs/registered_plan_jobs}"
  plan_jobs(){
    registered_plan_jobs
    local original=("${JOB_NAMES[@]}") name
    JOB_NAMES=()
    for name in "${original[@]}"; do
      case " ${COMPLETION_ORDER[*]} " in
        *" $name "*) ;; # reordered below, never invented
        *) JOB_NAMES+=("$name");; # unscored build prerequisites
      esac
    done
    for name in "${COMPLETION_ORDER[@]}"; do
      case " ${original[*]} " in *" $name "*) JOB_NAMES+=("$name");; esac
    done
  }
fi
mkdir "$RUN_DIR/order"
for requested in "${CANONICAL[@]}"; do mkfifo "$RUN_DIR/order/$requested"; done
start_workers
for requested in "${CANONICAL[@]}"; do collect_job "$requested"; done
join_workers
printf '%s %s\\n' "$PASS" "$FAIL" > "$RUN_DIR/counts"
'''.replace('__SCHEDULER_AFFINITY_PROBE__', SCHEDULER_AFFINITY_PROBE)
        with tempfile.TemporaryDirectory(dir=root / 'build') as tmp:
            directory = Path(tmp)
            env = dict(os.environ, RUN_DIR=tmp, FAILED_JOB=failure, FAILURE_BEHAVIOR=behavior,
                       WIRE_PARTIAL=str(int(only_jobs is not None)), GATE_ONLY_JOBS=only_jobs or '',
                       FORCE_ORDER=str(int(ordered)), DEPENDENCY_PROBE=str(int(dependency_probe)),
                       REMOVE_ATOMIC_DEPENDENCY=str(int(remove_atomic_dependency)),
                       ADD_ASAN_DEPENDENCY=str(int(add_asan_dependency)),
                       GATE_FEATURE_OUTPUT=str(directory / 'features'))
            # Bound fixture concurrency to its actual CPU allocation. Ordered
            # probes reorder only the registered queue, then use FIFO tokens to
            # prove opposite completions across the full inventory. Hundreds of
            # waiting workers used to repeatedly scan the pending atomic barrier.
            # Keep the coordinator's allocation even in the one-slot control.
            fixture_cpus = list(map(str, (_cpus or self.fixture_cpus)[:4]))
            cpu_list = ','.join(fixture_cpus)
            count = slots or len(fixture_cpus)
            if count == 1:
                # A slot is a worker queue, not a CPU. Give the serial control
                # its four already-owned CPUs so each real watchdog can start
                # beside its parent. Pinning both to one CPU made 289 complete
                # jobs consume 44s, leaving no time for the real collector.
                # Keep one worker, the complete inventory and the 45s deadline.
                slot_cpus = [taskset_cpu_list(map(int, fixture_cpus))]
            else:
                slot_cpus = [fixture_cpus[index % len(fixture_cpus)] for index in range(count)]
            arrays = '\n'.join([
                f'GATE_SLOTS={count}',
                f'ALL_BUILD_CORES={cpu_list}',
                'CANONICAL=(' + ' '.join(map(shlex.quote, canonical)) + ')',
                'COMPLETION_ORDER=(' + ' '.join(map(shlex.quote, order)) + ')',
                'SLOT_CORES=(' + ' '.join(slot_cpus) + ')',
                'SLOT_LOAD_CORES=(' + ' '.join(slot_cpus) + ')',
                'SLOT_PORTS=(' + ' '.join(str(19000 + 3 * index) for index in range(count)) + ')',
            ])
            script = '\n'.join((prelude, arrays, ledger_functions, placement, scheduler,
                                'trap stop_workers EXIT', stub))
            script_path = directory / 'scheduler.sh'
            script_path.write_text(script)
            def preserve_failure(stdout='', stderr=''):
                saved = preserve_scheduler_failure(root, directory, script, stdout, stderr)
                return f'\nScheduler failure artifacts: {saved}\n'
            # This is a resource cap for walking the complete mocked inventory,
            # not a command latency oracle. Each row still runs the real budget,
            # watchdog and history helpers. Keep 45s setup/teardown slack and
            # 0.5s per scheduled job per slot as the inventory grows. The gate's
            # real row deadlines and every fault assertion remain unchanged.
            row_count = len(canonical) + len(helpers)
            fixture_timeout = 45 + (row_count + 2 * count - 1) // (2 * count)
            try:
                result = subprocess.run(['timeout', '--kill-after=2', str(fixture_timeout), 'taskset', '-c', cpu_list,
                                         'bash', str(script_path)], cwd=root, env=env,
                                        text=True, capture_output=True, timeout=fixture_timeout + 5)
            except subprocess.TimeoutExpired as exc:
                def as_text(value):
                    return value.decode(errors='replace') if isinstance(value, bytes) else value or ''
                evidence = preserve_failure(as_text(exc.stdout), as_text(exc.stderr))
                self.fail(f'Scheduler exceeded the outer fixture deadline.{evidence}')
            output = result.stdout + result.stderr
            if result.returncode:
                output += preserve_failure(result.stdout, result.stderr)
            self.assertEqual(result.returncode, 0, output)
            from _gate_process import cpus as parse_cpus
            observed_cpus = set()
            observed_slots = set()
            try:
                # Collector rows enumerate scored jobs. The three build prerequisites do
                # not emit rows in this fixture, but must still run and finalize cleanly:
                # inspecting only directories that happen to exist can miss a deleted job.
                expected_jobs = set(canonical) | helpers
                self.assertEqual({job.name for job in (directory / 'jobs').iterdir()}, expected_jobs)
                self.assertEqual({job.name for job in (directory / 'started').iterdir()}, expected_jobs)
                for helper in helpers:
                    job = directory / 'jobs' / helper
                    self.assertEqual((job / 'done').read_text(), '0\t0\t0\n', helper)
                    self.assertTrue((job / 'cleaned').exists(), helper)
                for job in (directory / 'jobs').iterdir():
                    assigned_slot, observed_cpu = (job / 'fixture-affinity').read_text().split()
                    self.assertEqual(observed_cpu, slot_cpus[int(assigned_slot)], job.name)
                    observed_cpus.update(map(str, parse_cpus(observed_cpu)))
                    observed_slots.add(int(assigned_slot))
            except (AssertionError, IndexError, ValueError, OSError) as exc:
                # A worker can fail before job_body records its affinity and still publish
                # a recovered completion. Retain its output/ledger before TemporaryDirectory
                # removes the only explanation; a missing witness remains a failed control.
                self.fail(str(exc) + preserve_failure(result.stdout, result.stderr))
            if delayed_completion:
                try:
                    fired = directory / 'delayed-publication'
                    expected_families = {path.name for path in (directory / 'jobs').iterdir()}
                    self.assertEqual({path.name for path in fired.iterdir()}, expected_families)
                    for path in fired.iterdir():
                        events = path.read_text().splitlines()
                        self.assertEqual(len(events), 1, f'{path.name}: completion injection repeated')
                        writer, owner, timestamp = events[0].split('\t')
                        self.assertEqual(writer, owner, f'{path.name}: non-owner published completion')
                        self.assertGreater(float(timestamp), 0)
                except (AssertionError, ValueError, OSError) as exc:
                    self.fail(str(exc) + preserve_failure(result.stdout, result.stderr))
            timed_rows = [line.split('\t') for line in (directory / 'ledger').read_text().splitlines()]
            for row in timed_rows:
                self.assertEqual(len(row), 3)
                self.assertGreaterEqual(float(row[1]), 0)
            counts = tuple(map(int, (directory / 'counts').read_text().split()))
            expected = ((len(canonical), 1) if behavior == 'return' else
                        (len(canonical) - 1, 1) if behavior in ('empty', 'red', 'crash') or remove_atomic_dependency or add_asan_dependency else
                        (len(canonical), 0))
            dependency_reached = (directory / 'dependency-probe-reached').exists()
            dependency_handshake = (directory / 'dependency-handshake').exists()
            dependency_failure = ((directory / 'dependency-failure').read_text()
                                  if (directory / 'dependency-failure').exists() else '')
            # Return the saved path with the verdict diagnostics; callers include this in
            # count assertions so a broken scheduler retains an actionable failure report.
            if counts != expected or (dependency_probe and (not dependency_reached or
                    (bool(dependency_failure) != add_asan_dependency) or
                    (dependency_handshake == add_asan_dependency))):
                output += preserve_failure(result.stdout, result.stderr)
            return dict(ledger=(''.join(f'{v}\t{label}\n' for v, duration, label in timed_rows)).encode(),
                        output=output, counts=counts, script_bytes=len(script.encode()),
                        fixture_cpus=set(fixture_cpus), observed_cpus=observed_cpus,
                        observed_slots=observed_slots,
                        dependency_reached=dependency_reached,
                        dependency_handshake=dependency_handshake,
                        dependency_failure=dependency_failure,
                        atomic_boot_reached=(directory / 'atomic-boot-reached').exists(),
                        exclusivity_failure=((directory / 'exclusivity-failure').read_text()
                                             if (directory / 'exclusivity-failure').exists() else ''),
                        completion=(directory / 'completion-order').read_text().splitlines(),
                        families=[line.split('\t') for line in (directory / 'families.tsv').read_text().splitlines()
                                  if line.split('\t')[0] not in self.helper_jobs],
                        helpers={path.parent.name for path in (directory / 'jobs').glob('*/done')
                                 if path.parent.name in self.helper_jobs},
                        cleaned={path.parent.name for path in (directory / 'jobs').glob('*/cleaned')
                                 if path.parent.name not in self.helper_jobs})

    def test_partial_jobs_use_the_real_scheduler_and_finalizers(self):
        result = self._run_scheduler(slots=2, ordered=False, only_jobs='debug-0 debug-1')
        self.assertEqual(result['counts'], (4, 0), result['output'])
        self.assertEqual(set(result['completion']), {'release', 'split_release', 'debug-0', 'debug-1'})
        self.assertEqual(result['helpers'], {'production_units'})
        self.assertEqual(result['ledger'], b'ok\tcorrectness family release\n'
                         b'ok\tcorrectness family split_release\n'
                         b'ok\tcorrectness family debug-0\nok\tcorrectness family debug-1\n')

    def test_large_gate_script_avoids_single_argument_limit(self):
        root = Path(__file__).resolve().parents[1]
        gate = (root / 'tests/gate.sh').read_text()
        marker = '\nWORKER_PIDS=()\n'
        self.assertEqual(gate.count(marker), 1)
        # Put exactly 64 KiB inside the scheduler slice, not after its end marker.
        padding = ('#' + 'x' * 62 + '\n') * 1024
        with tempfile.TemporaryDirectory(dir=root / 'build') as tmp:
            gate_path = Path(tmp) / 'gate.sh'
            gate_path.write_text(gate.replace(marker, marker + padding, 1))
            result = self.run_scheduler(_gate_path=gate_path, slots=3, ordered=False)
        self.assertGreater(result['script_bytes'], 128 * 1024)
        self.assertEqual(result['counts'], (len(self.canonical), 0), result['output'])
        self.assertCountEqual(result['completion'], self.canonical)

    def test_failure_evidence_survives_a_named_pipe_in_the_fixture(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'build').mkdir()
            directory = root / 'fixture'
            directory.mkdir()
            os.mkfifo(directory / 'pause')
            (directory / 'ledger').write_text('FAIL\t0.001\tfixture\n')
            saved = preserve_scheduler_failure(root, directory, 'actual shell', 'actual stdout', 'actual stderr')
            self.assertTrue(stat.S_ISFIFO((saved / 'pause').stat().st_mode))
            self.assertEqual((saved / 'ledger').read_bytes(), (directory / 'ledger').read_bytes())
            self.assertEqual((saved / 'fixture.sh').read_text(), 'actual shell')
            self.assertEqual((saved / 'command.stdout').read_text(), 'actual stdout')
            self.assertEqual((saved / 'command.stderr').read_text(), 'actual stderr')

    def test_missing_helper_witness_stays_red_and_keeps_its_explanation(self):
        # Reproduce a helper failing before its first observation. Its recovered done
        # marker still releases dependencies, so the ordinary scored rows can all pass;
        # the helper inventory check must fail and preserve the otherwise lost cause.
        with self.assertRaises(AssertionError) as failure:
            self.run_scheduler(slots=3, ordered=False, failure='core_tsan_build',
                               behavior='before-affinity')
        message = str(failure.exception)
        self.assertIn('core_tsan_build', message)
        self.assertIn('Scheduler failure artifacts: ', message)
        saved = Path(message.split('Scheduler failure artifacts: ', 1)[1].strip())
        try:
            helper = saved / 'jobs/core_tsan_build'
            self.assertFalse((helper / 'fixture-affinity').exists())
            self.assertIn('deliberate fixture failure before affinity witness',
                          (helper / 'output.log').read_text())
            self.assertEqual((helper / 'done').read_text(), '17\t0\t1\n')
        finally:
            shutil.rmtree(saved)

    def test_opposite_completion_orders_have_byte_identical_canonical_ledgers(self):
        forward = self.run_scheduler()
        reverse = self.run_scheduler(reverse=True)
        self.assertEqual(forward['completion'],
                         [name for name in self.canonical if name != 'atomic_batteries'] + ['atomic_batteries'])
        self.assertEqual(reverse['completion'],
                         [name for name in self.canonical[::-1] if name != 'atomic_batteries'] + ['atomic_batteries'])
        self.assertEqual(forward['ledger'], reverse['ledger'], forward['output'] + reverse['output'])
        self.assertEqual(forward['observed_cpus'], forward['fixture_cpus'])
        self.assertEqual(reverse['observed_cpus'], reverse['fixture_cpus'])
        self.assertEqual(forward['counts'], (len(self.canonical), 0), forward['output'])
        self.assertEqual({row[0] for row in reverse['families']}, set(self.canonical))
        self.assertEqual(reverse['cleaned'], set(self.canonical))

    def test_empty_fragment_and_explicit_failure_cannot_turn_green(self):
        for behavior in ('empty', 'red'):
            with self.subTest(behavior=behavior):
                result = self.run_scheduler(failure='flipctl', behavior=behavior)
                self.assertEqual(result['counts'], (len(self.canonical) - 1, 1), result['output'])
                self.assertIn(b'FAIL\tflip controller: ramp gate, hold, surge + mix re-maneuvers\n', result['ledger'])

    def test_worker_exit_before_done_is_a_failure(self):
        # Last in completion order, so its deliberate exit cannot block another stub's barrier.
        result = self.run_scheduler(failure=self.canonical[-1], behavior='crash')
        self.assertEqual(result['counts'], (len(self.canonical) - 1, 1), result['output'])
        self.assertIn(b'FAIL\tcorrectness family globcase\n', result['ledger'])

    def test_nonzero_worker_return_cannot_be_hidden_by_a_pass_fragment(self):
        result = self.run_scheduler(failure='flipctl', behavior='return')
        # The observed green row remains evidence; the abnormal return adds its own
        # infrastructure failure instead of silently deleting the partial fragment.
        self.assertEqual(result['counts'], (len(self.canonical), 1), result['output'])
        self.assertIn(b'ok\tflip controller: ramp gate, hold, surge + mix re-maneuvers\n', result['ledger'])
        self.assertIn(b'FAIL\tflip controller: ramp gate, hold, surge + mix re-maneuvers\n', result['ledger'])

    def test_completion_is_not_visible_before_its_record_is_written(self):
        # Publication is independent of completion order, which has its own full-inventory
        # forward/reverse controls above. Three workers still open every family's publication
        # window while the collector runs; 97 synchronized shells on one CPU only add contention.
        result = self.run_scheduler(slots=3, ordered=False, delayed_completion=True)
        self.assertEqual(result['counts'], (len(self.canonical), 0), result['output'])
        with self.assertRaises(AssertionError) as failure:
            self.run_scheduler(slots=3, ordered=False, delayed_completion=True,
                               remove_atomic_publication=True)
        message = str(failure.exception)
        self.assertIn('Scheduler failure artifacts: ', message)
        saved = Path(message.split('Scheduler failure artifacts: ', 1)[1].strip())
        try:
            self.assertTrue(any('completion visible before its record was written' in path.read_text()
                                for path in (saved / 'jobs').glob('*/output.log')),
                            'direct-publication mutant never reached the open-before-write window')
        finally:
            shutil.rmtree(saved)

    def test_limited_workers_reuse_slots_without_losing_or_repeating_jobs(self):
        result = self.run_scheduler(slots=3, ordered=False)
        self.assertCountEqual(result['completion'], self.canonical)
        self.assertEqual(result['counts'], (len(self.canonical), 0), result['output'])
        self.assertEqual(len(result['families']), len(self.canonical))
        self.assertLessEqual({row[1] for row in result['families']}, {'0', '1', '2'})

    def test_atomic_boot_waits_for_all_other_families_and_their_cleanup(self):
        result = self.run_scheduler(slots=3, ordered=False)
        self.assertEqual(result['counts'], (len(self.canonical), 0), result['output'])
        self.assertTrue(result['atomic_boot_reached'])
        self.assertEqual(result['exclusivity_failure'], '')
        self.assertEqual(result['completion'][-1], 'atomic_batteries')
        families = {row[0]: row for row in result['families']}
        atomic_start = float(families['atomic_batteries'][2])
        self.assertTrue(all(float(row[3]) <= atomic_start for name, row in families.items()
                            if name != 'atomic_batteries'))

    def test_removing_atomic_exclusivity_fails_before_its_boot(self):
        result = self.run_scheduler(slots=2, ordered=False, remove_atomic_dependency=True)
        self.assertEqual(result['counts'], (len(self.canonical) - 1, 1), result['output'])
        self.assertFalse(result['atomic_boot_reached'])
        self.assertIn('atomic boot preceded completion of ', result['exclusivity_failure'])
        self.assertIn(b'FAIL\tcorrectness family atomic_batteries\n', result['ledger'])

    def test_one_slot_uses_the_same_queue_without_losing_coverage(self):
        result = self.run_scheduler(slots=1)
        self.assertCountEqual(result['completion'], self.canonical)
        self.assertEqual(result['counts'], (len(self.canonical), 0), result['output'])
        self.assertEqual({row[1] for row in result['families']}, {'0'})
        self.assertEqual(result['observed_slots'], {0})
        self.assertEqual(result['observed_cpus'], result['fixture_cpus'])
        self.assertEqual(result['cleaned'], set(self.canonical))

    def test_failed_prerequisite_cannot_leave_the_queue_waiting_forever(self):
        result = self.run_scheduler(slots=2, ordered=False, failure='release', behavior='crash')
        self.assertEqual(result['counts'], (len(self.canonical) - 1, 1), result['output'])
        self.assertIn(b'FAIL\tcorrectness family release\n', result['ledger'])
        self.assertEqual(result['helpers'], {'production_units', 'core_tsan_build', 'waits_tsan_build', 'racefix_tsan_build', 'tailgen_build', 'redis_tcl'})
        self.assertCountEqual(result['completion'], [name for name in self.canonical if name != 'release'])

    def test_release_boots_do_not_wait_for_independent_asan_build(self):
        result = self.run_scheduler(slots=2, ordered=False, dependency_probe=True)
        self.assertEqual(result['counts'], (len(self.canonical), 0), result['output'])
        self.assertEqual(result['helpers'], {'production_units', 'core_tsan_build', 'waits_tsan_build', 'racefix_tsan_build', 'tailgen_build', 'redis_tcl'})
        self.assertCountEqual(result['completion'], self.canonical)
        self.assertTrue(result['dependency_reached'], result['output'])
        self.assertTrue(result['dependency_handshake'], result['output'])
        self.assertEqual(result['dependency_failure'], '', result['output'])
        self.assertLess(result['completion'].index('release_batteries'), result['completion'].index('asan'))
        families = {row[0]: row for row in result['families']}
        self.assertGreaterEqual(float(families['release_batteries'][2]), float(families['release'][3]))

        broken = self.run_scheduler(slots=2, ordered=False, dependency_probe=True,
                                    add_asan_dependency=True)
        self.assertEqual(broken['counts'], (len(self.canonical) - 1, 1), broken['output'])
        self.assertTrue(broken['dependency_reached'], broken['output'])
        self.assertFalse(broken['dependency_handshake'], broken['output'])
        self.assertEqual(broken['dependency_failure'],
                         'release correctness blocked by unfinished ASAN\n', broken['output'])
        self.assertIn(b'FAIL\tcorrectness family asan\n', broken['ledger'])
        self.assertCountEqual(broken['completion'], [name for name in self.canonical if name != 'asan'])


class PersistfixWiring(unittest.TestCase):
    def test_fused_shutdown_work_requires_complete_matching_counters(self):
        import copy
        from shutdown_report import require_fused_work

        good = dict(thread_mode='1s', work=dict(kind='fused', unified=7),
                    threads=[dict(tid=0, role='fused', ops=3), dict(tid=1, role='fused', ops=4)])
        self.assertEqual(require_fused_work(good), 7)
        mutants = []
        for field, value in [('thread_mode', '2s'), ('threads', []),
                             ('work', dict(kind='fused', unified=0)),
                             ('work', dict(kind='fused', unified=8)),
                             ('work', dict(kind='split', unified=7)),
                             ('work', dict(kind='fused', unified=7, dispatched=7))]:
            bad = copy.deepcopy(good)
            bad[field] = value
            mutants.append(bad)
        for field, value in [('role', 'io'), ('ops', None), ('tid', 0)]:
            bad = copy.deepcopy(good)
            bad['threads'][1][field] = value
            mutants.append(bad)
        for bad in mutants:
            with self.subTest(report=bad), self.assertRaises(SystemExit):
                require_fused_work(bad)

    def test_driver_identity_and_recovery_diagnostics(self):
        import persistfix
        self.assertTrue(persistfix.self_test())

    def test_recovery_requires_owned_pid_reply_and_records_the_peer(self):
        import persistfix
        from unittest.mock import Mock

        with tempfile.TemporaryDirectory() as temporary:
            run = persistfix.Run(SimpleNamespace(artifacts=Path(temporary), mode='1s',
                                                case='kill', port=19000))
            run.boots = 2
            run.process = SimpleNamespace(pid=12345, poll=lambda: None)
            run.identity = dict(pid=12345, run_id='owned-peer-test', ready=False)
            run.log_path = run.root / 'server-2.log'
            run.log_path.touch()  # Reproduce the landing's empty recovery log.
            peer = Mock()
            with patch.object(persistfix, 'check_port_owner', return_value=True), \
                    patch.object(persistfix, 'process_cmdline', return_value='foreign-server'), \
                    patch.object(persistfix, 'Resp', return_value=peer) as resp:
                # Even a responding endpoint cannot replace this child's banner.
                peer.cmd.return_value = b'# Server\r\nprocess_id:12345\r\n'
                self.assertFalse(run.ready())
                resp.assert_not_called()
                run.log_path.write_text('listening on 127.0.0.1:19000\n')
                # Connect succeeded; the endpoint has not answered a protocol request.
                peer.cmd.side_effect = ConnectionResetError('pre-start connection')
                self.assertFalse(run.ready())
                peer.close.assert_called_once()
                peer.reset_mock()
                peer.cmd.side_effect = [b'# Server\r\nprocess_id:12345\r\n', b'PONG']
                self.assertTrue(run.ready())
                self.assertEqual(peer.cmd.call_args_list, [(('INFO', 'Server'),), (('PING',),)])
                self.assertIs(run.ready_client, peer)
                self.assertEqual(run.clients, [peer])
                peer.close.assert_not_called()
                identity = json.loads((run.root / 'server-2.json').read_text())
                self.assertTrue(identity['ready'])
                self.assertEqual(identity['info']['process_id'], '12345')
                run.clients.pop().close()
                peer.cmd.side_effect = None
                for reply in (b'process_id:54321\r\n', b'# Server\r\n'):
                    peer.cmd.return_value = reply
                    for action in (run.ready, run.client):
                        peer.reset_mock()
                        with self.assertRaisesRegex(AssertionError, 'persistence peer PID mismatch'):
                            action()
                        peer.cmd.assert_called_once_with('INFO', 'Server')
                        peer.close.assert_called_once()
                        self.assertEqual(run.clients, [])
            events = [json.loads(line) for line in (run.root / 'processes.jsonl').read_text().splitlines()]
            self.assertEqual(events[0]['event'], 'unanswered_peer')
            self.assertIn('ConnectionResetError', events[0]['error'])
            self.assertEqual([row['observed_pid'] for row in events[1:]],
                             ['12345', '54321', '54321', None, None])
            self.assertEqual([row['event'] for row in events[1:]],
                             ['ready', 'ready', 'client', 'ready', 'client'])
            self.assertTrue(all(row['boot'] == 2 for row in events))
            self.assertTrue(all(row['pid'] == 12345 and row['port'] == 19000 for row in events))

    def test_driver_reuses_stopped_port_but_refuses_live_listener(self):
        import errno
        import socket
        import persistfix

        # No server process: one loopback socket pair recreates the gate's
        # active-close teardown. The plain-bind control must witness TIME_WAIT.
        with socket.socket() as listener:
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            listener.bind(('127.0.0.1', int(os.environ.get('GATE_TEST_PORT', '0'))))
            listener.listen(1)
            listener.settimeout(2)
            port = listener.getsockname()[1]
            with self.assertRaises(OSError) as busy:
                persistfix.guard_port(port)
            self.assertEqual(busy.exception.errno, errno.EADDRINUSE)
            with socket.create_connection(('127.0.0.1', port), timeout=2) as peer:
                accepted, _ = listener.accept()
                accepted.close()
                self.assertEqual(peer.recv(1), b'')
        with socket.socket() as plain_guard:
            with self.assertRaises(OSError) as stale:
                plain_guard.bind(('127.0.0.1', port))
            self.assertEqual(stale.exception.errno, errno.EADDRINUSE,
                             'negative control must enter the TIME_WAIT bind window')
        try:
            persistfix.guard_port(port)
        except OSError as error:
            self.fail(f'stopped gate port must be reusable after TIME_WAIT: {error}')

    def test_live_rows_receive_reaped_slot_and_private_artifacts(self):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        boot_helper = gate[gate.index('\ntxn_proof_boot(){'):
                           gate.index('\nstop(){', gate.index('\ntxn_proof_boot(){'))]
        body = gate[gate.index('# ---- AOF sync policies,'):
                    gate.index('\nAOF_EVERY_DIR=')]
        stub = r'''set -eu
CORES=112-119; GATE_RATIO=6:2; PORT=19000; CANDIDATE_BINARY=/unused-candidate
owned=0; SRV=0
boot(){ [ "$GATE_TXN_FUSED" = 0 ] && [ "$owned" = 0 ] || return 1; owned=1; SRV=1; }
boot_fused(){ [ "$GATE_TXN_FUSED" = 1 ] && [ "$owned" = 0 ] || return 1; owned=1; SRV=1; }
kill(){ [ "$owned" = 1 ]; }
wait(){ [ "$owned" = 1 ]; owned=0; }
stop(){ wait "$SRV"; SRV=0; }
settle(){ :; }
quiet_wait(){ :; }
row_begin(){ :; }
ok(){ :; }
bad(){ printf '%s\n' "$*" >&2; exit 1; }
py(){ :; }
python3(){
  [ "$owned" = 0 ] && [ "$SRV" = 0 ] || {
    echo 'persistfix driver requires a stopped, reaped gate server' >&2; exit 1;
  }
  printf '%s\n' "$*" >> "$TMPDIR/drivers"
}
'''
        with tempfile.TemporaryDirectory(dir=root / 'build') as temporary:
            directory = Path(temporary)
            for fused in ('0', '1'):
                for engine in ('epoll', 'uring'):
                    result = subprocess.run(['bash', '-c', stub + boot_helper + '\n' + body], cwd=root,
                        env=dict(os.environ, TMPDIR=temporary, NET_IO=engine, GATE_TXN_FUSED=fused),
                        text=True, capture_output=True, timeout=5)
                    self.assertEqual(result.returncode, 0, result.stderr)
            calls = [shlex.split(line) for line in (directory / 'drivers').read_text().splitlines()]
            expected = [['tests/splitroute.py', 'tests/persistfix.py', '--binary', '/unused-candidate', '--mode', mode,
                         '--case', case, '--net-io', engine, '--cores', '112-119',
                         '--ratio', '6:2', '--port', '19000', '--artifacts', temporary + '/persistfix']
                        for fused in ('0', '1') for engine in ('epoll', 'uring') for mode in ('2s', '1s')
                        for case in ('kill', 'term')]
            self.assertEqual(calls, expected)
            for fused, before, after in [('0', '0) boot "$@"', '0) boot_fused "$@"'),
                                         ('1', '1) boot_fused "$@"', '1) boot "$@"')]:
                broken = boot_helper.replace(before, after)
                self.assertNotEqual(broken, boot_helper)
                result = subprocess.run(['bash', '-c', stub + broken + '\n' + body], cwd=root,
                    env=dict(os.environ, TMPDIR=temporary, NET_IO='epoll', GATE_TXN_FUSED=fused),
                    text=True, capture_output=True, timeout=5)
                self.assertNotEqual(result.returncode, 0, 'wrong boot selector survived')
                self.assertIn('AOF always purpose boot', result.stderr)

    def test_unit_row_requires_build_and_success_in_its_own_job(self):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        body = gate[gate.index('job_persistfix_units(){'):gate.index('\njob_core_units(){')]
        dependencies = gate[gate.index('job_dependencies(){'):gate.index('\njob_ready(){')]
        stub = r'''set -eu
CORES=112-127
row_begin(){ :; }
unit_ready(){ [ "$1" = persistfix-units ] && [ "$READY" = 1 ]; }
taskset(){
  case "$*" in
    '-c 112-127 python3 tests/persistfix_checks.py')
      echo checked >> "$TMPDIR/calls"; return "$CHECK_RC" ;;
    '-c 112-127 ./build/persistfix-unit blocking')
      echo blocking >> "$TMPDIR/calls"; return "$BLOCKING_RC" ;;
    *) return 99 ;;
  esac
}
ok(){ printf 'ok\t%s\n' "$1"; }
bad(){ printf 'FAIL\t%s\n' "$1"; }
'''
        for ready, status, blocking in ((1, 0, 0), (0, 0, 0), (1, 1, 0), (1, 0, 1)):
            with self.subTest(ready=ready, status=status, blocking=blocking), tempfile.TemporaryDirectory(dir=root / 'build') as temporary:
                result = subprocess.run(['bash', '-c', stub + body + dependencies +
                                         '\njob_dependencies persistfix_units\njob_persistfix_units'],
                    cwd=root, env=dict(os.environ, TMPDIR=temporary, READY=str(ready), CHECK_RC=str(status),
                                       BLOCKING_RC=str(blocking)),
                    text=True, capture_output=True, timeout=5)
                self.assertEqual(result.returncode, 0, result.stderr)
                verdict = 'ok' if ready and status == blocking == 0 else 'FAIL'
                self.assertEqual(result.stdout.splitlines(), ['production_units',
                    verdict + '\tAOF publication/shutdown witnesses + negative controls'])
                self.assertEqual((Path(temporary) / 'calls').exists(), bool(ready))


class TSANWiring(unittest.TestCase):
    def run_rows(self, kind='core', failure='', ready=True, topology_failure='', slowlog_failure=''):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        helpers = gate[gate.index('tsan_unit(){'):gate.index('\njob_production_units(){')]
        first, after = ('job_core_units(){', 'job_storage_units(){') if kind == 'core' else ('job_wait_units(){', 'job_readonly(){')
        body = gate[gate.index(first):gate.index(after)]
        stub = r'''set -u
CORE_TSAN=/unused-core-tsan; WAITS_TSAN=/unused-waits-tsan; CORES=0-7
quiet_wait(){ :; }
row_begin(){ :; }
taskset(){ timeout "$@"; }
unit_ready(){ [ "$1" != rltopo-unit ] || [ "$TOPOLOGY_FAILURE" != build ]; }
# The gate's non-interactive PATH need not contain ripgrep, even if the developer's does.
rg(){ echo 'rg: command not found' >&2; return 127; }
ok(){ printf 'ok\t%s\n' "$1" >> "$RUN_DIR/rows"; }
bad(){ printf 'FAIL\t%s\n' "$1" >> "$RUN_DIR/rows"; }
timeout(){
  local argv="$*" selected=${@: -1}
  case "$argv" in
    *slowlog-completion-negative*)
      printf 'negative\t%s\n' "$selected" >> "$RUN_DIR/calls"
      [ "$SLOWLOG_FAILURE" != status ] || return 0
      [ "$SLOWLOG_FAILURE" != witness ] || return 1
      echo 'FAIL core concurrency: slowlog threshold decision and identity capture precede Done'
      return 1;;
    *"$CORE_TSAN"*|*"$WAITS_TSAN"*)
      printf 'tsan\t%s\n' "$selected" >> "$RUN_DIR/calls"
      [ "$TSAN_OPTIONS" = halt_on_error=1:exitcode=66 ] || return 89
      [ "$FAILURE" != unavailable ] || return 127
      [ "$FAILURE" != runtime ] || return 66
      [ "$FAILURE" != report ] || echo 'WARNING: ThreadSanitizer: data race'
      [ "$FAILURE" != witness ] || return 0
      if [[ "$argv" == *"$CORE_TSAN"* ]]; then
        printf 'PASS core concurrency %s (state assertions fired)\n' "$selected"
      else printf 'waits unit: PASS\n'; fi;;
    *)
      printf 'control\t%s\n' "$selected" >> "$RUN_DIR/calls"
      [ "$FAILURE" != control ] || return 1
      if [[ "$argv" == *./build/rltopo-unit* ]]; then
        local suffix=
        case "$TOPOLOGY_FAILURE" in
          witness) return 0;;
          wrong-mode) selected=invalid;;
          suffix) suffix=' unexpected';;
        esac
        printf 'PASS rltopo %s (demotions, zero retries, negative controls, arm transients)%s\n' "$selected" "$suffix"
        [ "$TOPOLOGY_FAILURE" != runtime ] || return 1
      fi;;
  esac
}
'''
        with tempfile.TemporaryDirectory(dir=root / 'build') as temporary:
            directory = Path(temporary)
            (directory / 'build').mkdir()
            (directory / 'unit-ready').mkdir()
            if ready:
                for name in ('core-concurrency-tsan', 'waits-unit-tsan'):
                    (directory / 'unit-ready' / name).touch()
            result = subprocess.run(['bash', '-c', stub + helpers + body + '\n' + first.split('(')[0]],
                cwd=directory, env=dict(os.environ, RUN_DIR=temporary, TMPDIR=temporary,
                                       FAILURE=failure, TOPOLOGY_FAILURE=topology_failure,
                                       SLOWLOG_FAILURE=slowlog_failure),
                capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stderr)
            return [line.split('\t') for line in (directory / 'rows').read_text().splitlines()], \
                   [line.split('\t') for line in (directory / 'calls').read_text().splitlines()]

    def test_core_rows_execute_both_matching_controls(self):
        rows, calls = self.run_rows()
        selections = 'watch lifetime drain route snapshot config notify'.split()
        self.assertEqual(rows, [['ok', 'core concurrency ' + case] for case in selections] +
                         [['ok', f'read-local topology demotion ({mode})'] for mode in ('1s',)])
        self.assertEqual([case for mode, case in calls if mode == 'tsan'], selections)
        self.assertEqual([case for mode, case in calls if mode == 'control'], selections + ['1s'])
        self.assertEqual([case for mode, case in calls if mode == 'negative'],
                         ['slowlog-completion-negative'])

    def test_slowlog_negative_requires_failure_and_exact_witness(self):
        for failure in ('status', 'witness'):
            with self.subTest(failure=failure):
                rows, _ = self.run_rows(slowlog_failure=failure)
                self.assertEqual([row[0] for row in rows], ['ok', 'FAIL'] + ['ok'] * 6)

    def test_core_runtime_report_unavailability_and_missing_witness_all_fail(self):
        for failure in ('runtime', 'report', 'unavailable', 'witness', 'control'):
            with self.subTest(failure=failure):
                # Poison the independent topology witnesses too: this job now emits nine rows.
                rows, calls = self.run_rows(failure=failure, topology_failure='witness')
                self.assertEqual([row[0] for row in rows], ['FAIL'] * 8)
                if failure == 'control':
                    self.assertTrue(all(mode == 'control' for mode, _ in calls))
        rows, calls = self.run_rows(ready=False, topology_failure='witness')
        self.assertEqual([row[0] for row in rows], ['FAIL'] * 8)
        self.assertTrue(all(mode in ('control', 'negative') for mode, _ in calls))

    def test_topology_rows_require_ready_success_and_exact_witness(self):
        for failure in ('build', 'runtime', 'witness', 'wrong-mode', 'suffix'):
            with self.subTest(failure=failure):
                rows, calls = self.run_rows(topology_failure=failure)
                self.assertEqual([row[0] for row in rows], ['ok'] * 7 + ['FAIL'])
                self.assertEqual(rows[-1:], [['FAIL', f'read-local topology demotion ({mode})']
                                            for mode in ('1s',)])
                self.assertEqual([case for mode, case in calls if case in ('1s', '2s')],
                                 [] if failure == 'build' else ['1s'])

    def test_waits_keeps_existing_rows_and_adds_one_tsan_execution(self):
        rows, calls = self.run_rows(kind='waits')
        self.assertEqual([row[0] for row in rows], ['ok', 'ok'])
        self.assertEqual(len([1 for mode, _ in calls if mode == 'tsan']), 1)
        rows, _ = self.run_rows(kind='waits', failure='unavailable')
        self.assertEqual([row[0] for row in rows], ['FAIL', 'ok'])

    def test_core_build_instruments_every_dependency_and_failed_build_publishes_no_ready_marker(self):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        bodies = gate[gate.index('job_core_tsan_build(){'):gate.index('tsan_unit(){')]
        makefile = (root / 'Makefile').read_text().replace('\\\n', ' ')
        production = set()
        for line in makefile.splitlines():
            if line.startswith('SRC '):
                production.update(line.split('=', 1)[1].split())
        helpers = {str(p.relative_to(root)) for p in (root / 'third_party/lua/helpers').glob('*.c')}
        self.assertEqual(len(helpers), 6, 'all Lua helper C units are instrumented')
        expected = production - {'src/main.cc'} | {'tests/core_concurrency_unit.cc'} | helpers
        with tempfile.TemporaryDirectory(dir=root / 'build') as temporary:
            directory = Path(temporary)
            stub = r'''set -u
CORE_TSAN="$RUN_DIR/core"; WAITS_TSAN="$RUN_DIR/waits"; BUILD_CORES=0-7
pausable(){ printf '%s\0' "$@" > "$RUN_DIR/argv"; return "$BUILD_RC"; }
'''
            for rc in (0, 1):
                ready = directory / 'unit-ready' / 'core-concurrency-tsan'
                ready.unlink(missing_ok=True)
                result = subprocess.run(['bash', '-c', stub + bodies + '\njob_core_tsan_build'], cwd=root,
                    env=dict(os.environ, RUN_DIR=temporary, TMPDIR=temporary, BUILD_RC=str(rc)),
                    text=True, capture_output=True, timeout=5)
                self.assertEqual(result.returncode, rc)
                self.assertEqual(ready.exists(), rc == 0)
                args = (directory / 'argv').read_bytes().decode().rstrip('\0').split('\0')
                index = args.index('tests/parbuild.sh')
                flags = args[index + 3]
                self.assertIn('-fsanitize=thread', flags)
                self.assertIn('-DTOMO_CORE_CONCURRENCY_TEST', flags)
                self.assertIn('-DTOMO_SPLIT_BUILD=1', flags)
                self.assertNotIn('-fsanitize=address', flags)
                self.assertEqual(set(args[index + 5:]), expected)
                self.assertFalse(any(arg.endswith('.o') for arg in args))

    def test_parallel_build_c_linkage_and_lua_header_cache_invalidation(self):
        root = Path(__file__).resolve().parent.parent
        with tempfile.TemporaryDirectory(dir=root / 'build') as temporary:
            directory = Path(temporary)
            for folder in ('src', 'tests', 'third_party/lua/helpers'):
                (directory / folder).mkdir(parents=True, exist_ok=True)
            header = directory / 'third_party/lua/helpers/value.h'
            header.write_text('#define VALUE 17\n')
            (directory / 'third_party/lua/helpers/value.c').write_text(
                '#include "value.h"\nint helper(void) { return VALUE; }\n')
            (directory / 'src/probe.cc').write_text(
                '#include <cstdio>\nextern "C" int helper(void);\n'
                'int main() { std::printf("%d\\n", helper()); }\n')
            argv = ['bash', str(root / 'tests/parbuild.sh'), str(directory / 'probe'),
                    str(directory / 'objects'), '-std=c++20 -O0', '',
                    'src/probe.cc', 'third_party/lua/helpers/value.c']
            for value in (17, 23):
                header.write_text(f'#define VALUE {value}\n')
                built = subprocess.run(argv, cwd=directory, capture_output=True, text=True, timeout=15)
                self.assertEqual(built.returncode, 0, built.stderr)
                result = subprocess.check_output([str(directory / 'probe')], text=True)
                self.assertEqual(result, f'{value}\n')


class CompleteTierDispatch(unittest.TestCase):
    def test_real_coordinator_keeps_full_jobs_and_measures_only_after_join(self):
        import gateplan
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        start = gate[gate.index('plan_jobs(){'):gate.index('\ncollect_job(){')]
        start += '\n' + gate[gate.index('job_dependencies(){'):gate.index('\njob_ready(){')]
        # Keep the real quick exit, collectors and ABBA background/wait dispatch. Replace only
        # the workload boundaries; a premature measurement, lost full job or wrong argv fails.
        coordinator = gate[gate.index('\nstart_workers\n'):
                           gate.index('\ncase "$ABBA_RC" in')]
        ledger = next(line for line in gate.splitlines() if line.startswith('LEDGER=${GATE_LEDGER:'))
        # Exercise the reviewed 32-thread ABBA geometry. The planner correctly refuses an
        # unreviewed 8-thread measurement before reaching this coordinator boundary.
        topology = {cpu: frozenset((cpu, cpu + 1000)) for cpu in range(64)}
        topology.update({cpu + 1000: group for cpu, group in list(topology.items())})
        full_only = {'asan_batteries', 'replyoff', 'zc', 'rldbg', 'rlcache',
                     'differ-split', 'differ-armed', 'globcase'}
        stub = r'''
GATE_SLOTS=0; PASS=0; FAIL=0; EXPECT_QUICK=419; GATE_STARTED=$SECONDS; JOINED=0
GATE_PARTIAL=0
source tests/gate_subset.sh
TMPDIR="$RUN_DIR"; PORT=9999
mkdir -p "$RUN_DIR/unit-ready"; touch "$RUN_DIR/unit-ready/tailgen"
LEDGER="$RUN_DIR/ledger"; TIMINGS="$RUN_DIR/timings"; : > "$LEDGER"; : > "$TIMINGS"
phase(){ printf 'PHASE %s\n' "$1" >> "$EVENTS"; }
program_state(){ :; }
candidate_identity(){ :; }
quiet_wait(){ :; }
row_begin(){ :; }
collect_job(){
  local required=("$1") child
  case "$1" in
    differ-split) required=(differ-split-0 differ-split-1 differ-equivalence);;
    differ-armed) required=(differ-armed-0 differ-armed-1);;
  esac
  for child in "${required[@]}"; do
    case " ${JOB_NAMES[*]} " in *" $child "*) ;; *) echo "unreached job $child" >&2; exit 71;; esac
  done
  printf 'COLLECT %s\n' "$1" >> "$EVENTS"
}
join_workers(){ JOINED=1; printf 'JOIN\n' >> "$EVENTS"; }
taskset(){ :; }
set_slot(){ :; }
stop(){ :; }
ok(){ :; }
bad(){ exit 75; }
boot_fused(){
  [ "$JOINED" = 1 ] || { echo 'measurement before worker join' >&2; exit 72; }
}
py(){ printf 'TAILGEN\n' >> "$EVENTS"; }
python3(){
  # This new serverless output resolver is not an ABBA measurement. Let the actual parser
  # resolve its destination before recording the one real background dispatch below.
  if [ "$1" = - ]; then command "$WIRE_PYTHON" "$@"; return; fi
  if [ "$1" = tests/gate_history.py ]; then printf "fixture-context\n"; return 0; fi
  if [ "$1" = tests/differ_fanout.py ]; then return 0; fi
  [ "$1" = tests/gateprod.py ] && [ "$2" = --run ] || return 74
  [ "$JOINED" = 1 ] || { echo 'measurement before worker join' >&2; return 72; }
  case " ${JOB_NAMES[*]} " in *' abba '*|*' perf '*) return 73;; esac
  printf 'ABBA\n' >> "$EVENTS"
  printf '%s\0' "$@" > "$RUN_DIR/argv"
}
'''
        with tempfile.TemporaryDirectory(dir=root / 'build') as temporary:
            for purpose in ('iteration', 'push', 'release', 'full', 'quick'):
                with self.subTest(purpose=purpose):
                    with patch.dict(os.environ, {}, clear=True):
                        args = gateplan.parser().parse_args([purpose, '--server-cores', '0-31',
                                                            '--load-cores', '32-63'])
                    plan = gateplan.make_plan(args, topology=topology, available=set(topology),
                                              check_available=False)
                    directory = Path(temporary) / purpose
                    directory.mkdir()
                    env = dict(os.environ, RUN_DIR=str(directory), EVENTS=str(directory / 'events'),
                               WIRE_PYTHON=sys.executable)
                    env.pop('GATE_LEDGER', None)
                    script = gateplan.shell_plan(plan) + ledger + '\nprintf "%s\\n" "$LEDGER"\n'
                    result = subprocess.run(['bash', '-uc', script + stub + start + coordinator],
                        cwd=root, env=env, text=True, capture_output=True, timeout=5)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertEqual(result.stdout.splitlines()[0], str(root / f'build/gate-ledger-{purpose}.txt'))
                    events = (directory / 'events').read_text().splitlines()
                    self.assertEqual(events.count('COLLECT climonfix'), 1,
                                     'climonfix shutdown rows must be collected in every correctness tier')
                    self.assertEqual(events.count('TAILGEN'), 1)
                    self.assertLess(events.index('JOIN'), events.index('TAILGEN'))
                    collected = {event.removeprefix('COLLECT ') for event in events if event.startswith('COLLECT ')}
                    if purpose == 'quick':
                        self.assertFalse(collected & full_only)
                        self.assertNotIn('ABBA', events)
                    else:
                        self.assertTrue(full_only <= collected)
                        self.assertEqual(events.count('ABBA'), 1)
                        self.assertLess(events.index('JOIN'), events.index('ABBA'))
                        final_join = len(events) - 1 - events[::-1].index('JOIN')
                        self.assertTrue(all(index < final_join for index, event in enumerate(events)
                                            if event.startswith('COLLECT ')))
                        argv = (directory / 'argv').read_bytes().decode().rstrip('\0').split('\0')
                        self.assertEqual(argv[:2], ['tests/gateprod.py', '--run'])
                        self.assertEqual(argv[argv.index('--subset') + 1],
                                         'smoke' if purpose == 'iteration' else 'full')
                        self.assertEqual(argv[-2:], ['--output', str(directory / 'abba')])
                        if purpose == 'iteration':
                            # Both serial instruments follow the worker barrier. Removing
                            # all joins must fail at the first instrument, before any load.
                            barrier = '\njoin_workers\n'
                            self.assertEqual(coordinator.count(barrier), 2)
                            poisoned = coordinator.replace(barrier, '\n')
                            (directory / 'events').unlink()
                            (directory / 'argv').unlink()
                            result = subprocess.run(
                                ['bash', '-uc', script + stub + start + poisoned + '\nexit "$ABBA_RC"\n'],
                                cwd=root, env=env, text=True, capture_output=True, timeout=5)
                            self.assertEqual(result.returncode, 72, result.stdout + result.stderr)
                            self.assertIn('measurement before worker join', result.stderr)
                            self.assertNotIn('ABBA', (directory / 'events').read_text().splitlines())
                            self.assertFalse((directory / 'argv').exists())


class PerfCandidateDispatch(unittest.TestCase):
    def dispatch(self, build_candidate, build_rc=0, unquiet=False):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        start = gate.index('if [ "$TIER" = perf ]; then')
        branch = gate[start:gate.index('\nPASS=0; FAIL=0', start)]
        # Exercise the real branch with shell stubs: neither make, taskset, nor ABBA executes.
        stub = '''set -u
TIER=perf; BUILD_CORES=0-15; BUILD_JOBS=16
ABBA_ARGS=(--candidate-binary "$RUN_DIR/candidate")
taskset(){ printf 'BUILD %s\\n' "$*" >> "$EVENTS"; return "$BUILD_RC"; }
exec(){ printf 'ABBA %s\\n' "$*" >> "$EVENTS"; }
'''
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            events = directory / 'events'
            env = dict(os.environ, RUN_DIR=temporary, EVENTS=str(events),
                       BUILD_CANDIDATE=str(build_candidate), BUILD_RC=str(build_rc),
                       GATE_QUIET_FILE=str(directory / 'missing-quiet') if unquiet else '')
            result = subprocess.run(['bash', '-c', stub + branch], cwd=root, env=env,
                                    text=True, capture_output=True, timeout=5)
            return result, events.read_text().splitlines() if events.exists() else []

    def test_omitted_candidate_builds_before_abba(self):
        result, events = self.dispatch(1)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(events), 2)
        self.assertEqual(events[0], 'BUILD -c 0-15 make -j16')
        self.assertTrue(events[1].startswith('ABBA python3 tests/gateprod.py --run --candidate-binary '))

    def test_explicit_candidate_bypasses_build(self):
        result, events = self.dispatch(0)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(events), 1)
        self.assertTrue(events[0].startswith('ABBA '))

    def test_failed_build_cannot_measure_stale_candidate(self):
        result, events = self.dispatch(1, 17)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(events, ['BUILD -c 0-15 make -j16'])
        self.assertIn('candidate build failed', result.stderr)

    def test_unquiet_box_cannot_start_candidate_build(self):
        result, events = self.dispatch(1, unquiet=True)
        self.assertEqual(result.returncode, 3)
        self.assertEqual(events, [])
        self.assertIn('candidate build not started', result.stderr)


class ShutdownBootWiring(unittest.TestCase):
    def test_shutdown_live_geometry_and_explicit_save_overrides(self):
        from shutdown_persist import boot_argv
        for mode in ('1s', '2s'):
            args = SimpleNamespace(binary=Path('/unused/tomokv'), cores='112-127', port=17991,
                                   mode=mode, net_io='epoll', ratio='6:2')
            argv = boot_argv(args, Path('/unused/data'))
            self.assertEqual('--ratio' in argv, mode == '2s',
                             'shutdown proof must omit --ratio in 1s')
            if mode == '2s': self.assertEqual(argv[argv.index('--ratio') + 1], '6:2')
            self.assertNotIn('--save', argv, 'shutdown proof must exercise the default save schedule')
            for save in ('', '3600 1'):
                self.assertEqual(boot_argv(args, Path('/unused/data'), save)[-2:], ['--save', save])

    def test_generic_boots_disable_save_but_keep_explicit_overrides(self):
        root = Path(__file__).resolve().parents[1]
        gate = (root / 'tests/gate.sh').read_text()
        functions = gate[gate.index('boot_selects_split(){'):gate.index('boot_log_tail(){')]
        functions += gate[gate.index('boot(){'):gate.index('stop(){')]
        # Execute the real launch/boot argv construction. Stub process launch and port checks;
        # an empty seq suppresses the readiness loop, so there is no listener or socket access.
        with tempfile.TemporaryDirectory(dir=root / 'build') as directory:
            for boot in ('boot', 'boot_fused'):
                for extra in ('', "--save '3600 1'", "--databases 16"):
                    script = '''
quiet_wait(){ :; }
guard_port(){ :; }
boot_log_tail(){ :; }
seq(){ :; }
taskset(){ printf '%s\\0' "$@" > "$TMPDIR/argv"; }
CORES=112-127; PORT=17991; GATE_RATIO=6:2
''' + functions + f'\n{boot} /bin/true {extra}\nwait "$SRV"\n'
                    result = subprocess.run(['bash'], input=script, text=True, capture_output=True,
                                            env=dict(os.environ, TMPDIR=directory), timeout=5)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    argv = (Path(directory) / 'argv').read_bytes().decode().strip('\0').split('\0')
                    saves = [argv[i + 1] for i, word in enumerate(argv) if word == '--save']
                    self.assertEqual(saves, ['', '3600 1'] if '--save' in extra else [''],
                                     'generic boot disables save before row overrides')
                    self.assertEqual('--ratio' in argv, boot == 'boot')
                    databases = [argv[i + 1] for i, word in enumerate(argv) if word == '--databases']
                    self.assertEqual(databases, ['16'] if '--databases' in extra else ['1'])
        for name in ('tlsboot', 'zcboot', 'reject_boot'):
            body = gate[gate.index(name + '(){'):].split('\n}', 1)[0]
            self.assertIn("--save ''", body, name + ' must also disable shutdown snapshots')
        for name in ('aof_rewrite_matrix.sh', 'aof_rewrite_trigger_matrix.sh'):
            body = (root / 'tests' / name).read_text().split('boot_server() {', 1)[1].split('\n}', 1)[0]
            self.assertIn("--save ''", body, 'AOF recovery proof must disable shutdown snapshots')


class TlsBootGeometry(unittest.TestCase):
    def test_partial_mode_engine_defaults_allow_explicit_overrides(self):
        root = Path(__file__).resolve().parents[1]
        gate = (root / 'tests/gate.sh').read_text()
        helper = gate[gate.index('boot_selects_split(){'):gate.index('launch(){')] + \
                 gate[gate.index('tlsboot(){'):].split('\n}', 1)[0] + '\n}\n'
        with tempfile.TemporaryDirectory(dir=root / 'build') as directory:
            for args, mode, engine in [([], 'fused', 'epoll'),
                    (['--thread-mode', '2s', '--net-io', 'uring'], '2s', 'uring')]:
                script = '''
quiet_wait(){ :; }
guard_port(){ :; }
seq(){ :; }
taskset(){ printf '%s\\0' "$@" > "$TMPDIR/argv"; }
CORES=8-15; PORT=21100; TLS_PORT=21101; GATE_RATIO=6:2
CANDIDATE_BINARY=/unused/tomokv; SPLIT_BINARY=/unused/tomokv-split; ASAN=/unused/asan; SPLIT_ASAN=/unused/split-asan; TLS_DIR=/unused/tls
''' + helper + '\ntlsboot no "$@"\nwait "$SRV"\n'
                run = subprocess.run(['bash', '-c', script, 'tlsboot', *args],
                    capture_output=True, text=True, timeout=5,
                    env=dict(os.environ, TMPDIR=directory, GATE_TXN_FUSED='1', GATE_NET_IO='epoll'))
                self.assertEqual(run.returncode, 0, run.stderr)
                argv = (Path(directory) / 'argv').read_bytes().decode().split('\0')[:-1]
                values = lambda flag: [argv[i+1] for i, word in enumerate(argv) if word == flag]
                self.assertEqual(values('--thread-mode')[-1], mode)
                self.assertEqual(values('--net-io')[-1], engine)
                self.assertEqual(values('--ratio'), ['6:2'] if mode == '2s' else [])

    def test_ratio_follows_thread_mode_value_and_preserves_other_arguments(self):
        root = Path(__file__).resolve().parents[1]
        gate = (root / 'tests/gate.sh').read_text()
        helper = gate[gate.index('boot_selects_split(){'):gate.index('launch(){')] + \
                 gate[gate.index('tlsboot(){'):].split('\n}', 1)[0] + '\n}\n'
        cases = [
            (['yes'], True),
            (['optional'], True),
            (['no', '--tls-protocols', 'TLSv1.2 TLSv1.3', '--tls-ciphers',
              'ECDHE-RSA-AES256-SHA384', '--tls-ciphersuites', 'TLS_AES_256_GCM_SHA384',
              '--tls-prefer-server-ciphers', 'yes'], True),
            (['no', '--requirepass', 'fused'], True),
            (['no', '--requirepass', '1s'], True),
            (['no', '--thread-mode', 'fused', '--thread-mode', '2s'], True),
        ]
        for mode in ('fused', '1s', '2s', 'split'):
            for engine in ('uring', 'epoll'):
                cases.append((['no', '--net-io', engine, '--thread-mode', mode,
                               '--read-local', '1'], mode in ('2s', 'split')))
        # Capture the real helper's argv without starting a server or opening sockets.
        with tempfile.TemporaryDirectory(dir=root / 'build') as directory:
            for args, split in cases:
                with self.subTest(args=args):
                    script = '''
quiet_wait(){ :; }
guard_port(){ :; }
seq(){ :; }
taskset(){ printf '%s\\0' "$@" > "$TMPDIR/argv"; }
CORES=80-87; PORT=22800; TLS_PORT=22801; GATE_RATIO=6:2
CANDIDATE_BINARY=/unused/tomokv; SPLIT_BINARY=/unused/tomokv-split; ASAN=/unused/asan; SPLIT_ASAN=/unused/split-asan; TLS_DIR=/unused/tls
''' + helper + '\ntlsboot "$@"\nwait "$SRV"\n'
                    result = subprocess.run(['bash', '-c', script, 'tlsboot', *args],
                                            capture_output=True, text=True, timeout=5,
                                            env=dict(os.environ, TMPDIR=directory))
                    self.assertEqual(result.returncode, 0, result.stderr)
                    argv = (Path(directory) / 'argv').read_bytes().split(b'\0')[:-1]
                    expected = ['-c', '80-87', '/unused/tomokv-split' if split else '/unused/tomokv', '--databases', '1',
                                '--port', '22800', '--tls-port', '22801', '--bind',
                                '127.0.0.1', '--shards', '16']
                    if split:
                        expected += ['--ratio', '6:2']
                    expected += ['--protected-mode', 'no', '--dir', '/unused/tls',
                                 '--save', '', '--tls-cert-file', '/unused/tls/server.crt',
                                 '--tls-key-file', '/unused/tls/server.key',
                                 '--tls-ca-cert-file', '/unused/tls/ca.crt',
                                 '--tls-auth-clients', args[0], *args[1:]]
                    self.assertEqual(argv, [word.encode() for word in expected])


class GateLocaleInheritance(unittest.TestCase):
    def test_gate_and_standalone_differ_pin_child_collation(self):
        root = Path(__file__).resolve().parents[1]
        # Run each real startup prefix and let a child initialize collation from
        # its environment. No server or gate job is started by this check.
        child = """import json, locale, os
locale.setlocale(locale.LC_COLLATE, '')
print(json.dumps([os.environ.get('LC_ALL'),
                  sorted(['char-lie050', 'Echo!068'], key=locale.strxfrm)]))
"""
        for filename, boundary in (('gate.sh', 'GATE_SELF_TEST=0'),
                                   ('differ_gate.sh', 'TARGET_BIN=')):
            script = root / 'tests' / filename
            prefix = script.read_text().split(boundary, 1)[0]
            for inherited in (None, 'en_US.UTF-8'):
                with self.subTest(script=filename, LC_ALL=inherited):
                    env = dict(os.environ, LANG='en_US.UTF-8', LC_COLLATE='en_US.UTF-8')
                    if inherited is None:
                        env.pop('LC_ALL', None)
                    else:
                        env['LC_ALL'] = inherited
                    result = subprocess.run(
                        ['bash', '-uc', prefix + '\nexec python3 -c ' + shlex.quote(child), str(script)],
                        env=env, capture_output=True, text=True, timeout=5)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(json.loads(result.stdout), ['C', ['Echo!068', 'char-lie050']])


class EarlyGateDispatch(unittest.TestCase):
    def test_perf_self_test_reaches_abba_and_common_options_reach_planner(self):
        root = Path(__file__).resolve().parent.parent
        gate = (root / 'tests/gate.sh').read_text()
        branch = gate[gate.index('GATE_SELF_TEST=0'):gate.index('GATE_STARTED=$SECONDS')]
        stub = 'exec(){ printf "%s\\n" "$*"; exit 0; }\n'
        cases = [(['perf', '--self-test'], 'python3 tests/abbagate.py --self-test'),
                 (['perf', '--dry-run'], 'python3 tests/gateprod.py perf --dry-run'),
                 (['quick', '--self-test'], 'python3 tests/gateplan.py quick --self-test'),
                 (['perf', '--help'], 'python3 tests/gateplan.py perf --help'),
                 (['perf', '--json'], 'python3 tests/gateplan.py perf --json')]
        for argv, expected in cases:
            with self.subTest(argv=argv):
                result = subprocess.run(['bash', '-c', stub + branch, 'gate.sh', *argv],
                                        cwd=root, text=True, capture_output=True, timeout=5)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.strip(), expected)


class NetfixOracleWiringTests(unittest.TestCase):
    def test_every_netfix_job_passes_explicit_tls_oracle(self):
        gate = Path('tests/gate.sh').read_text()
        for name in ('query_stats', 'unix', 'config', 'tls', 'idle_buffers'):
            body = gate.split('job_netfix_' + name + '(){', 1)[1].split('\n}', 1)[0]
            self.assertIn('--tls-oracle "${GATE_TLS_ORACLE_BIN:-$REDIS74_TLS_ROOT/src/redis-server}"', body)
        self.assertIn('REDIS74_TLS_ROOT:-/home/user/Projects/redis74-tls', gate)

    def test_missing_tls_oracle_names_path_without_tcp_fallback(self):
        import _netfix
        with tempfile.TemporaryDirectory() as directory:
            path = str(Path(directory) / 'missing-redis-server')
            args = SimpleNamespace(tls_oracle=path, oracle=sys.executable, output=Path(directory))
            with self.assertRaisesRegex(AssertionError, path):
                _netfix.certificates(args)
            args.tls_oracle = ''
            with self.assertRaisesRegex(AssertionError, '--tls-oracle'):
                _netfix.certificates(args)


class FlushMeritSelfTests(unittest.TestCase):
    """Maintainer-only instruments share the existing serverless harness row."""
    def run_instrument(self, name):
        root = Path(__file__).resolve().parents[1]
        result = subprocess.run([sys.executable, str(root / 'tests' / 'survey' / name), '--selftest'],
                                cwd=root, text=True, capture_output=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('selftest: PASS', result.stdout)

    def test_flush_latency(self):
        self.run_instrument('flush-latency-merit.py')

    def test_flush_writer_wait(self):
        self.run_instrument('flush-writer-wait.py')

    def test_mget_under_exec(self):
        self.run_instrument('mget-under-exec-merit.py')


class TclOrderFailurePreservation(unittest.TestCase):
    """A known setup failure cannot excuse or replace a real assertion failure."""
    def test_named_order_failures_are_never_retried(self):
        import redis_tcl
        known = [dict(command='r config set list-compress-depth 2',
                      reply='ERR unsupported fixture setting', count=1)]
        setup = dict(status='err', test='', data=(
            'ERR unsupported fixture setting\nwhile executing\n'
            '"r config set list-compress-depth 2"'))
        for name in ('MONITOR log blocked command only once',
                     'BRPOPLPUSH does not affect WATCH while still blocked',
                     'PUSH resulting from BRPOPLPUSH affect WATCH', 'unrelated assertion'):
            row = dict(events=[setup, dict(status='err', test=name, data='failure')],
                       error=None, complete=True, exit_code=1, failed=2, passed=0, seconds=0.1)
            with patch.object(redis_tcl, 'run_file', return_value=row) as run:
                result = redis_tcl.run_manifest_file(SimpleNamespace(), Path('/unused'),
                    'unit/type/list', dict(known_setup_errors=known), [], [])
            self.assertEqual(run.call_count, 1)
            self.assertIs(result, row)
            with self.assertRaises(ValueError):
                redis_tcl.validate_passing(result, [name], known)


class CandidateIdentityGuard(unittest.TestCase):
    names = ('tomokv', 'strict_engine.ld', 'tomokv.default-layout',
             'tomokv.default-got.ld', 'tomokv.layout.json')

    @staticmethod
    def helpers():
        gate = (Path(__file__).resolve().parents[1] / 'tests/gate.sh').read_text()
        return gate[gate.index('candidate_identity_snapshot(){'):gate.index('job_release(){')]

    def fixture(self, directory):
        (directory / 'build').mkdir()
        paths = [directory / 'build' / name for name in self.names]
        for path in paths:
            path.write_bytes(('candidate input: ' + path.name).encode())
        return paths

    def run_guard(self, directory, action):
        stub = 'row_begin(){ :; }; ok(){ echo ok; }; bad(){ echo FAIL; }; '
        return subprocess.run(['bash', '-uc', stub + self.helpers() + action],
            cwd=directory, text=True, capture_output=True,
            env=dict(os.environ, RUN_DIR=str(directory), BUILD_CANDIDATE='1',
                     CANDIDATE_BINARY=str(directory / 'build/tomokv')))

    def test_serverless_partial_captures_before_workers_without_rebinding_release(self):
        root = Path(__file__).resolve().parents[1]
        gate = (root / 'tests/gate.sh').read_text()
        start = gate.index('# ---- 0. preflight:')
        block = gate[gate.index('if [ "${GATE_PARTIAL:-0}" = 1 ]; then', start):gate.index('\nMISSING=', start)]
        for jobs in ('abba_selftest', 'release abba_selftest'):
            with self.subTest(jobs=jobs), tempfile.TemporaryDirectory(dir=root / 'build') as temp:
                directory = Path(temp)
                paths = self.fixture(directory)
                stub = 'plan_jobs(){ read -r -a JOB_NAMES <<< "$TEST_JOBS"; }; select_jobs(){ :; };\n'
                result = subprocess.run(['bash', '-uc', self.helpers() + stub + block],
                    cwd=directory, text=True, capture_output=True,
                    env=dict(os.environ, GATE_PARTIAL='1', TEST_JOBS=jobs, RUN_DIR=temp,
                             BUILD_CANDIDATE='1', CANDIDATE_BINARY=str(paths[0])))
                self.assertEqual(result.returncode, 0, result.stderr)
                receipt = directory / 'candidate-start.json'
                if jobs.startswith('release '):
                    self.assertFalse(receipt.exists(), 'release must capture only after its build')
                else:
                    self.assertEqual(set(json.loads(receipt.read_text())), {str(p) for p in paths})
                    self.assertEqual(self.run_guard(directory, 'candidate_identity').stdout.strip(), 'ok')

    def test_changed_or_missing_candidate_input_is_a_dedicated_failure(self):
        root = Path(__file__).resolve().parents[1]
        for name in self.names:
            for mutation in ('none', 'bytes', 'inode', 'mtime_ns', 'ctime_ns', 'missing'):
                with self.subTest(name=name, mutation=mutation), tempfile.TemporaryDirectory(dir=root / 'build') as temp:
                    directory = Path(temp)
                    self.fixture(directory)
                    result = self.run_guard(directory, 'candidate_identity_capture')
                    self.assertEqual(result.returncode, 0, result.stderr)
                    path = directory / 'build' / name
                    before = path.stat(); payload = path.read_bytes()
                    if mutation == 'bytes': path.write_bytes(b'changed')
                    if mutation == 'inode':
                        replacement = path.with_name(path.name + '.replacement')
                        replacement.write_bytes(payload)
                        os.utime(replacement, ns=(before.st_atime_ns, before.st_mtime_ns))
                        replacement.replace(path)
                        self.assertNotEqual(path.stat().st_ino, before.st_ino)
                    if mutation == 'mtime_ns':
                        os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns + 1))
                    if mutation == 'ctime_ns':
                        mode = stat.S_IMODE(before.st_mode)
                        path.chmod(mode ^ stat.S_IXUSR)
                        path.chmod(mode)
                        self.assertEqual(path.stat().st_mtime_ns, before.st_mtime_ns)
                        self.assertNotEqual(path.stat().st_ctime_ns, before.st_ctime_ns)
                    if mutation == 'missing': path.unlink()
                    if mutation in ('inode', 'mtime_ns', 'ctime_ns'):
                        self.assertEqual(path.read_bytes(), payload, 'metadata-only control must preserve bytes')
                    result = self.run_guard(directory, 'candidate_identity')
                    self.assertEqual(result.stdout.strip(), 'ok' if mutation == 'none' else 'FAIL', result.stderr)

    def test_each_metadata_field_is_compared_independently(self):
        root = Path(__file__).resolve().parents[1]
        for name in self.names:
            for field in ('inode', 'mtime_ns', 'ctime_ns'):
                with self.subTest(name=name, field=field), tempfile.TemporaryDirectory(dir=root / 'build') as temp:
                    directory = Path(temp)
                    self.fixture(directory)
                    result = self.run_guard(directory, 'candidate_identity_capture')
                    self.assertEqual(result.returncode, 0, result.stderr)
                    receipt = directory / 'candidate-start.json'
                    snapshot = json.loads(receipt.read_text())
                    # Real metadata changes often alter ctime too. Poison only one
                    # field here so omitting any of the three comparisons is caught.
                    snapshot[str(directory / 'build' / name)][field] += 1
                    receipt.write_text(json.dumps(snapshot, indent=2, sort_keys=True) + '\n')
                    self.assertEqual(self.run_guard(directory, 'candidate_identity').stdout.strip(), 'FAIL')

    def test_missing_candidate_input_cannot_be_captured(self):
        root = Path(__file__).resolve().parents[1]
        for name in self.names:
            with self.subTest(name=name), tempfile.TemporaryDirectory(dir=root / 'build') as temp:
                directory = Path(temp)
                self.fixture(directory)
                (directory / 'build' / name).unlink()
                result = self.run_guard(directory, 'candidate_identity_capture')
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(name, result.stderr)
                self.assertEqual(self.run_guard(directory, 'candidate_identity').stdout.strip(), 'FAIL')


class SplitUnitCopyback(unittest.TestCase):
    def test_only_requested_programs_leave_the_split_copy(self):
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory(dir=root / 'build') as temp:
            directory = Path(temp); (directory / 'tools').mkdir(); (directory / 'build').mkdir()
            for name in ('split_units.sh', 'split_unit_outputs.py'):
                shutil.copy2(root / 'tools' / name, directory / 'tools' / name)
            (directory / 'Makefile').write_text(
                'build/set: build/wanted build/control/unit build/unwanted\n\ttouch $@\n'
                'build/wanted build/control/unit build/unwanted: build/strict_engine.ld\n'
                '\tmkdir -p $(dir $@)\n\tcp /bin/true $@\n'
                'build/strict_engine.ld:\n\tmkdir -p build\n\techo changed > $@\n')
            sentinels = [directory / 'build' / name for name in ('tomokv', 'strict_engine.ld')]
            for path in sentinels: path.write_bytes(b'original')
            before = [(p.read_bytes(), p.stat().st_ino, p.stat().st_mtime_ns) for p in sentinels]
            subprocess.run(['bash', str(directory / 'tools/split_units.sh'), 'build', 'build/wanted'],
                           cwd=directory, check=True, capture_output=True)
            self.assertTrue((directory / 'build/wanted').is_file())
            self.assertFalse((directory / 'build/unwanted').exists())
            self.assertEqual(before, [(p.read_bytes(), p.stat().st_ino, p.stat().st_mtime_ns) for p in sentinels])
            wanted = directory / 'build/wanted'
            wanted.write_bytes(b'default fixture must survive a split-local build')
            subprocess.run(['bash', str(directory / 'tools/split_units.sh'), 'build-local', 'build/wanted'],
                           cwd=directory, check=True, capture_output=True)
            self.assertEqual(wanted.read_bytes(), b'default fixture must survive a split-local build')
            self.assertNotEqual((directory / 'build/split-units/build/wanted').read_bytes(), wanted.read_bytes())
            subprocess.run(['bash', str(directory / 'tools/split_units.sh'), 'build', 'build/set'],
                           cwd=directory, check=True, capture_output=True)
            self.assertTrue((directory / 'build/control/unit').is_file())
            self.assertEqual(before, [(p.read_bytes(), p.stat().st_ino, p.stat().st_mtime_ns) for p in sentinels])


if __name__ == '__main__':
    (Path(__file__).resolve().parents[1] / 'build').mkdir(exist_ok=True)
    unittest.main()
