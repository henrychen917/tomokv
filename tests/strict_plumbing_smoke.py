#!/usr/bin/env python3
"""Eight-worker assertion smoke only; rates are recorded, never judged."""
import argparse
import json
import os
from pathlib import Path
import subprocess

ROOT=Path(__file__).resolve().parents[1]


def negative_controls(a,out):
    source=(ROOT/'tools/strict_plumbing_bench.cc').read_text()
    defects={
        'ticket':('        return first;',
                  '        safe.value.store(first, std::memory_order_release); return first;'),
        'epoch':('lanes[id].floor.store(floor,std::memory_order_release);',
                 'lanes[id].floor.store(active.empty()?floor:floor+1,std::memory_order_release);'),
    }
    rows=[]
    for kind,(before,after) in defects.items():
        assert source.count(before)==1
        path=out/('negative-control-'+kind+'.cc');path.write_text(source.replace(before,after))
        binary=path.with_suffix('')
        with path.with_suffix('.build.log').open('w') as log:
            subprocess.run(['taskset','-c',a.build_cores,'g++','-std=c++20','-O2','-pthread',
                            str(path),'-o',str(binary)],stdout=log,stderr=subprocess.STDOUT,check=True)
        for impl in (('exact','chunk') if kind=='ticket' else ('epoch',)):
            command=['taskset','-c',a.cpus+','+a.reader_cpus,str(binary),'--threads','8',
                     '--cpus',a.cpus,'--reader-cpus',a.reader_cpus,'--implementation',impl,
                     '--duration-ms','20','--delay-min-us','5000','--delay-max-us','5000']
            log=out/('negative-control-'+impl+'.log')
            # With fewer cores than threads the ring of the bench can fill up first. Such a run shows nothing.
            for attempt in range(16):
                with log.open('w') as f:
                    proc=subprocess.run(command,stdout=f,stderr=subprocess.STDOUT,timeout=30,
                                        env={**os.environ,'LC_ALL':'C'})
                diagnostic=log.read_text()
                if proc.returncode==0 or 'completion ring capacity' not in diagnostic: break
            assert proc.returncode!=0 and 'invariant failed: watermark cover' in diagnostic,diagnostic
            rows.append(dict(implementation=impl,status='PASS',returncode=proc.returncode,argv=command))
            print(f'PASS negative-control {impl}: premature watermark rejected',flush=True)
    (out/'negative-controls.json').write_text(json.dumps(rows,indent=2)+'\n')


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary',required=True);p.add_argument('--output',required=True)
    p.add_argument('--cpus',default='0-7');p.add_argument('--reader-cpus',default='128-130')
    p.add_argument('--build-cores',default='0-111')
    a=p.parse_args();out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    rows=[]
    for k in (1,8,32):
        command=[str(Path(a.binary).resolve()),'--threads','8','--cpus',a.cpus,
                 '--reader-cpus',a.reader_cpus,'--writes-per-pass',str(k),'--duration-ms','200']
        # The caller's inherited affinity may be only the load allocation.
        command=['taskset','-c',a.cpus+','+a.reader_cpus,*command]
        with (out/f'k{k}.json').open('w') as stdout,(out/f'k{k}.log').open('w') as stderr:
            subprocess.run(command,stdout=stdout,stderr=stderr,env={**os.environ,'LC_ALL':'C'},check=True,timeout=60)
        data=json.loads((out/f'k{k}.json').read_text());results=data['results']
        assert [(r['implementation'],r['tick_us']) for r in results]==[
            ('exact',0),('chunk',0),('epoch',1),('epoch',2),('epoch',5),('epoch',10)]
        for r in results:
            assert r['assertions']=='PASS' and r['threads']==8 and r['writes']>0
            assert len(r['writes_per_second_per_thread'])==8
            assert r['watermark_lag_us']['samples']==r['writes']
            assert r['completion_to_visibility_us']['samples']==r['writes']
            assert r['reader_hold_us']['samples']>0 and r['cpu_ns_per_write']>0
            assert abs(sum(r['writes_per_second_per_thread'])-r['writes_per_second'])<.01
            for metric in ('watermark_lag_us','completion_to_visibility_us','reader_hold_us'):
                assert 0<=r[metric]['p50']<=r[metric]['p99']<=r[metric]['max']+.001
        rows.append(dict(writes_per_pass=k,status='PASS',variants=len(results),argv=command))
        print(f'PASS K={k}: six implementations/ticks, all writes covered, reader holds observed',flush=True)
    (out/'result.json').write_text(json.dumps(rows,indent=2)+'\n')
    negative_controls(a,out)


if __name__=='__main__':main()
