"""O.M04. Model an open and the snapshot scan in the presence of a stale count.

An opener counts itself, then reads the barrier. The freezer raises the barrier, then
reads the counts. All four are sequentially consistent, so there is one order of them in
which a load returns what precedes it: whichever store comes second, its thread's load
sees the first. Without that order both loads can be stale.
"""
from itertools import permutations
from pathlib import Path
import sys


def missed(sequential, withdraw):
    lost = []
    for order in permutations(('count', 'check', 'freeze', 'scan')):
        pos = order.index
        if pos('count') > pos('check') or pos('freeze') > pos('scan'):
            continue
        # Without a common order both loads may miss a concurrent store.
        counted = sequential and pos('count') < pos('scan')
        refused = withdraw and sequential and pos('freeze') < pos('check')
        if not counted and not refused:
            lost.append(order)
    return lost


def verify(root):
    core = root / 'src/core'
    cmd = root / 'src/cmd'
    server = (core / 'server.h').read_text()
    scatter = (cmd / 'scatter_engine.inc').read_text()
    assert 'snapshot_atomic_barrier_.fetch_or(1, std::memory_order_seq_cst)' in server
    assert 'snapshot_atomic_barrier_.load(std::memory_order_seq_cst) & 1' in server
    assert 'opened.fetch_add(1, std::memory_order_seq_cst)' in server
    assert 'opened.load(std::memory_order_seq_cst)' in server
    assert scatter.index('server.atomic_apply_open(') < scatter.index('server.apply_open_allowed()') \
        < scatter.index('server.atomic_apply_close(')
    for name, publication in (('txn_group', 'next->group_attempt()->attempt ='),
                              ('script_escalation', 'next->admitted ='),
                              ('multi', 'op.attach_multi_state(dispatch)')):
        text = (cmd / f'{name}.inc').read_text()
        call = 'multi_open_for_post(' if name == 'multi' else 'try_apply_open('
        assert text.count(publication) == 1
        before = text[:text.index(publication)]
        assert '\n}\n' not in before[before.rindex(call):], 'opened in the same function'
    assert not missed(True, True)
    assert missed(False, True) and missed(True, False)
    print('PASS O.M04 both misses excluded, without the common order and without withdrawal')


if __name__ == '__main__':
    verify(Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1])
