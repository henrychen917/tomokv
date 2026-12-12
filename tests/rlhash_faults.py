#!/usr/bin/env python3
"""Check live positive controls against separately compiled F1-F4 images.
F1-F3 detect stale values. F4 detects the live unsafe-admission invariant;
its directed unit additionally checks that an unsafe view was actually published.
No compiler, benchmark, gate, or paper driver is invoked by this runner.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
from rlhash_lane import boot

CASES = [
    (1, 'P1', 'hash_ryow.py', [], 'R1: stale after acknowledged HSET'),
    (1, 'P3', 'hash_order.py', [], ('acknowledged hash publication is stale', 'SESSION-BACKWARDS', 'HASH-ORDER', 'owner read regressed')),
    (2, 'P4-retire', 'hash_aba.py', ['--shape','restore'], ('HASH-ABA', 'writer read reused a stale source address')),
    (3, 'P4-publish', 'hash_aba.py', ['--shape','exec-restore'], ('HASH-ABA', 'writer read reused a stale source address')),
    (4, 'P2', 'hash_torn.py', ['--shape','exec-replace'], 'UNSAFE-HASH-VIEW admission during EXEC'),
]


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--positive',default='build/rlhash-post/tomokv')
    p.add_argument('--fault-prefix',default='build/rlhash-f')
    p.add_argument('--output',required=True);p.add_argument('--cores',default='48-55')
    p.add_argument('--client-cores',default='56-63');p.add_argument('--port',type=int,default=21150)
    a=p.parse_args();out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    results=[]
    def check(label, argv, output, expected, marker=None):
        result=subprocess.run(['taskset','-c',a.client_cores,*argv],capture_output=True,text=True,timeout=120)
        log=result.stdout+result.stderr
        (output/(label+'.log')).write_text(log)
        receipt=dict(label=label,argv=argv,returncode=result.returncode,expected=expected,required_failure=marker)
        (output/(label+'.json')).write_text(json.dumps(receipt,indent=2)+'\n')
        results.append(receipt);print(json.dumps(receipt),flush=True)
        assert result.returncode==expected,(label,log[-5000:])
        if marker:
            markers = (marker,) if isinstance(marker, str) else marker
            assert any(text in log for text in markers),(label,'wrong failure',log[-5000:])
    positive=out/'positive'
    with boot(a.positive,a.port,a.cores,positive):
        for _,label,script,args,_ in CASES:
            check(label,['python3','tests/'+script,'--port',str(a.port),*args],positive,0)
    for fault in range(1,5):
        binary=Path(a.fault_prefix+str(fault))/'tomokv'
        cell=out/f'F{fault}'
        with boot(binary,a.port+fault,a.cores,cell):
            for f,label,script,args,marker in CASES:
                if f==fault:check(label,['python3','tests/'+script,'--port',str(a.port+fault),*args],cell,1,marker)
        unit=binary.with_name('rlhash-core-unit')
        if fault>1:
            row='retire' if fault==2 else 'publish'
            marker={2:'cannot retain a retired source',3:'H2 must drop before a source can be parked',
                    4:'builder must refuse an undecided key'}[fault]
            check('directed-invariant',[str(unit),row],cell,1,marker)
        (cell/'sha256.json').write_text(json.dumps({str(path):hashlib.sha256(path.read_bytes()).hexdigest()
                                                  for path in (binary,unit)},indent=2)+'\n')
    (out/'results.json').write_text(json.dumps(results,indent=2)+'\n')
    print('PASS all live fault controls (F4 is admission invariant, not a claimed torn reply)',flush=True)


if __name__=='__main__':main()
