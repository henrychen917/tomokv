"""Cold placement receipts on either side of a client and shard move."""
import copy
import unittest
from v13_b4_census import census


def capture(after):
    napi = ''
    lb = 'lbver 1 stamp_ns 10\n'
    for i in range(2):
        napi += (f'net_napi_thread_{i}:cpu={i},placed_same_cpu={after},placed_same_l3=0,'
                 'placed_other=0,with_napi=1,last_incoming_cpu=0,last_napi_id=3,'
                 'registered=0,busy_poll_us=0,prefer_busy_poll=0,errno=0\n')
        lb += f'thread {i} fused 0 {1+i-after*i} 10 2 3 4 {10+i*after} accept_inflight=0\n'
    return dict(napi=napi, lb=lb+f'shard 0 {after} 0 {10+after} 0 {after} 1 8\n'
                  f'shard 1 0 0 {9+after*3} 0 0 3 24\n',
                server='placement_seed_id:mix64-demo\nprocess_id:9\nplacement_shards:2\n',
                rx={'eth0-1': 4 + after})


class Census(unittest.TestCase):
    def setUp(self):
        self.boot = dict(boot='first', before=capture(0), after=capture(1), topology_k=None,
                         hot=[['a', 0, 'list', 7], ['b', 1, 'list', 1], ['c', 1, 'list', 2]])

    def test_counters(self):
        x = census(self.boot)
        self.assertEqual(x['busiest_worker'], 1)
        self.assertEqual(x['busiest']['ops']['share'], 3/4)
        self.assertEqual(x['busiest']['ops']['lists'], 2)
        self.assertEqual(x['busiest']['offered']['id'], 0)
        self.assertEqual(x['threads'][1]['initial']['hot'], 0)
        self.assertEqual(x['threads'][1]['final']['hot'], 1)
        self.assertIsNone(x['busiest']['service_ns'])
        self.assertEqual(x['packets'], {'eth0-1': 1})
        self.boot['service_ns'] = {'0': 6, '1': 2}
        self.assertEqual(census(self.boot)['busiest']['service_ns']['id'], 0)

    def test_incomplete(self):
        for field, value in [('server', 'placement_seed_id:other\nprocess_id:9\nplacement_shards:2'),
                             ('napi', ''), ('rx', {}), ('rx', {'eth0-1': 2}), ('lb', '')]:
            bad = copy.deepcopy(self.boot)
            bad['after'][field] = value
            with self.assertRaises(ValueError):
                census(bad)
        self.boot['after'] = self.boot['before']
        with self.assertRaises(ValueError):
            census(self.boot)


if __name__ == '__main__':
    unittest.main()
