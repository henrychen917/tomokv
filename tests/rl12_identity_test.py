#!/usr/bin/env python3
"""The release version exception must not hide other wire/schema changes."""
import copy
import json
import gzip
import unittest

from rl12_identity import FIXTURE, compare
from splitout_wire_identity import INFO_ADDITIONS, REMOVED, require_version


class ReleaseIdentityControls(unittest.TestCase):
    def setUp(self):
        fixture = json.loads(gzip.decompress(FIXTURE.read_bytes()))
        self.before = next(iter(fixture['cells'].values()))
        self.after = copy.deepcopy(self.before)
        self.after['info_values']['tomokv_version'] = '1.2.1-cpp'
        self.after['config'] += ['strict-order', '0']
        keys = self.after['info_keys']
        for anchor, fields in INFO_ADDITIONS.items():
            index = keys.index(anchor) + 1
            keys[index:index] = fields
            self.after['info_values'].update({k: '0' for k in fields})

    def test_exact_version_transition(self):
        delta = compare(self.before, self.after)
        self.assertEqual(delta, {'tomokv_version': ['1.1.7-cpp', '1.2.1-cpp']})

    def test_approved_info_additions_only_exactly_in_place(self):
        keys = self.after['info_keys']
        variants = {'unapproved addition elsewhere': ['unapproved_field'] + keys}
        for anchor, fields in INFO_ADDITIONS.items():
            first = keys.index(anchor) + 1
            last = first + len(fields)
            for field in fields:
                variants['missing ' + field] = [k for k in keys if k != field]
                variants['duplicate ' + field] = keys[:first] + [field] + keys[first:]
            variants['swapped ' + anchor] = keys[:first] + list(reversed(fields)) + keys[last:]
            variants['moved ' + anchor] = keys[:first] + keys[last:] + list(fields)
            variants['extra ' + anchor] = keys[:last] + ['unapproved'] + keys[last:]
        for name, variant in variants.items():
            with self.subTest(variant=name), self.assertRaises(AssertionError):
                after = copy.deepcopy(self.after)
                after['info_keys'] = variant
                compare(self.before, after)

    def test_fused_stats_after_split_fields_removed(self):
        self.after['info_values']['thread_mode'] = '1s'
        self.after['info_keys'] = [key for key in self.after['info_keys'] if key not in REMOVED]
        compare(self.before, self.after)
        self.after['info_keys'].remove('fused_drain_batches')
        with self.assertRaises(AssertionError):
            compare(self.before, self.after)

    def test_pre_split_version_transition(self):
        before = {'tomokv_version': '1.2-cpp'}
        after = self.after['info_values']
        require_version(before, after)
        for pair in ((before, before), (after, after), (after, before)):
            with self.assertRaises(AssertionError):
                require_version(*pair)

    def test_rejects_wrong_versions(self):
        for version in ('1.1.7-cpp', '1.2-cpp', '1.3-cpp', '7.4.10', ''):
            with self.subTest(version=version), self.assertRaises(AssertionError):
                after = copy.deepcopy(self.after)
                after['info_values']['tomokv_version'] = version
                compare(self.before, after)
        before = copy.deepcopy(self.before)
        before['info_values']['tomokv_version'] = '1.2.1-cpp'
        with self.assertRaises(AssertionError):
            compare(before, self.after)

    def test_rejects_wire_schema_and_debug_changes(self):
        for field in ('command', 'info_keys', 'debug'):
            with self.subTest(field=field), self.assertRaises(AssertionError):
                after = copy.deepcopy(self.after)
                after[field] += ['unexpected'] if isinstance(after[field], list) else 'unexpected'
                compare(self.before, after)

    def test_rejects_other_stable_info_changes(self):
        for field in self.before['stable']:
            if field == 'tomokv_version':
                continue
            with self.subTest(field=field), self.assertRaises(AssertionError):
                after = copy.deepcopy(self.after)
                after['info_values'][field] = 'unexpected'
                compare(self.before, after)

    def test_rejects_config_changes(self):
        for tail in ([], ['strict-order', '1'], ['strict-order', '0', 'unexpected', '1'],
                     ['strict-order', '0', 'strict-order', '0']):
            with self.subTest(tail=tail), self.assertRaises(AssertionError):
                after = copy.deepcopy(self.after)
                after['config'] = self.before['config'] + tail
                compare(self.before, after)


if __name__ == '__main__':
    unittest.main()
