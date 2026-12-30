"""Reconcile INFO with one live hash and its physical array through idle shed."""
import argparse
from contextlib import closing
from pathlib import Path
import time

from _lib import Conn, info
from rlhash_lane import boot


def trial(args, engine):
    # Same startup budget as the fixed admission scenarios in evict_battery.
    limit = 1 << 20
    kernel = int(Path('/proc/sys/net/core/somaxconn').read_text())
    extra = ('--maxmemory', str(limit), '--tcp-backlog', str(kernel + 1))
    with boot(args.binary, args.port, args.cores, args.output / engine,
              engine=engine, extra=extra), closing(Conn('127.0.0.1', args.port)) as c:
        slot = None

        def row(stage):
            nonlocal slot
            fields = info(c, 'server', 'memory', 'stats')

            def n(name):
                return int(fields[name])

            assert n('hash_view_boot_ceiling') == limit
            assert n('tcp_backlog_requested') == kernel + 1
            assert n('tcp_backlog_effective') == kernel
            directory, live, physical, reserved, retired, headroom, debt, cap, shed = (
                n('hash_view_' + key) for key in (
                    'directory_bytes', 'live_bytes', 'physical_bytes', 'reserved_bytes',
                    'retired_bytes', 'headroom', 'debt', 'ceiling', 'shed_bytes'))
            used = n('used_memory')
            dataset = n('used_memory_dataset')
            print(engine, stage, used, dataset, directory, live, physical, reserved, retired,
                  headroom, debt, cap, shed, flush=True)
            assert directory > 0 and physical == directory + live + retired
            assert reserved == retired == n('evicted_keys') == 0
            assert used + headroom == cap + debt
            # CONFIG changes idle-clock and key storage in the dataset. With
            # one live key, only its original slot cost should remain outside
            # the dataset and physical charges.
            assert n('atomic_cached_bytes') == n('atomic_metadata_and_loan_bytes') == 0
            if stage == 'seed':
                slot = used - dataset - physical
                assert slot > 0
            assert used == dataset + physical + (slot or 0)
            return used, directory, live, cap, shed, n('shards'), n('hz')

        empty, directory, live, cap, _, shards, hz = row('empty')
        assert not live and cap == limit and empty == directory
        assert c.must('HSET', 'cache', 'f', 'value') == 1
        time.sleep(1 / hz)
        base, _, live, *_ = row('seed')
        assert base > empty and not live

        def warm():
            for _ in range(2):  # owner doorkeeper then allocation
                assert c.must('HGET', 'cache', 'f') == b'value'
        warm()
        full, _, live, *_ = row('published')
        assert live > 0 and full == base + live
        # Each shard pays for its directory. All other bytes belong to one key.
        reduced = directory + shards * (base - empty)
        assert 0 < reduced < limit
        c.must('CONFIG', 'SET', 'maxmemory', reduced)
        time.sleep(1)  # no client activity between CONFIG and the observation
        used, _, resident, cap, shed, *_ = row('idle')
        assert not resident and cap == reduced and shed == live
        c.must('CONFIG', 'SET', 'maxmemory', 0)
        warm()
        used, _, resident, cap, shed, *_ = row('reopened')
        assert resident == shed == live and cap == limit
        print('PASS', engine)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('binary', type=Path)
    parser.add_argument('port', type=int)
    parser.add_argument('cores')
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    for engine in ('epoll', 'uring'):
        trial(args, engine)
