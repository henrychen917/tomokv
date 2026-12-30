"""Reconcile every wrapped M0 worker, including zero match rows.

Use a lossless projection of the supplied worker fields. The measured
file contains per-worker ranks, not a chronological list of wake events.
The ordered schedules are tested separately in v13_s4_sample.cc.
"""
import csv
import gzip
import hashlib
from pathlib import Path
from statistics import median
import sys

SOURCE = 'ad253156db4a35528b93c364c4daafec0c71e69d6fac013929b91386c4511230'
COLUMNS = ('cell pair worker parks unmatched wake.samples wake.ns '
           'wake.min_ns wake.median_ns wake.max_ns').split()
FIXTURE = Path(__file__).with_name('v13_s4_wrapped.tsv.gz')
CELLS = {'ds44': (96, 12, 6), 'yc44': (384, 4, 4), 'g12': (384, 0, 0)}


def extract(path):
    assert hashlib.sha256(path.read_bytes()).hexdigest() == SOURCE
    lines = ['\t'.join(COLUMNS)]
    with gzip.open(path, 'rt') as f:
        for row in csv.DictReader(f, delimiter='\t'):
            if row['cell'] not in CELLS:
                continue
            assert row['run'] == 'm013b' and row['arm'] == 'on'
            lines.append('\t'.join(row[k] for k in COLUMNS))
    FIXTURE.write_bytes(gzip.compress(('\n'.join(lines) + '\n').encode(), mtime=0))


def replay():
    with gzip.open(FIXTURE, 'rt') as f:
        rows = list(csv.DictReader(f, delimiter='\t'))
    assert len(rows) == sum(c[0] for c in CELLS.values())
    for cell, expected in CELLS.items():
        workers = {}
        maxima = []
        for row in rows:
            if row['cell'] != cell:
                continue
            key = (int(row['pair']), int(row['worker']))
            assert key not in workers
            parks, unmatched, matches, ns, low, rank, high = (float(row[k]) if k == 'wake.median_ns' else int(row[k]) for k in COLUMNS[3:])
            assert parks == unmatched + matches and 0 <= low <= rank <= high
            if matches:
                assert low * matches <= ns <= high * matches
                maxima.append(high)
            else:
                assert low == rank == high == ns == 0
            workers[key] = matches
        counts = len(workers), sum(n < 2 for n in workers.values()), sum(n == 0 for n in workers.values())
        assert counts == expected
        assert len({pair for pair, worker in workers}) == 6
        if cell == 'g12':
            assert median(maxima) == 487015 and max(maxima) == 4087963
        print(f'PASS {cell} worker records={counts[0]} no pair={counts[1]} zero={counts[2]} '
              f'median maximum={median(maxima):g}ns max={max(maxima)}ns')


if __name__ == '__main__':
    if len(sys.argv) == 2:
        extract(Path(sys.argv[1]))
    replay()
