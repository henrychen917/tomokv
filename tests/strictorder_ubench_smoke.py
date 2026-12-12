#!/usr/bin/env python3
"""Assertion smoke only. This never runs the full decision grid."""
import argparse
import hashlib
import json
import os
import pathlib
import resource
import subprocess

ROOT=pathlib.Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--seconds',type=float,default=2)
p.add_argument('--output',type=pathlib.Path,default=ROOT/'build/strictub/ubench-smoke.jsonl')
a=p.parse_args()
if not 0<a.seconds<=2: p.error('smoke seconds must be in (0,2]')
cpus=[0,8,96,104,32,40,64,72,16,24,48,56,80,88,1,9,97,105,33,41,65,73,17,25,49,57,81,89,2,10,98,106]
if not set(cpus)<=set(os.sched_getaffinity(0)): p.error('smoke requires taskset -c 0-111 on the research box')
resource.setrlimit(resource.RLIMIT_CORE,(0,0))
binary=ROOT/'build/strictorder-ubench'; negative=ROOT/'build/strictorder-ubench-negative-control'
digest=hashlib.sha256(binary.read_bytes()).hexdigest()
rows=[]
def run(scheme,delta,depth,w,distribution,execution,groups,seconds):
    cmd=['taskset','-c','0-111',str(binary),'--cpus',','.join(map(str,cpus)),'--scheme',scheme,'--depth',str(depth),
         '--writes',str(w),'--keys',distribution,'--exec-ns',str(execution),'--group-every',str(groups),
         '--delta-us',str(delta or 5),'--seconds',str(seconds)]
    result=subprocess.run(cmd,text=True,capture_output=True,timeout=seconds+35)
    assert result.returncode==0,(cmd,result.returncode,result.stderr)
    row=json.loads(result.stdout)
    assert row['correctness']=='PASS' and row['operations']>0
    assert len(row['per_thread_ops_s'])==32 and min(row['per_thread_ops_s'])>0
    assert abs(sum(row['per_thread_ops_s'])-row['throughput_ops_s'])<0.1
    assert 0<=row['hold_rate']<=1 and row['hold_p50_ns']<=row['hold_p99_ns']<=row['hold_p999_ns']
    assert row['box_physical_cores']==128
    if scheme=='EPOCH':
        assert row['E_advances_s']>0 and row['steward_passes']>0 and 1<=row['max_combined_passes']<=2
        assert row['steward_cpu_pct_box']>0
        if distribution=='zipf': assert row['hold_samples']>0 and row['waiter_rings']>0
    if not groups: assert row['M_groups']==0 and row['prefix_cycles_per_op']==0 and row['deferred_completions']==0
    row.update(smoke=True,binary_sha256=digest)
    rows.append(row)
    print(f'PASS {scheme}/{delta} D={depth} w={w} {distribution} exec={execution} groups={groups}',flush=True)

arms=[('NONE',0),('EXACT-1',0),('EXACT-16',0),('EPOCH',2),('EPOCH',5),('EPOCH',10)]
for depth in [1,16]:
    for scheme,delta in arms:
        run(scheme,delta,depth,1.0 if depth==1 else 0.5,'uniform' if depth==1 else 'zipf',300,16,a.seconds)
# Force overlapping M brackets and ensure the deferred path actually opens.
# Fresh-state rerolls are bounded; an unarmed window FAILS, it never skips.
for scheme,delta in [('NONE',0),('EXACT-1',0),('EXACT-16',0),('EPOCH',5)]:
    armed=False
    for attempt in range(3):
        run(scheme,delta,16,1.0,'zipf',3000,1,min(a.seconds,0.25))
        if rows[-1]['M_groups'] and (scheme=='NONE' or rows[-1]['deferred_completions']):
            armed=True; break
    assert armed,f'{scheme}: M deferral window never opened'
run('EPOCH',5,16,1.0,'uniform',1000,0,min(a.seconds,0.25))
for scheme,delta in [('NONE',0),('EXACT-1',0),('EXACT-16',0),('EPOCH',5)]:
    result=subprocess.run(['taskset','-c','0-111',str(negative),'--cpus','0,8,16,24','--scheme',scheme,
                           '--seconds','0.1','--writes','1','--group-every','1'],text=True,capture_output=True,timeout=10)
    assert result.returncode!=0 and 'invariant failed:' in result.stderr,(scheme,result.returncode,result.stderr)
    assert any(s in result.stderr for s in ['I1:','I2:','M watermark covers incomplete group']),result.stderr
    print(f'PASS negative-control {scheme}: {result.stderr.strip()}',flush=True)
a.output.parent.mkdir(parents=True,exist_ok=True)
a.output.write_text(''.join(json.dumps(row,sort_keys=True)+'\n' for row in rows))
print(f'PASS {len(rows)} positive cells and 4 negative-controls; full decision grid NOT RUN',flush=True)
