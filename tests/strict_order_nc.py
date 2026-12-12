#!/usr/bin/env python3
"""Negative controls must fail their own assertion, never merely crash or time out."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
from strict_order_lane import STRICT_CONFIGS as CONFIGS, config, probe
from rlhash_lane import boot
from strict_order_build import ROOT, CONTROLS

CLASSES=('owner-owner','write-write','scatter-point','point-scatter','local-after-owner',
         'inline-atomic','inline-churn','inline-expired','inline-clock','inline-mget','exec','publish',
         'publish-after-owner','publish-chain','no-cut','watermark','aofwait','wake','busy','busy-watermark')
FENCE_FAILURES=set(CLASSES)-{'publish-chain','no-cut','watermark','aofwait','busy-watermark'}
EXPECTED={'fence':FENCE_FAILURES,'watermark':{'watermark','busy-watermark'},'cut':{'no-cut'},'publish':{'publish-chain'}}


def failure_witness(kind,cls):
    if kind=='fence':
        # Busy admission now decodes KILL/NOSAVE before checking the prefix.
        # Removing S must therefore kill the ordinary HELLO busy-service witness.
        if cls=='busy': return 'busy service preserves the broad command fence in both modes'
        return ('failed inline read fences younger frame' if cls.startswith('inline-') else
                'strict frame fence leaves every younger frame unconsumed')
    return {'watermark':'watermark blocks exactly strict frames',
            'cut':'inline plain new is followed by versioned new, never the predecessor',
            'publish':'strict P waits for notification retirement'}[kind]


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output',required=True);p.add_argument('--port',type=int,default=26000)
    p.add_argument('--cores',default='0-7');p.add_argument('--client-cores',default='8-15')
    p.add_argument('--build-cores',default='0-111');p.add_argument('--seconds',type=float,default=3)
    p.add_argument('--no-build',action='store_true');a=p.parse_args()
    out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    if not a.no_build:
        with (out/'build.log').open('w') as f:
            subprocess.run([sys.executable,str(ROOT/'tests/strict_order_build.py'),'--cores',a.build_cores],
                           cwd=ROOT,stdout=f,stderr=subprocess.STDOUT,check=True)
    results=[]
    for kind in CONTROLS:
        image=ROOT/'build/strictorder/controls'/kind
        for cls in CLASSES:
            variants=['strictorder-'+cls]
            if kind=='cut' and cls=='no-cut':
                variants=['strictorder-no-cut-'+parser+'-rl1-so1' for parser in ('plain','r7')]
            for variant in variants:
                log=out/(kind+'-'+variant+'.log')
                with log.open('w') as f:
                    try: code=subprocess.run(['taskset','-c',a.cores,str(image/'unit'),variant],
                                              stdout=f,stderr=subprocess.STDOUT,timeout=60).returncode
                    except subprocess.TimeoutExpired: code=124
                text=log.read_text();must_fail=cls in EXPECTED[kind]
                count=sum(x.startswith('ARMED strictorder ') for x in text.splitlines())
                witness='FAIL core concurrency: '+failure_witness(kind,cls)
                ok=(code==1 and witness in text.splitlines() and count>0) if must_fail else (code==0 and count==(4 if cls.startswith('inline-') else 10))
                row=dict(control=kind,unit=cls,variant=variant,expected_failure=must_fail,returncode=code,
                         armed=count,status='PASS' if ok else 'FAIL',log=str(log))
                results.append(row);print(json.dumps(row),flush=True)
        if kind=='cut': continue  # deterministic inline/versioned schedule is the cut oracle
        names=CONFIGS if kind=='fence' else [n for n in CONFIGS if ('at1' in n if kind=='watermark' else True)]
        for name in names:
            cfg=config(name);trial=out/(kind+'-'+name);trial.mkdir(exist_ok=True)
            cells=['set-pair-skewed','strlen-prefix','get-pair-piped','mget-pair'] if kind=='fence' else ['watermark' if kind=='watermark' else 'notify-publish']
            seen=False;records=[]
            # A missed notification window gets fresh state/hash seeds, with
            # the same duration and skew. Never call a zero-violation run a kill.
            for attempt in range(4):
                fresh = trial/('fresh-' + str(attempt)); fresh.mkdir(exist_ok=True)
                with boot(image/'tomokv',a.port,a.cores,fresh,**cfg,extra=('--strict-order','1','--databases','1')):
                    for cell in cells:
                        directory=fresh/cell;directory.mkdir(exist_ok=True)
                        # Split owner queues offer fewer accidental reorderings.
                        # Widen only the stimulus, retaining every acceptance rule.
                        seconds=max(a.seconds,6) if cfg['mode']=='2s' else a.seconds
                        row=probe(a,directory,cell,seconds,4,True,place_connections=bool(attempt % 2))
                        records.append(row)
                        # Anti-vacuity failure alone cannot kill a negative control.
                        if row['returncode']==1 and row['probe'].get('violations',0)>0:
                            seen=True;break
                if seen: break
            result=dict(control=kind,configuration=name,status='PASS' if seen else 'FAIL',
                        reason='observed forbidden order' if seen else 'NOT-SENSITIVE',probes=records)
            results.append(result);print(json.dumps(result),flush=True)
    (out/'negative-controls.json').write_text(json.dumps(results,indent=2)+'\n')
    return int(any(r['status']!='PASS' for r in results))


if __name__=='__main__':raise SystemExit(main())
