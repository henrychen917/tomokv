#!/usr/bin/env python3
"""Build and run seeded-defect negative-controls on production forced schedules.
Only the translation units owning a changed mechanism are replaced. A kill
requires the exact witness assertion after ARMED, never a crash or timeout.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess

ROOT=Path(__file__).resolve().parents[1]
BASE='build/strictplumb/fixtures/release'
CASES={
 'NC1':('NO_GATE',['tests/core_concurrency_unit.cc'],'strict3gate-mp','G forbids a successor before its predecessor'),
 'NC2':('GATE_APPLIED_ONLY',['tests/core_concurrency_unit.cc'],'strict3gate-m','gate requires performed, not only applied'),
 'NC3':('NO_ACK_M',['src/core/strict_order.cc'],'strict3gate-ack','rule R blocks the acknowledged handoff witness'),
 'NC4':('EXEC_NO_WAIT',['src/core/strict_order.cc'],'strict3gate-exec','EXEC with writes waits for older performed writes'),
 'NC5':('WATCH_NO_X',['src/cmd/xshard.cc'],'strict3gate-watch','WATCH abort records drawn X after dirty observation'),
 'NC7':('GATE_AT_DECISION',['tests/core_concurrency_unit.cc','src/cmd/xshard.cc'],'strict3gate-claim-cycle','gate-before-install breaks the cross-group claim cycle'),
 # strict5adopt: the polling gate rings only an owner that registered before sleeping (a busy
 # owner's poll runs its chain), so the MP schedule's pump completes both writes without the
 # completer's ring; the witness is the sleeping owner that only that ring can reach.
 'NC8':('NO_COMPLETER_WAKE',['src/core/order_watermark.cc'],'strict5poll-nc-sleep',"liveness: a sleeping owner MUST be rung by its predecessor's completion within 1 s"),
 # strict5adopt: the polling gate's io-wake row first requires the post-drain backstop's ring of
 # the registered sleeper (the Free-before-flush slot window no longer exists: G reads the
 # pipeline's progress word, not the predecessor's slot).
 'NC9':('NO_IO_WAKE',['src/core/order_watermark.cc'],'strict3gate-io-wake','IO post-drain backstop MUST ring the sleeper'),
}
# strict5adopt: R1 (SINGLE_WAITER, one waiter byte per ROB slot) is deleted with the park-and-wake
# gate: the polling gate has no per-slot waiters (each owner defers its own fragment in its own
# connection chain) and no source reads TOMO_STRICT3_SINGLE_WAITER.

def recipe(target):
    out=subprocess.check_output(['make','-C',str(ROOT),'-f','tests/strictplumb_fixture.mk','-Bn','FLAVOR=release',target],text=True)
    return next(shlex.split(line) for line in reversed(out.splitlines())
                if line.startswith('g++ ') and '-o '+target in line)

def run(args,log,timeout=600):
    with log.open('w') as f:
        return subprocess.run(args,cwd=ROOT,env={**os.environ,'LC_ALL':'C'},stdout=f,stderr=subprocess.STDOUT,timeout=timeout).returncode

def cell(name,args):
    macro,sources,selector,witness=CASES[name]
    dest=args.output/('negative-control-'+name);dest.mkdir(parents=True,exist_ok=True)
    replacements={};commands=[]
    for src in sources:
        original=BASE+'/'+src[:-3]+'.o';cmd=recipe(original)
        target=dest/(Path(src).stem+'.o');cmd[cmd.index('-o')+1]=str(target)
        cmd.insert(1,'-DTOMO_STRICT3_'+macro)
        cmd=['taskset','-c',args.build_cores,*cmd];commands.append(cmd)
        assert run(cmd,dest/(Path(src).stem+'-build.log'))==0,('build',name,src)
        replacements[original]=str(target)
    cmd=recipe(BASE+'/unit');cmd=[replacements.get(x,x) for x in cmd]
    binary=dest/'unit';cmd[cmd.index('-o')+1]=str(binary)
    commands.append(cmd);assert run(['taskset','-c',args.build_cores,*cmd],dest/'link.log')==0
    command=['taskset','-c',args.cores,'stdbuf','-oL',str(binary),selector]
    rc=run(command,dest/'witness.log',90);text=(dest/'witness.log').read_text()
    ok=rc==1 and 'ARMED witness ' in text and 'FAIL core concurrency: '+witness in text
    row=dict(control=name,definition=macro,kind='negative-control',returncode=rc,status='PASS' if ok else 'FAIL',
             witness=witness,command=command,recipes=commands,binary=str(binary),
             sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
    (dest/'result.json').write_text(json.dumps(row,indent=2)+'\n');print(name,row['status'],flush=True)
    return row

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=Path,required=True)
    p.add_argument('--cores',default='0-7');p.add_argument('--build-cores',default='0-111')
    p.add_argument('--control',choices=CASES,action='append');p.add_argument('--jobs',type=int,default=3)
    args=p.parse_args();args.output=args.output.resolve();args.output.mkdir(parents=True,exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        rows=list(pool.map(lambda name:cell(name,args),args.control or CASES))
    (args.output/'result.json').write_text(json.dumps(rows,indent=2)+'\n')
    return int(any(row['status']!='PASS' for row in rows))
if __name__=='__main__':raise SystemExit(main())
