#!/usr/bin/env python3
"""Gate-owned read-local release tests, with one fresh PID-owned boot per cell."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
from rlhash_lane import boot

ROOT = Path(__file__).resolve().parents[1]


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--case',required=True,choices=('broad','observe','multidb','migration','flip'))
    p.add_argument('--binary',required=True);p.add_argument('--output',required=True)
    p.add_argument('--port',type=int,required=True);p.add_argument('--cores',default='0-7')
    p.add_argument('--client-cores',default='8-15');p.add_argument('--smoke',action='store_true')
    p.add_argument('--keep-going',action='store_true',help='retain failures and boot each remaining independent cell')
    a=p.parse_args();out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    configs=[dict(engine=net,atomic=at,reorder=ro,strict=so)
             for net in ('epoll','uring') for at in (0,1) for ro in ((0,) if a.case=='flip' else (0,1))
             for so in (0,1) if not (so and not at)]
    if a.case == 'flip':
        # FLIP is split mode only and the strict engine is fused-only (strict6single): a strict
        # FLIP cell is not a valid mode, as a1ebf5e74e found for broad. 504a9967e1 already refused
        # these boots ('tomokv-strict requires --thread-mode 1s'; docs/splitout baseline-rl12-flip);
        # the refusal is asserted by the broad case and by strict_order_lane's 2s configurations.
        configs = [cfg for cfg in configs if not cfg['strict']]
    if a.case == 'broad':
        # The strict executable is fused-only: strict 2s is not a valid mode. Its boot
        # refusal is asserted below with the other unsupported 2s settings.
        configs = [dict(**cfg, mode=mode, read_local=local, databases=db)
                   for cfg in configs for mode, local in (('1s', 0), ('1s', 1), ('2s', 0))
                   for db in (1, 16) if not (mode == '2s' and (cfg['reorder'] or cfg['strict']))]
    if a.smoke: configs=[dict(engine='epoll',atomic=1,reorder=0,strict=so) for so in (0,1)]
    rows=[]
    for cfg in configs:
        name=f"{cfg['engine']}-at{cfg['atomic']}-ro{cfg['reorder']}-so{cfg['strict']}"
        if a.case == 'broad':
            name += f"-{cfg.get('mode', '1s')}-rl{cfg.get('read_local', 1)}-db{cfg.get('databases', 1)}"
        extra=['--strict-order',str(cfg['strict']),'--databases',str(cfg.get('databases', 16 if a.case=='multidb' else 1))]
        if a.case=='migration':extra += ['--key-lb','1']
        boot_cfg={k:v for k,v in cfg.items() if k not in ('strict', 'databases')}
        boot_cfg.setdefault('mode', '2s' if a.case=='flip' else '1s')
        boot_cfg.setdefault('read_local', 0 if a.case=='flip' else 1)
        attempts=3 if a.case=='migration' else 1
        for attempt in range(1,attempts+1):
            trial=out/(name if attempt==1 else name+'-rearm-'+str(attempt));trial.mkdir(exist_ok=True)
            retry=False
            try:
                with boot(a.binary,a.port,a.cores,trial,**boot_cfg,extra=extra):
                    cmd=['taskset','-c',a.client_cores,sys.executable,str(ROOT/'tests'/f'rl12_{a.case}.py'),
                         '--port',str(a.port)]
                    if a.case == 'broad':
                        cmd += ['--read-local', str(boot_cfg['read_local']),
                                '--databases', str(cfg.get('databases', 1))]
                    with (trial/'probe.log').open('w') as log:
                        rc=subprocess.run(cmd,cwd=ROOT,env={**os.environ,'LC_ALL':'C'},
                                          stdout=log,stderr=subprocess.STDOUT,timeout=120).returncode
                # A missed movement window gets a fresh boot/hash seed and fresh
                # state, at the SAME deadline. A data error/crash never retries.
                retry=(a.case=='migration' and rc==1 and attempt<attempts and
                       'NOT-ARMED: no hot hash shard migrated with live views' in (trial/'probe.log').read_text())
                row=dict(configuration=name,attempt=attempt,status='PASS' if rc==0 else 'NOT_ARMED_RETRY' if retry else 'FAIL',returncode=rc,log=str(trial/'probe.log'))
            except Exception as error:
                row=dict(configuration=name,attempt=attempt,status='FAIL',error=repr(error),log=str(trial/'probe.log'))
            rows.append(row);print(json.dumps(row),flush=True)
            (out/'result.json').write_text(json.dumps(rows,indent=2)+'\n')
            if row['status']=='PASS':break
            if not retry:
                if not a.keep_going:return 1
                break
    if a.case == 'broad' and not a.smoke:
        for flag, message, extra in [('--read-local', '--read-local 1 requires --thread-mode 1s', []),
                                     ('--reorder', '--reorder 1 requires --thread-mode 1s', []),
                                     # splitout: strict boots stay on tomokv, which has no split mode.
                                     ('--strict-order', '--thread-mode 2s is unavailable: tomokv is '
                                      'fused (1s) only', ['--atomic', '1'])]:
            name = 'unsupported-2s-' + flag[2:]
            trial = out/name; trial.mkdir(exist_ok=True)
            cmd = ['taskset', '-c', a.cores, a.binary, '--port', str(a.port),
                   '--thread-mode', '2s', '--shards', '16', '--ratio', '6:2', flag, '1', *extra]
            with (trial/'refusal.log').open('w') as log:
                proc = subprocess.Popen(cmd, cwd=trial, env={**os.environ, 'LC_ALL':'C'},
                                        stdout=log, stderr=subprocess.STDOUT)
                try:
                    rc = proc.wait(timeout=10)
                finally:
                    if proc.poll() is None: proc.kill(); proc.wait()
            assert rc != 0 and message in (trial/'refusal.log').read_text(), (name, rc)
            row = dict(configuration=name, status='PASS', refused=True, pid=proc.pid,
                       returncode=rc, log=str(trial/'refusal.log'))
            rows.append(row); print(json.dumps(row), flush=True)
        (out/'result.json').write_text(json.dumps(rows, indent=2)+'\n')
    return int(sum(row['status']=='PASS' and not row.get('refused') for row in rows)!=len(configs))


if __name__=='__main__':raise SystemExit(main())
