#!/usr/bin/env python3
"""Gate row: prefix-M/IOP units, stress and retained negative-control witnesses."""
import argparse
import json
import os
from pathlib import Path
import subprocess
ROOT=Path(__file__).resolve().parents[1]
def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',required=True)
    p.add_argument('--cores',default='0-7');p.add_argument('--build-cores',default='0-111')
    a=p.parse_args();out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    cpus=[]
    for part in a.cores.split(','):
        bounds=list(map(int,part.split('-')));cpus+=list(range(bounds[0],bounds[-1]+1))
    assert len(cpus)>=8
    env={**os.environ,'LC_ALL':'C','TOMO_ORDER_TEST_CPUS':','.join(map(str,cpus[:8])),
         'ASAN_OPTIONS':'detect_leaks=1','UBSAN_OPTIONS':'halt_on_error=1','TSAN_OPTIONS':'halt_on_error=1'}
    with (out/'build.log').open('w') as f:
        subprocess.run(['taskset','-c',a.build_cores,'make','-C',str(ROOT),'-f','tests/order_watermark.mk','-j6'],check=True,stdout=f,stderr=subprocess.STDOUT)
    rows=[]
    for kind in ['unit','unit-asan','unit-tsan','negative-control-count-m','negative-control-no-fence']:
        modes=['unit','stress'] if kind.startswith('unit') else ['fence'] if kind.endswith('no-fence') else ['unit']
        for mode in modes:
            command=['taskset','-c',a.cores]+(['setarch','x86_64','-R'] if kind=='unit-tsan' else [])+[str(ROOT/'build/strictplumb'/kind),mode,'10000000']
            path=out/(kind+'-'+mode+'.log')
            with path.open('w') as log:
                rc=subprocess.run(command,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=600).returncode
            expected=2 if kind.startswith('negative-control') else 0
            witness={'negative-control-count-m':'COUNT_M: closed first bracket',
                     'negative-control-no-fence':'NO_FENCE: completed consecutive slots'}.get(kind,'PASS order-watermark')
            ok=rc==expected and witness in path.read_text()
            row=dict(kind=kind,mode=mode,status='PASS' if ok else 'FAIL',returncode=rc,expected=expected,log=str(path));rows.append(row);print(json.dumps(row),flush=True)
    (out/'result.json').write_text(json.dumps(rows,indent=2)+'\n')
    for flavor in ('release','asan','tsan'):
        with (out/('fixture-'+flavor+'-build.log')).open('w') as log:
            subprocess.run(['taskset','-c',a.build_cores,'make','-C',str(ROOT),'-f',
                'tests/strictplumb_fixture.mk','-j16','FLAVOR='+flavor,
                'strictplumb-fixture','strictplumb-atomic'],check=True,stdout=log,stderr=subprocess.STDOUT)
        # IOP permits cross-key pipelined reads: v1 S/W/C/L expectations are
        # replaced by forced G/R/A/W witnesses, not silently weakened.
        for case,armed in [('strictplumb',8),('strict3gate',53),('rl12strictfix',44)]:
            path=out/('fixture-'+flavor+'-'+case+'.log')
            command=['taskset','-c',a.cores]+(['setarch','x86_64','-R'] if flavor=='tsan' else [])+[
                str(ROOT/'build/strictplumb/fixtures'/flavor/'unit'),case]
            with path.open('w') as log:
                rc=subprocess.run(command,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=600).returncode
            actual=path.read_text().count('ARMED '+case+' ')
            row=dict(kind='fixture-'+flavor,mode=case,status='PASS' if rc==0 and actual==armed else 'FAIL',
                     returncode=rc,armed=actual,expected_armed=armed,log=str(path))
            rows.append(row);print(json.dumps(row),flush=True)
        path=out/('fixture-'+flavor+'-blocking-x.log')
        command=['taskset','-c',a.cores]+(['setarch','x86_64','-R'] if flavor=='tsan' else [])+[
            str(ROOT/'build/strictplumb/fixtures'/flavor/'atomic-unit'),'plain_blocking_1','1s','1']
        with path.open('w') as log:
            rc=subprocess.run(command,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=600).returncode
        ok=rc==0 and 'PASS AT2 six blocking pop kinds, atomic=1' in path.read_text()
        row=dict(kind='fixture-'+flavor,mode='blocking-x',status='PASS' if ok else 'FAIL',
                 returncode=rc,log=str(path));rows.append(row);print(json.dumps(row),flush=True)
    (out/'result.json').write_text(json.dumps(rows,indent=2)+'\n')
    return int(any(row['status']!='PASS' for row in rows))
if __name__=='__main__':raise SystemExit(main())
