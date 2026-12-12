#!/usr/bin/env python3
"""Gate's frozen whole-default identity proof and a binary negative-control.

Build the exact 879648e615 source with the candidate's cold INFO build metadata,
then check every linked function. No server is started here.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'tools'))
from lbstall_artifacts import Elf
BASE='879648e615'


def reference(candidate,cores,jobs):
    metadata=re.findall(rb'redis_git_sha1:([0-9a-f]{8})\r\nredis_git_dirty:([01])\r\n',candidate.read_bytes())
    assert len(set(metadata))==1,'candidate INFO build metadata missing/ambiguous'
    sha,dirty=(x.decode() for x in metadata[0])
    cache=ROOT/'build/strictv1/pre';source=cache/'source';objects=cache/'objects'
    source.mkdir(parents=True,exist_ok=True)
    full=subprocess.check_output(['git','-C',str(ROOT),'rev-parse',BASE+'^{commit}'],text=True).strip()
    manifest=dict(commit=full,INFO_git_sha1=sha,INFO_git_dirty=dirty)
    stamp=cache/'source-commit'
    if not stamp.exists():
        archive=cache/'source.tar'
        with archive.open('wb') as output:
            subprocess.run(['git','-C',str(ROOT),'archive',full],stdout=output,check=True)
        with tarfile.open(archive) as tar:tar.extractall(source,filter='data')
        archive.unlink();stamp.write_text(full+'\n')
    assert stamp.read_text().strip()==full,'unexpected reference source commit'
    receipt=cache/'build.json'
    if not receipt.exists() or json.loads(receipt.read_text())!=manifest:
        for variant in ('src','db0/src'):
            (objects/variant/'cmd/info_stats.o').unlink(missing_ok=True)
    command=['taskset','-c',cores,'make','-C',str(source),f'-j{jobs}',f'BUILD_ROOT={objects}',
             f'TOMO_INFO_GIT_SHA1={sha}',f'TOMO_INFO_GIT_DIRTY={dirty}','all']
    with (cache/'build.log').open('w') as log:
        subprocess.run(command,stdout=log,stderr=subprocess.STDOUT,check=True,env={**os.environ,'LC_ALL':'C'})
    receipt.write_text(json.dumps(manifest,indent=2)+'\n')
    return objects/'tomokv',manifest


def negative_control(binary,output):
    # Change the cold database-routing function's compare from >1 to >2. This
    # is outside the allowed main/helper pair. Never execute this image.
    elf=Elf(binary)
    symbols=[s for s in elf.symbols if s['name']=='_Z19tomokv_multidb_bootj' and s['info']&15==2]
    assert len(symbols)==1,symbols
    symbol=symbols[0];body=elf.body(symbol)
    needle=bytes.fromhex('83 ff 01')
    assert body.count(needle)==1,(symbol,body.hex())
    section=elf.sections[symbol['sec']]
    at=section[4]+symbol['value']-section[3]+body.index(needle)+2
    image=bytearray(elf.data);image[at]=2
    path=output/'tomokv-negative-control';path.write_bytes(image);path.chmod(0o644)
    (output/'negative-control.json').write_text(json.dumps(dict(symbol=symbol['name'],offset=at,
        before='01',after='02',sha256=hashlib.sha256(image).hexdigest(),executed=False),indent=2)+'\n')
    return path


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary',required=True);p.add_argument('--output',required=True)
    p.add_argument('--cores',default='0-111');p.add_argument('--jobs',type=int,default=24)
    p.add_argument('--build-only',action='store_true');a=p.parse_args()
    candidate=Path(a.binary).resolve();out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    pre,manifest=reference(candidate,a.cores,a.jobs)
    (out/'reference.json').write_text(json.dumps(manifest,indent=2)+'\n')
    if a.build_only:return 0
    with (out/'link-controls.log').open('w') as log:
        subprocess.run([sys.executable,str(ROOT/'tests/strict_boot_link.py'),'--cores',a.cores,
                        '--output',str(out/'link-controls')],stdout=log,stderr=subprocess.STDOUT,check=True)
    results=[]
    for label,binary,expected in [('candidate',candidate,0),('negative-control',negative_control(candidate,out),1)]:
        dest=out/label
        command=['taskset','-c',a.cores,sys.executable,str(ROOT/'tests/strict_order_identity.py'),
                 '--pre',str(pre),'--post',str(binary),'--whole-default','--output',str(dest)]
        with (out/(label+'.log')).open('w') as log:
            rc=subprocess.run(command,stdout=log,stderr=subprocess.STDOUT).returncode
        assert rc==expected,(label,rc,expected)
        summary=json.loads((dest/'summary.json').read_text())
        if label=='negative-control':
            assert summary['unexpected_differing_symbols']==['tomokv_multidb_boot(unsigned int)'],summary
        results.append(dict(label=label,status='PASS',returncode=rc,summary=summary))
        print('PASS',label,json.dumps(summary),flush=True)
    (out/'result.json').write_text(json.dumps(results,indent=2)+'\n')
    return 0


if __name__=='__main__':raise SystemExit(main())
