#!/usr/bin/env python3
"""Controls for fresh-state re-arming: empty windows and real defects never pass."""
import unittest

from blockfix4 import natural_vacuous, rearm_natural


class NaturalArming(unittest.TestCase):
    def test_exhausted_window_is_failure(self):
        visits = []
        def missed(attempt):
            visits.append(attempt)
            return dict(passed=False, vacuous=True)
        row = rearm_natural(missed)
        self.assertFalse(row['passed'])
        self.assertEqual(visits, list(range(8)))
        with self.assertRaisesRegex(AssertionError, 'cannot pass'):
            rearm_natural(lambda _: dict(passed=True, vacuous=True))

    def test_only_clean_misses_are_retried(self):
        summary = dict(attempts=128, parked=128, hits=0, served=128,
                       hit_defects=0, nonhit_defects=0, served_after_long=0)
        records = [dict(i=i, eval='1', mset='+OK', served_within_grace=True) for i in range(128)]
        self.assertTrue(natural_vacuous(summary, records))
        for key, value in (('parked', 127), ('hits', 1), ('served', 127),
                           ('hit_defects', 1), ('nonhit_defects', 1), ('served_after_long', 1)):
            with self.subTest(key=key):
                self.assertFalse(natural_vacuous(dict(summary, **{key: value}), records))
        for key, value in (('eval', '0'), ('mset', 'ERROR'), ('served_within_grace', False)):
            with self.subTest(key=key):
                self.assertFalse(natural_vacuous(summary, [dict(records[0], **{key: value}), *records[1:]]))
        self.assertFalse(natural_vacuous(summary, records[:-1]))
        row = rearm_natural(lambda _: dict(passed=False, vacuous=False))
        self.assertFalse(row['passed'])
        self.assertEqual(len(row['attempts']), 1)

    def test_later_fresh_arm_must_be_nonvacuous(self):
        row = rearm_natural(lambda attempt: dict(passed=attempt == 2, vacuous=attempt != 2))
        self.assertTrue(row['passed'])
        self.assertFalse(row['vacuous'])
        self.assertEqual(len(row['attempts']), 3)


if __name__ == '__main__':
    unittest.main()
