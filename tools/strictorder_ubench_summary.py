#!/usr/bin/env python3
"""Summarize the exact decision grid and apply the 8 Dec calibrated rule.

Thresholds apply to EACH matched workload cell's two-repeat median, never an
average that can conceal a failing c_exec/workload. Delta throughput uses the
geometric mean over all 24 matched 128-thread shapes. Faster EXACT-16 qualifies
for 'within 3%' (the floor is 0.97, not an upper limit on improvements).
"""
import argparse
import collections
import itertools
import json
import math
import statistics
import sys

ARMS=[('NONE',0),('EXACT-1',0),('EXACT-16',0),('EPOCH',2),('EPOCH',5),('EPOCH',10)]
SHAPES=list(itertools.product([32,64,128],[1,16],[0.5,1.0],['uniform','zipf'],[300,1000,3000]))
METRICS=['throughput_ops_s','plumbing_cycles_per_op','hold_p50_ns','hold_p99_ns','hold_p999_ns',
         'hold_rate','steward_pass_mean_ns','steward_cpu_pct_box','E_advances_s','kicks_s','CAS_failures']
STABILITY=['throughput_ops_s','plumbing_cycles_per_op','hold_p99_ns','steward_cpu_pct_box']

def key(row):
    return (row['threads'],row['D'],row['w'],row['keys'],row['c_exec_ns'],row['scheme'],row['delta_us'])

def medians(rows):
    groups=collections.defaultdict(list)
    for row in rows:
        if row.get('correctness')!='PASS' or row.get('topology')!='fused':
            raise ValueError('only assertion-passing fused cells can be summarized')
        if row.get('group_every')!=16 or row.get('blind_writes') is not False or row.get('key_count')!=1048576:
            raise ValueError('decision matrix requires group-every=16, revealing writes, and 1M keys')
        if row.get('box_physical_cores')!=128 or row.get('cycle_clock')!='invariant_tsc':
            raise ValueError('calibrated rule requires a 128-core box and invariant-TSC cycle units')
        for field in METRICS:
            if not math.isfinite(row[field]) or row[field]<0: raise ValueError(f'invalid {field}')
        groups[key(row)].append(row)
    result={}
    for shape,values in groups.items():
        if len(values)!=2 or {v['repeat'] for v in values}!={0,1}:
            raise ValueError(f'{shape}: need exactly repeats 0 and 1, without duplicates')
        if values[0].get('cpus')!=values[1].get('cpus'): raise ValueError('repeat CPU placement differs')
        if values[0].get('requested_seconds')!=values[1].get('requested_seconds'): raise ValueError('repeat duration differs')
        output={m:statistics.median(v[m] for v in values) for m in METRICS}
        output['dagger']=any(output[m]>0 and abs(values[0][m]-values[1][m])/output[m]>=0.05-1e-12 for m in STABILITY)
        result[shape]=output
    return result

def budget(n,d):
    return (215 if n==32 else 620) if d==16 else (1450 if n==32 else 2600)

