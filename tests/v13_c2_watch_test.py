"""Recorded-format checks for the B4 and C2 join. No live capture needed."""
import unittest

from v13_b4_census_test import capture
from v13_c2_watch import audit, WIDTH


def fixture(end):
    data = capture(end)
    # The sample names the light shard. The other shard has no mixed hits.
    lines = [data['lb'].split('shard ')[0],
             f'shard 0 0 0 {end} 0 0 1 8', f'shard 1 0 0 {end*WIDTH} 0 0 3 24']
    for tid in range(2):
        n = end if tid == 0 else 0
        lines.extend([
            f'account {tid} stamp_ns={1+end*60} valid=1 generation=0 route=0 '
            f'busy_ns={n*50} idle_ns={end*60-n*50} park_ns={end*50-n*50} '
            f'owner_ns={n*40} io_ns={n*8} control_ns={n*2}',
            f'owner_service {tid} exact_ns={n*5} mixed_ns={n*34} sampled_ns={n} '
            f'unknown_ns={n} starts={n*(WIDTH+1)} tickets={n} censored=0 partial={n} '
            f'clocks={n*2} publications={end+1}',
            f'io_service {tid} sampled_ns={n*2} visits={n*WIDTH} tickets={n} '
            f'censored=0 partial=0 clocks={n*2}',
            f'shard_service {tid} 0 {n*5} 0 0',
            f'shard_service {tid} 1 0 {n} {n}'])
        if n:
            lines.append('client_service 0 17 2 1')
    data['lb'] = '\n'.join(lines) + '\n'
    return data


class Watch(unittest.TestCase):
    def setUp(self):
        self.boot = dict(boot='recording', before=fixture(0), after=fixture(1),
                         cuts_ns={'0': [1, 61], '1': [1, 61]}, topology_k=None,
                         service_ns={'0': 26, '1': 13},
                         client_ns={'0': {'17': 3, '21': 4}, '1': {}},
                         hot=[['big', 0, 'list', 1], ['small', 1, 'list', WIDTH]])

    def test_signed_errors_and_zero_hits(self):
        result = audit(self.boot)
        t = result['threads'][0]['c2']
        self.assertEqual(result['busiest_service_worker'], 0)
        self.assertEqual(result['busiest']['ops']['id'], 1)
        self.assertEqual(result['busiest']['service_ns']['id'], 0)
        self.assertEqual(t['mixed_residual_ns'], 34-WIDTH)
        self.assertEqual(t['unknown_ns'], 1)
        self.assertEqual(t['io_residual_ns'], 8-2*WIDTH)
        self.assertEqual(result['shards'][0]['c2']['error_ns'], -21)
        self.assertEqual(result['shards'][1]['c2']['error_ns'], WIDTH-13)
        self.assertEqual(t['clients']['21']['hits'], 0)
        self.assertEqual(t['clients']['21']['error_ns'], -4)
        self.assertEqual(t['clients']['17']['error_ns'], 2*WIDTH-3)

    def test_reject_incomplete_or_misaligned(self):
        raw = self.boot['after']['lb']
        for old, new in [('route=0', 'route=1'), ('valid=1', 'valid=0'),
                         ('stamp_ns=61', 'stamp_ns=62'), ('park_ns=0', 'park_ns=11'),
                         ('idle_ns=10', 'idle_ns=9'), ('clocks=2', 'clocks=4'),
                         ('partial=1', 'partial=0'), ('publications=2', 'publications=1'),
                         ('shard_service 1 1 0 0 0', ''), ('shard_service 1 0 0', 'shard_service 1 0 1'),
                         ('shard_service 0 0 5', 'shard_service 0 0 4'),
                         ('client_service 0 17 2 1', ''), ('shard 0 0 0 1 0 0', 'shard 0 0 0 1 0 1')]:
            self.assertIn(old, raw)
            self.boot['after']['lb'] = raw.replace(old, new, 1)
            with self.subTest(old=old), self.assertRaises(ValueError):
                audit(self.boot)

    def test_reject_unpriced_or_impossible_truth(self):
        for truth in [None, {'0': 4, '1': 35}, {'0': 26, '1': 16}]:
            self.boot['service_ns'] = truth
            with self.subTest(truth=truth), self.assertRaises(ValueError):
                audit(self.boot)


if __name__ == '__main__':
    unittest.main()
