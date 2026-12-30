"""Offline U3 decisions. Input is ordered first starts, never aggregate histograms."""
from collections import defaultdict
import json
from math import ceil, log
import random
import sys

B = 32
q = 2/B
a = (1-q)**B + B*q*(1-q)**(B-1)
limit = B * ceil(log(1/(B*B))/log(a))


class History:
    def __init__(self):
        self.bits = self.count = self.run = self.no_pair = 0
        self.last = None
        self.state = 'cold'

    def observe(self, ns, threshold):
        assert ns >= 0 and threshold > 0
        dear = ns >= threshold
        self.bits = ((self.bits << 1) | dear) & ((1 << B)-1)
        self.count = min(B, self.count+1)
        pair = dear and self.bits.bit_count() >= 2
        self.no_pair = 0 if pair else min(limit,self.no_pair+1)
        bucket = B*ns//threshold
        self.run = 0 if dear else min(B,self.run+1 if bucket == self.last else 1)
        self.last = bucket
        if pair:
            self.state = 'protected'
        elif self.state == 'protected':
            if self.run == B or self.no_pair == limit:
                self.state = 'ordinary'
        elif self.count == B or (2*ns < threshold and self.bits == 0):
            self.state = 'ordinary'
        return self.state


def replay(records, seed):
    # Each worker has its own stream. One row per first start in worker order.
    streams, offsets = {}, {}
    position = defaultdict(int)
    selected = []
    for row in records:
        worker = row['worker']
        i = position[worker]
        if worker not in streams:
            streams[worker] = random.Random(f'{seed}/{worker}')
        if not i % B:
            offsets[worker] = streams[worker].randrange(B)
        position[worker] += 1
        if i % B == offsets[worker] and row.get('valid',True):
            selected.append((worker,row['completion'],i,row))
    table = defaultdict(History)
    for worker,_,i,row in sorted(selected):
        state = table[worker,row['shape']].observe(row['ns'],row['threshold'])
        yield worker,i,row['shape'],state


def controls():
    assert limit == 256 and 20000//(B*B) == 19
    assert [19*300+13*seed for seed in (250,400)] == [8950,10900]
    for seed in (250,400):
        assert B*min(400,300) == 9600
        h = History()
        assert h.observe(10000,B*seed) == 'cold'
        assert h.observe(10000,9600) == ('protected' if seed == 250 else 'cold')
        assert h.observe(10000,9600) == 'protected'
        for i in range(B):
            assert h.observe(6000,9600) == ('ordinary' if i+1 == B else 'protected')
        for _ in range(2):
            h.observe(10000,9600)
        for i in range(limit):
            ns = 10000 if i%B == B-1 else (300 if i%2 else 6000)
            assert h.observe(ns,9600) == ('ordinary' if i+1 == limit else 'protected')
    rows = [dict(worker=0,completion=i,shape='point',ns=300,threshold=9600)
            for i in range(B*B)]
    trace = list(replay(rows,1))
    assert [i//B for _,i,_,state in trace if state=='ordinary'] == list(range(B))
    rows[trace[0][1]]['valid'] = False
    assert list(replay(rows,1)) == trace[1:]
    print('ok U3 cold, both exits, former 19/32 bias, one ticket per block and no redraw')


def split_control():
    # The indexed and linear implementations return identical answers. Check
    # dispatch separately from the native sweeps that exercise the split.
    from pathlib import Path
    import re
    root = Path(__file__).resolve().parents[1]
    source = (root / 'src/store/flatstore_atomic.inc').read_text()
    def indexed(text):
        body = text.split('uint32_t selected = 0, split = budget;', 1)[1]
        body = re.sub(r'//[^\n]*|\s+', '', body.split('while (first_unselected)', 1)[0])
        return ('index=atomic_pending_->ranges?nullptr:atomic_index_ready();' in body and
                'if(!index)returnatomic_collapse_preserves_tickets(first_unselected);' in body and
                'mark();returnatomic_collapse_preserves_tickets_indexed(*index,first_unselected);' in body and
                'if (splits_here())' in text)
    assert indexed(source)
    assert not indexed(source.replace('atomic_index_ready()', 'nullptr'))
    assert not indexed(source.replace('atomic_collapse_preserves_tickets_indexed(*index,',
                                      'atomic_collapse_preserves_tickets('))
    print('ok version split uses the marked key index unless ranges require a scan')


if __name__ == '__main__':
    if len(sys.argv) == 1:
        split_control()
        controls()
    else:
        for decision in replay(map(json.loads,sys.stdin),sys.argv[1]):
            print(json.dumps(decision))
