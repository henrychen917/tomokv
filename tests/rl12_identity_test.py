#!/usr/bin/env python3
"""The release version exception must not hide other wire/schema changes."""
import copy
import json
import gzip
import unittest

from rl12_identity import APPROVED_INFO_ADDITIONS, APPROVED_INFO_ANCHOR, FIXTURE, compare


class ReleaseIdentityControls(unittest.TestCase):
    def setUp(self):
        fixture = json.loads(gzip.decompress(FIXTURE.read_bytes()))
        self.before = next(iter(fixture['cells'].values()))
        self.after = copy.deepcopy(self.before)
        self.after['info_values']['tomokv_version'] = '1.2-cpp'
        self.after['config'] += ['strict-order', '0']
        keys = self.after['info_keys']
        anchor = keys.index(APPROVED_INFO_ANCHOR) + 1
        self.after['info_keys'] = keys[:anchor] + APPROVED_INFO_ADDITIONS + keys[anchor:]
        self.after['info_values'].update({k: '0' for k in APPROVED_INFO_ADDITIONS})

    def test_exact_version_transition(self):
        delta = compare(self.before, self.after)
        self.assertEqual(delta, {'tomokv_version': ['1.1.7-cpp', '1.2-cpp']})

    def test_approved_info_additions_only_exactly_in_place(self):
        keys = self.after['info_keys']
        anchor = keys.index(APPROVED_INFO_ANCHOR)
        variants = {
            'missing first': [k for k in keys if k != APPROVED_INFO_ADDITIONS[0]],
            'missing second': [k for k in keys if k != APPROVED_INFO_ADDITIONS[1]],
            'swapped': keys[:anchor + 1] + APPROVED_INFO_ADDITIONS[::-1] + keys[anchor + 3:],
            'moved': [k for k in keys if k not in APPROVED_INFO_ADDITIONS] + APPROVED_INFO_ADDITIONS,
            'unapproved addition beside them': keys[:anchor + 3] + ['atomic_window_unapproved'] + keys[anchor + 3:],
            'unapproved addition elsewhere': ['unapproved_field'] + keys,
        }
        for name, variant in variants.items():
            with self.subTest(variant=name), self.assertRaises(AssertionError):
                after = copy.deepcopy(self.after)
                after['info_keys'] = variant
                compare(self.before, after)

    def test_rejects_wrong_versions(self):
        for version in ('1.1.7-cpp', '1.3-cpp', '7.4.10', ''):
            with self.subTest(version=version), self.assertRaises(AssertionError):
                after = copy.deepcopy(self.after)
                after['info_values']['tomokv_version'] = version
                compare(self.before, after)
        before = copy.deepcopy(self.before)
        before['info_values']['tomokv_version'] = '1.2-cpp'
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
