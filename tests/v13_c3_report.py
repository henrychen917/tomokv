"""Validate every disposition, keep full qualifications, and summarize by load."""
from collections import Counter, defaultdict
import gzip
from pathlib import Path
import sys

root = Path(sys.argv[1])
workers = 8,16,32,48,64
key = 'shape n clients seed load arm'
fields = ('qual lift move relief renewal lo hi first_qual first_relief last_move idle_first '
          'idle_last idle probes notices visits timers empty writes ctrl_ns k_matches backlog')
events = 'stamp giver taker shard gain price multiplier k_error idle outcome cost'
rows = {}
with gzip.GzipFile(str(root/'c3-rows.gz'), 'wb', mtime=0) as dst:
    dst.write(f'{key} {fields}\n'.encode())
    for n in workers:
        for line in (root/f'c3.rows.{n}').read_text().splitlines():
            parts = line.split()
            k = tuple(parts[:6])
            assert k not in rows and int(k[1]) == n
            row = dict(zip(fields.split(),map(int,parts[6:]),strict=True))
            assert row['visits'] == row['timers'] <= row['notices']
            assert row['lo'] <= row['hi'] and row['relief'] <= row['move'] == row['renewal']
            if k[-1] == 'off' or k[-1] == 'accounts':
                assert not (row['qual'] or row['probes'])
            if k[-1] != 'live':
                assert row['lo'] == row['hi'] and not row['move']
            if k[0] == 'spare' and k[-1]=='live':
                assert row['relief'] and row['lift']
            rows[k] = row
            dst.write((line+'\n').encode())
assert len(rows)==len(workers)*3*4*(4*10+3)
seen = defaultdict(Counter)
errors = defaultdict(list)
with gzip.GzipFile(str(root/'c3-events.gz'),'wb',mtime=0,compresslevel=6) as dst:
    dst.write(f'{key} {events}\n'.encode())
    for n in workers:
        with (root/f'c3.events.{n}').open() as src:
            for line in src:
                parts = line.split()
                k = tuple(parts[:6])
                assert k in rows
                at,a,b,sid,gain,price,factor = map(int,parts[6:13])
                err, idle, outcome, cost = parts[13:]
                assert a!=b and max(a,b)<n and gain>price>0 and factor>=1
                assert (k[-1]=='watches') == (outcome=='observe') == (int(cost)==0)
                if not seen[k]: assert rows[k]['first_qual']==at
                seen[k][outcome]+=1
                errors[k[-1]].append(abs(float(err)))
                dst.write(line.encode())
for k,r in rows.items():
    assert sum(seen[k].values())==r['qual'] and seen[k]['lift']==r['lift'] and seen[k]['move']==r['move']
print('trials',len(rows),'events',sum(r['qual'] for r in rows.values()))
for arm,e in errors.items():
    print(arm, 'mean and peak absolute k error',sum(e)/len(e),max(e))
print('shape runs positive moves relief lifted min_shards max_shards earliest_relief_ns last_move_ns')
for shape in sorted({k[0] for k in rows}):
    a = [v for k,v in rows.items() if k[0]==shape and k[-1]=='live']
    print(shape,len(a),sum(bool(r['move']) for r in a),sum(r['move'] for r in a),
          sum(r['relief'] for r in a),sum(r['lift'] for r in a),
          min(r['lo'] for r in a),max(r['hi'] for r in a),
          min((r['first_relief'] for r in a if r['first_relief']),default=0),
          max(r['last_move'] for r in a))
for arm in ('off','accounts','watches','live'):
    a = [v for k,v in rows.items() if k[-1]==arm]
    print(arm,*(f'{field}={sum(r[field] for r in a)}'
                for field in ('qual','probes','notices','timers','empty','writes','ctrl_ns','k_matches')))
