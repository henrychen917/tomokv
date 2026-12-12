#!/usr/bin/env python3
"""Existing correctness rows with integrated string and hash read-local. No rate verdicts."""
import argparse
from pathlib import Path
from rlhash_lane import boot, run


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary',required=True);p.add_argument('--output',required=True)
    p.add_argument('--cores',default='0-7');p.add_argument('--client-cores',default='8-15')
    p.add_argument('--port',type=int,default=21210);p.add_argument('--tsan',action='store_true')
    p.add_argument('--tsan-suppressions');p.add_argument('--engine',choices=('epoll','uring','all'),default='all')
    p.add_argument('--churn-only',action='store_true')
    a=p.parse_args();out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    for engine in (('epoll','uring') if a.engine=='all' else (a.engine,)):
        cell=out/f'{engine}-read-local';cell.mkdir(exist_ok=True)
        if not a.churn_only:
          with boot(a.binary,a.port,a.cores,cell,engine=engine,tsan=a.tsan,
                    tsan_suppressions=a.tsan_suppressions):
            for name,args in [('read_local_lane',[]),('read_local_lfu',[]),('ryow',[]),
                              ('atomic_torn',['--release-build']),('atomic_ryow',['--no-rate-assertions']),
                              ('atomic_hazards',[])]:
              run(cell,name,name+'.py',['127.0.0.1',a.port,*args],a.client_cores,timeout=360)
            for probe in ('mset-pair-4k','mset-pairrev-4k','mset-pair-100b','mset-pairrev-100b',
                          'owner-read','owner-read-value','owner-read-second','own-write','control-other-key'):
              run(cell,'rlorder-'+probe,'rlorder_probe.py',['--port',a.port,'--cell',probe,'--seconds',6,
                    '--require-read-local',1,'--allow-cross-key','--tag',f'rlhash-{engine}-{probe}'],a.client_cores,timeout=180)
            for shape in ('pipe','seq','getmget'):
              run(cell,'tornread-'+shape,'tornread.py',['--port',a.port,'--seconds',15,'--max-violations',1,
                    '--geometry','debug','--require-atomic',1,'--require-mode','1s','--require-read-local',1,
                    '--require-reorder',0,'--read-mode',shape,'--writer-kind','mset'],a.client_cores,timeout=180)
        if a.churn_only:
          with boot(a.binary,a.port,a.cores,cell,engine=engine,tsan=a.tsan,
                    tsan_suppressions=a.tsan_suppressions,extra=['--shards','64','--key-lb','1','--client-lb','1']):
            run(cell,'rlcache_churn','rlcache_churn.py',['127.0.0.1',a.port,25,48],a.client_cores,timeout=180)


if __name__=='__main__':main()
