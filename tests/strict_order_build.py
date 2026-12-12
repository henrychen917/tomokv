#!/usr/bin/env python3
"""Build correctness negative controls by replacing only strict-only objects.
Recipes come from this Makefile; original per-file compiler budgets stay intact.
strict6single: the server image is the one executable (build/tomokv) relinked with the strict
engine's strict_order objects replaced; --strict-order 1 selects that engine in-process.
"""
import argparse
import concurrent.futures
import json
from pathlib import Path
import shlex
import subprocess

ROOT=Path(__file__).resolve().parents[1]
CONTROLS=('fence','watermark','cut','publish')


def recipe(target):
    engine=['BUILD_ROOT=build/strict-engine','TOMO_STRICT_BUILD=1','TOMO_STRICT_ENGINE=1']
    options=engine if target.startswith('build/strict-engine/') else []
    output=subprocess.check_output(['make','-C',str(ROOT),'-Bn',*options,target],text=True)
    return next(shlex.split(line) for line in reversed(output.splitlines())
                if line.startswith('g++ ') and ('-o '+target) in line)


def run(command,log):
    with log.open('w') as f:
        subprocess.run(command,cwd=ROOT,stdout=f,stderr=subprocess.STDOUT,check=True)


def build(kind,cores):
    out=ROOT/'build/strictorder/controls'/kind;out.mkdir(parents=True,exist_ok=True)
    # Ack sensitivity needs a paired reader-admission bypass: ordinary Rule W
    # otherwise masks an early acknowledgement at the third-party GET parser.
    definitions={'ack-reader':['WATERMARK'], 'ack-both':['WATERMARK','ACK']}.get(kind,[kind.upper()])
    macros=['-DTOMO_STRICT_NC_'+definition for definition in definitions]
    rows=[]
    for namespace,path in [('db','build/strict-engine/src/core/strict_order.o'),('db0','build/strict-engine/db0/src/core/strict_order.o'),
                           ('unit','build/strictorder-release/src/core/strict_order.o')]:
        command=recipe(path);target=out/(namespace+'.o'); command[command.index('-o')+1]=str(target)
        command[1:1]=macros;command=['taskset','-c',cores,*command]
        run(command,out/(namespace+'-build.log'));rows.append(command)
    for label,target,replacements in [
        ('server','build/tomokv',{'build/strict-engine/src/core/strict_order.o':out/'db.o','build/strict-engine/db0/src/core/strict_order.o':out/'db0.o'}),
        ('unit','build/strictorder-unit',{'build/strictorder-release/src/core/strict_order.o':out/'unit.o'})]:
        command=recipe(target);command=[str(replacements.get(x,x)) for x in command]
        assert all(str(v) in command for v in replacements.values()),(label,'replacement not linked')
        command[command.index('-o')+1]=str(out/('tomokv' if label=='server' else 'unit'))
        run(['taskset','-c',cores,*command],out/(label+'-link.log'));rows.append(command)
    (out/'recipes.json').write_text(json.dumps(rows,indent=2)+'\n')
    print('BUILT',kind,flush=True)


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--cores',default='0-111')
    p.add_argument('--control',choices=CONTROLS+('ack','ack-reader','ack-both'),action='append');a=p.parse_args()
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(lambda k:build(k,a.cores),a.control or CONTROLS))


if __name__=='__main__':main()