def decide(cells):
    expected={shape+arm for shape in SHAPES for arm in ARMS}
    missing=expected-cells.keys(); extra=cells.keys()-expected
    if missing or extra:
        return {'status':'INCOMPLETE','missing_cells':len(missing),'unexpected_cells':len(extra)}
    report={'status':'COMPLETE','deltas':{}}
    throughputs={}
    for delta in [2,5,10]:
        selected=[(shape,cells[shape+('EPOCH',delta)]) for shape in SHAPES]
        a=[(shape,c) for shape,c in selected if shape[2]==1.0 and shape[3]=='uniform']
        b=[c for shape,c in selected if shape[0]==128 and shape[1]==16 and shape[3]=='zipf']
        c=[c for shape,c in selected if shape[0]==128]
        cost_ratio=max(row['plumbing_cycles_per_op']/budget(shape[0],shape[1]) for shape,row in a)
        hold_ratio=max(row['hold_p99_ns']/(3*delta*1000) for row in b)
        cpu=max(row['steward_cpu_pct_box'] for row in c)
        throughputs[delta]=math.exp(statistics.mean(math.log(row['throughput_ops_s']) for row in c))
        report['deltas'][delta]={'a':cost_ratio<=1,'b':hold_ratio<=1,'c':cpu<=1,
                                'max_cost_budget_ratio':cost_ratio,'max_hold_budget_ratio':hold_ratio,
                                'max_steward_cpu_pct_box':cpu,'gmean_throughput_128':throughputs[delta]}
    best=max(throughputs.values())
    candidates=[d for d,results in report['deltas'].items()
                if results['b'] and results['c'] and throughputs[d]>=0.99*best]
    chosen=min(candidates) if candidates else None
    report['delta_us']=chosen
    report['EPOCH']='PASS' if chosen and report['deltas'][chosen]['a'] else 'FAIL'
    report['EXACT-16']='FAIL'
    if chosen:
        ratios=[]; hold_ratios=[]; exact_ok=True
        for shape in SHAPES:
            if shape[0]!=128: continue
            e=cells[shape+('EPOCH',chosen)]; x=cells[shape+('EXACT-16',0)]
            ratio=x['throughput_ops_s']/e['throughput_ops_s']; ratios.append(ratio)
            holds=x['hold_p99_ns']<=0.7*e['hold_p99_ns']
            if e['hold_p99_ns']: hold_ratios.append(x['hold_p99_ns']/e['hold_p99_ns'])
            elif x['hold_p99_ns']: hold_ratios.append(float('inf'))
            exact_ok &= ratio>=0.97 and holds
        report['EXACT-16']='PASS' if exact_ok else 'FAIL'
        report['exact_min_throughput_ratio']=min(ratios)
        worst=max(hold_ratios,default=0)
        report['exact_max_hold_ratio']=worst if math.isfinite(worst) else 'infinite'
    report['selection']='REDESIGN'
    if report['EPOCH']=='PASS': report['selection']='EXACT-16' if report['EXACT-16']=='PASS' else 'EPOCH'
    return report

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('jsonl'); p.add_argument('--json',dest='json_output')
    p.add_argument('--allow-partial',action='store_true',help='print partial smoke summaries; never claim decision PASS')
    a=p.parse_args()
    with open(a.jsonl) as f: rows=[json.loads(line) for line in f if line.strip()]
    if not rows: raise ValueError('empty input')
    if len({r.get('binary_sha256') for r in rows})>1: raise ValueError('mixed binaries')
    cells=medians(rows); verdict=decide(cells)
    # Short cells may exercise the runner but cannot decide the five-second rule.
    if any(r['requested_seconds']!=5 for r in rows): verdict={'status':'INCOMPLETE','reason':'decision requires 5 s cells'}
    print('Medians across matched two-repeat cell medians. †: >=5% repeat spread / pair median in throughput, cycles, hold p99, or steward CPU.')
    print('| Scheme | Threads | Cells | ops/s | ops/s/thread | plumbing cycles/op | hold % | hold p50/p99/p999 us | steward mean us | steward box % | E advances/s | kicks/s | CAS failures |')
    print('|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|')
    for scheme,delta in ARMS:
        for n in sorted({shape[0] for shape in cells}):
            values=[v for shape,v in cells.items() if shape[0]==n and shape[-2:]==(scheme,delta)]
            if not values: continue
            m={field:statistics.median(v[field] for v in values) for field in METRICS}
            name=scheme+(f' {delta}us' if delta else '')+(' †' if any(v['dagger'] for v in values) else '')
            print(f'| {name} | {n} | {len(values)} | {m["throughput_ops_s"]:.0f} | {m["throughput_ops_s"]/n:.0f} | '
                  f'{m["plumbing_cycles_per_op"]:.1f} | {m["hold_rate"]*100:.3f} | '
                  f'{m["hold_p50_ns"]/1000:.2f}/{m["hold_p99_ns"]/1000:.2f}/{m["hold_p999_ns"]/1000:.2f} | '
                  f'{m["steward_pass_mean_ns"]/1000:.3f} | {m["steward_cpu_pct_box"]:.3f} | '
                  f'{m["E_advances_s"]:.0f} | {m["kicks_s"]:.0f} | {m["CAS_failures"]:.0f} |')
    print(json.dumps(verdict,sort_keys=True,indent=2))
    if a.json_output:
        with open(a.json_output,'w') as f:
            json.dump({'decision':verdict,'cells':[dict(shape=k,**v) for k,v in sorted(cells.items())]},f,indent=2)
            f.write('\n')
    return 0 if verdict['status']=='COMPLETE' or a.allow_partial else 2

if __name__=='__main__':
    try: sys.exit(main())
    except (ValueError,KeyError,ZeroDivisionError) as error:
        print(f'Invalid grid: {error}',file=sys.stderr); sys.exit(2)
