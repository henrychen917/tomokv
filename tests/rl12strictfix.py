#!/usr/bin/env python3
"""Gate jobs for strictfix forced schedules, negative controls and live wire cells."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time
from rlhash_lane import boot
from strict_order_lane import CONFIGS, STRICT_CONFIGS, config
from rl12strictfix_controls import CONTROLS, build

ROOT=Path(__file__).resolve().parents[1]
UNITS={'release':'build/strictorder-unit','asan':'build/core-concurrency-mdbqsbr-asan',
       'tsan':'build/core-concurrency-mdbqsbr-tsan'}
WITNESSES={
    'f2':'F2 partial ack cut keeps the client queued in every policy',
    'f3':'F3 completed cleanup cannot release a pending publisher',
    'f4-prefix':'F4 EXEC waits for older notification retirement',
    'f4-children':'F4 EXEC child keyspace event enters delivery before its PUBLISH',
    'f4-tracking':'F4 remote invalidation owns the FIFO ahead of the child PUBLISH',
    'f5':'F5 busy-script direct WB gate holds the invisible acknowledgement',
    'f6-shutdown':'F6 pending publish completion has an owning lifetime',
    'f6-latency':'F6 chained publish records its latency histogram',
}


def run(out,label,cmd,expected=0,witness=None,timeout=600):
    out.mkdir(parents=True,exist_ok=True); logfile=out/(label+'.log');start=time.monotonic()
    env={**os.environ,'LC_ALL':'C','ASAN_OPTIONS':'detect_leaks=1:abort_on_error=1',
         'UBSAN_OPTIONS':'halt_on_error=1','TSAN_OPTIONS':'halt_on_error=1:exitcode=66'}
    try:
        with logfile.open('w') as log:
            rc=subprocess.run(list(map(str,cmd)),cwd=ROOT,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=timeout).returncode
    except subprocess.TimeoutExpired: rc=124
    content=logfile.read_text()
    good=rc==expected and (not witness or 'FAIL core concurrency: '+witness in content.splitlines())
    row=dict(label=label,status='PASS' if good else 'FAIL',returncode=rc,expected_returncode=expected,
             argv=list(map(str,cmd)),seconds=round(time.monotonic()-start,3),log=str(logfile),
             armed=content.count('ARMED rl12strictfix '))
    (out/(label+'.json')).write_text(json.dumps(row,indent=2)+'\n')
    print(json.dumps(row),flush=True);return row


def units(a,out):
    rows=[]
    for flavor,target in UNITS.items():
        cmd=(['setarch','x86_64','-R'] if flavor=='tsan' else [])+['taskset','-c',a.cores,str(ROOT/target),'rl12strictfix']
        row=run(out,flavor,cmd)
        if row['armed']!=55: row['status']='FAIL'
        rows.append(row)
    return rows


def negative(a,out):
    rows=[]
    for kind in CONTROLS:
        binary=build(kind,a.build_cores,a.jobs,cached_only=a.no_build)
        cases=('f2-wb0','f2-wb1') if kind=='f2' else ('f3','f3-default') if kind=='f3' else (kind,)
        for case in cases:
            for arm,local in [('plain',0),('plain',1),('r7',0),('r7',1),('split',0)]:
                label=f'negative-control-{case}-{arm}-rl{local}'
                rows.append(run(out,label,['taskset','-c',a.cores,binary,
                    f'rl12strictfix-{case}-{arm}-rl{local}'],1,WITNESSES[kind],60))
    binary=build('f3',a.build_cores,a.jobs,'asan',cached_only=a.no_build)
    rows.append(run(out,'negative-control-f3-asan',['taskset','-c',a.cores,binary,
                   'rl12strictfix-f3-plain-rl0'],1,WITNESSES['f3'],60))
    return rows


def live(a,out):
    rows=[]
    names=a.config or STRICT_CONFIGS
    for name in names:
        cfg=config(name)
        for policy in (0,1,2):
            label=name+'-wb'+str(policy);cell=out/label;cell.mkdir(parents=True,exist_ok=True)
            with boot(a.binary,a.port,a.cores,cell,**cfg,tsan=a.tsan,
                      extra=('--strict-order','1','--databases','1','--wb-policy',str(policy))):
                rows.append(run(cell,'wire',['taskset','-c',a.client_cores,sys.executable,
                    ROOT/'tests/rl12strictfix_live.py','--port',a.port,'--rounds',a.rounds],timeout=180))
    return rows


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--case',choices=('units','negative','live'),required=True)
    p.add_argument('--output',required=True);p.add_argument('--binary',default=str(ROOT/'build/tomokv'))
    p.add_argument('--cores',default='0-7');p.add_argument('--client-cores',default='128-135')
    p.add_argument('--build-cores',default='0-111');p.add_argument('--port',type=int,default=30000)
    p.add_argument('--jobs',type=int,default=32);p.add_argument('--rounds',type=int,default=16)
    p.add_argument('--config',action='append',choices=CONFIGS);p.add_argument('--no-build',action='store_true')
    p.add_argument('--tsan',action='store_true');a=p.parse_args()
    out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    rows=globals()[a.case](a,out)
    (out/'result.json').write_text(json.dumps(rows,indent=2)+'\n')
    return int(any(row['status']!='PASS' for row in rows))


if __name__=='__main__':raise SystemExit(main())
