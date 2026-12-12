#!/usr/bin/env python3
"""Build and run existing core/read-local units with lane object instrumentation."""
import argparse,json,os,subprocess
from pathlib import Path


def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--build-root',required=True)
 p.add_argument('--variant',choices=('release','asan','tsan'),required=True);a=p.parse_args()
 root=Path(a.build_root);out=root/'existing-units';out.mkdir(exist_ok=True)
 flags=['-std=c++20','-O1','-g','-Wall','-Wextra','-march=native','-pthread','-I.']
 if a.variant!='release':flags+=['-fsanitize='+('address,undefined' if a.variant=='asan' else 'thread'),'-fno-omit-frame-pointer','-no-pie']
 else:flags+=['-DTOMO_JEMALLOC']
 objects=sorted(map(str,(root/'rlhash-unit-objects').rglob('*.o')))+sorted(map(str,(root/'third_party/lua/helpers').glob('*.o')))
 env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:abort_on_error=1','UBSAN_OPTIONS':'halt_on_error=1','TSAN_OPTIONS':'halt_on_error=1:exitcode=66'}
 prefix=['taskset','-c','0-111']+(['setarch','x86_64','-R'] if a.variant=='tsan' else [])
 records=[]
 def invoke(label,args):
  with (out/(label+'.log')).open('w') as f:r=subprocess.run(args,stdout=f,stderr=subprocess.STDOUT,env=env,timeout=300)
  records.append(dict(label=label,argv=args,returncode=r.returncode));(out/'results.json').write_text(json.dumps(records,indent=2)+'\n')
  print(label,r.returncode,flush=True)
  assert r.returncode==0,(out/(label+'.log')).read_text()[-5000:]
 binary=out/'core-concurrency-unit'
 invoke('build-core',['taskset','-c','0-111','g++',*flags,'-DTOMO_CORE_CONCURRENCY_TEST','-DTOMO_RLHASH_TEST','-DTOMO_STORE_REGRESSION_TEST','tests/core_concurrency_unit.cc',*objects,'-o',str(binary),*(['-ljemalloc'] if a.variant=='release' else []),'-luring','-pthread','-lssl','-lcrypto','-lm'])
 for row in ('watch','lifetime','drain','route','snapshot','config','notify','rlorder','rlxshard'):
  invoke('core-'+row,[*prefix,str(binary),row])
 for name in ('read_local_ring_unit','read_local_write_ring_unit'):
  binary=out/name
  invoke('build-'+name,['taskset','-c','0-111','g++',*flags,'tests/'+name+'.cc','-o',str(binary),*(['-ljemalloc'] if a.variant=='release' else []),'-luring'])
  invoke(name,[*prefix,str(binary)])


if __name__=='__main__':main()
