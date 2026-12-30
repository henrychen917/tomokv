"""Join C2's scripted worker stream to B4's cold per-boot census."""
import sys
from v13_b4_census import census
from v13_b4_census_test import capture

def verify(lines):
    found = set()
    for line in lines:
        if not line.startswith('census '):
            continue
        pattern, seed, x, y, a, b, owner, io = map(int, line.split()[1:])
        assert (pattern, seed) not in found
        found.add((pattern, seed))
        before, after = capture(0), capture(1)
        # Stable owner, exact service and operation counts for this replay.
        for cap, n0, n1 in [(before, 0, 0), (after, x//300, y)]:
            cap['lb'] = cap['lb'].split('shard ')[0] + (
                f'shard 0 0 0 {n0} 0 0 1 8\nshard 1 0 0 {n1} 0 0 3 24\n')
            cap['server'] = cap['server'].replace('demo', str(seed))
        row = census(dict(boot=f'{pattern}-{seed}', before=before, after=after,
                          topology_k=1, hot=[['big', 0, 'list', x//300], ['a', 1, 'list', y]],
                          service_ns={'0': x, '1': y}))
        assert row['busiest']['service_ns']['id'] == 0 and row['threads'][0]['final']['lists'] == 2
        assert x+y == owner == io and row['shards'][0]['ops']*300 == x
        errors = [(v-truth)/truth for v, truth in ((a,x),(b,y))]
        print('B4', pattern, seed, *(f'{err:+.3%}' for err in errors))
        assert a > b > 0  # retain the true service ranking
    assert len(found) == 9

if __name__ == '__main__':
    verify(sys.stdin)
