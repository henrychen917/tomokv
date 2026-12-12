#!/usr/bin/env python3
"""Correctness-only strict-order campaign. Gate jobs own this runner and its logs.
Every server is LC_ALL=C, pinned, and stopped by the PID returned by Popen.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import subprocess
import shutil
import socket
import sys
import time
import traceback
import _lib
from rlhash_lane import boot
from strict_order_probe import CELLS

ROOT=Path(__file__).resolve().parents[1]
CONFIGS=[f'{mode}-rl{rl}-ro{ro}-at{at}-{net}'
         for mode in ('1s','2s') for rl in (0,1) for ro in (0,1)
         for at in (0,1) for net in ('uring','epoll')
         if mode=='1s' or (rl==0 and ro==0)]

STRICT_CONFIGS=[name for name in CONFIGS if "-at1-" in name and name.startswith("1s-")]

def config(name):
    mode,rl,ro,at,net=name.split('-')
    return dict(mode=mode,read_local=int(rl[2:]),reorder=int(ro[2:]),atomic=int(at[2:]),engine=net)


def run(out,label,script,args,cores,timeout=180):
    command=['taskset','-c',cores,sys.executable,str(ROOT/'tests'/script),*map(str,args)]
    started=time.monotonic(); log=out/(label+'.log')
    try:
        with log.open('w') as f:
            proc=subprocess.run(command,cwd=ROOT,stdout=f,stderr=subprocess.STDOUT,timeout=timeout,
                                env={**os.environ,'LC_ALL':'C'})
        code=proc.returncode
    except subprocess.TimeoutExpired: code=124
    result=dict(label=label,argv=command,returncode=code,status='PASS' if code==0 else 'FAIL',
                seconds=round(time.monotonic()-started,3),log=str(log))
    (out/(label+'.json')).write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result),flush=True)
    return result


@contextlib.contextmanager
def oracle(port,cores,out):
    reference_root=os.environ.get('REDIS74_ROOT')
    name=(os.environ.get('STRICTORDER_REDIS') or
          (str(Path(reference_root)/'src/redis-server') if reference_root else None) or
          shutil.which('redis-server'))
    assert name, 'Redis 7.4 oracle is required; set STRICTORDER_REDIS'
    binary=Path(name).resolve()
    assert binary.is_file(), 'Redis 7.4 oracle binary is required'
    with (out/'oracle.log').open('w') as f:
        proc=subprocess.Popen(['taskset','-c',cores,str(binary),'--port',str(port),'--save','',
                '--appendonly','no','--enable-debug-command','yes','--bind','127.0.0.1'],
                cwd=out,env={**os.environ,'LC_ALL':'C'},stdout=f,stderr=subprocess.STDOUT)
        try:
            deadline=time.monotonic()+20
            while True:
                assert proc.poll() is None, 'Redis oracle exited before readiness'
                try:
                    ready=_lib.Conn('127.0.0.1',port,timeout=1)
                    assert ready.must('PING')==b'PONG';ready.close();break
                except OSError:
                    assert time.monotonic()<deadline, 'Redis oracle readiness timed out'
                    time.sleep(.02)
            yield proc
        finally:
            if proc.poll() is None: proc.terminate()
            try: proc.wait(timeout=20)
            except subprocess.TimeoutExpired: proc.kill(); proc.wait()
            (out/'oracle-exit.json').write_text(json.dumps(dict(pid=proc.pid,returncode=proc.returncode)))


def batteries(a,out,cfg,reserved):
    port=a.port; host='127.0.0.1'; at=cfg['atomic']; rl=cfg['read_local']
    tests=[('ryow','ryow.py',[host,port]),
           ('torn_mset','torn_mset.py',[host,port,a.seconds]+([] if at else ['--inside-shard']))]
    # EXEC is atomic at either setting; cross-shard MSET is atomic only at 1.
    # Only reply-dependent reads have an IOP cross-key edge. Pipelined shape
    # reachability is forced in strict3gate; same-command atomicity remains here.
    for writer in (('mset','exec') if at else ('exec',)):
        for shape in ('seq',):
            tests.append((f'tornread-{writer}-{shape}','tornread.py',
                          ['--port',port,'--seconds',a.seconds,'--max-violations',1,
                           '--key-geometry','cross','--read-mode',shape,'--writer-kind',writer,
                           '--lag-noise',2,'--mget-noise',1,'--read-delay-us',50 if at else 0]))
    if at:
        tests += [('atomic_ryow','atomic_ryow.py',[host,port,'--no-rate-assertions']),
                  ('atomic_torn','atomic_torn.py',[host,port]),
                  ('atomic_hazards','atomic_hazards.py',[host,port]),
                  ('pipeorder','pipeorder.py',[port])]
    if rl:
        tests += [('hash_torn','hash_torn.py',['--port',port,'--seconds',a.seconds]),
                  ('hash_ryow','hash_ryow.py',['--port',port]),
                  ('read_local_lane','read_local_lane.py',[host,port])]
        from rlorder_probe import CELLS as OLD_CELLS
        for cell in OLD_CELLS:
            tests.append(('rlorder-'+cell,'rlorder_probe.py',['--port',port,'--cell',cell,
                           '--seconds',a.seconds,'--require-read-local',1,'--allow-cross-key']))
    results=[run(out,label,script,args,a.client_cores,300) for label,script,args in tests]
    reserved.pop(port+1).close()
    with oracle(port+1,a.cores,out):
        results.append(run(out,'notify_order','notify_order.py',[host,port,'--oracle',host,port+1,
                            '--mode',cfg['mode'],'--engine',cfg['engine'],'--atomic',at,
                            '--read-local',rl,'--connect-cores',a.cores],a.client_cores))
    return results


def probe(a,out,cell,seconds,skew,strict,place_connections=False,waits=False):
    args=['--port',a.port,'--cell',cell,'--seconds',seconds,'--skew',skew]
    if place_connections: args += ['--connect-cores',a.cores]
    if strict: args += ['--require-zero']
    if waits: args += ['--reader-waits']
    label=cell+('-waits' if waits else '')
    row=run(out,label,'strict_order_probe.py',args,a.client_cores,180)
    records=[]
    for line in (out/(label+'.log')).read_text().splitlines():
        if line.startswith('{'):
            try: records.append(json.loads(line))
            except ValueError: pass
    row['probe']=records[-1] if records else {}
    return row


def strict(a,name):
    # These user ports overlap Linux's ephemeral range on the research box.
    # Keep the later oracle/TLS ports bound while earlier probes create clients;
    # otherwise a client can consume a leased port before its server starts.
    reserved={}
    try:
        if config(name)['atomic']:
            for port in (a.port+1,a.port+2):
                sock=socket.socket()
                reserved[port]=sock
                sock.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
                sock.bind(('127.0.0.1',port))
        return strict_reserved(a,name,reserved)
    finally:
        for sock in reserved.values():sock.close()


def strict_reserved(a,name,reserved):
    out=Path(a.output)/name;out.mkdir(parents=True,exist_ok=True);cfg=config(name);rows=[]
    if cfg['mode'] == '2s':
        # splitout: tomokv has no split mode (tomokv-split has no strict engine): any strict
        # boot with --thread-mode 2s is refused while parsing, before the atomic check.
        from strict_boot import refuse
        result=refuse(a.binary,['--strict-order','1','--atomic',str(cfg['atomic']),'--thread-mode','2s'],
                      a.cores,out,'--thread-mode 2s is unavailable: tomokv is fused (1s) only')
        result.update(configuration=name,strict_order=1,boot_refusal=True)
        (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
        print(json.dumps(result),flush=True)
        return result
    if not cfg['atomic']:
        from strict_boot import refuse
        result=refuse(a.binary,['--strict-order','1','--atomic','0','--thread-mode',cfg['mode'],
                              '--net-io',cfg['engine'],'--read-local',str(cfg['read_local']),
                              '--reorder',str(cfg['reorder'])],a.cores,out,'requires --atomic 1')
        result.update(configuration=name,strict_order=1,boot_refusal=True)
        (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
        print(json.dumps(result),flush=True)
        return result
    if cfg['mode'] == '2s':
        from strict_boot import refuse
        result=refuse(a.binary,['--strict-order','1','--atomic','1','--thread-mode','2s'],
                      a.cores,out,'--thread-mode 2s is unsupported')
        (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
        return result
    with boot(a.binary,a.port,a.cores,out,**cfg,extra=('--strict-order','1','--databases','1')):
        for cell in CELLS:
            if cell in ('watermark','watermark-ack') and not cfg['atomic']: continue
            if cell=='scan-then-set' and cfg['mode']!='1s': continue
            event_or_ack=cell in ('publish','notify-publish','watermark-ack')
            rows.append(probe(a,out,cell,a.seconds,0,event_or_ack))
            if not event_or_ack and cell!='scan-then-set':
                rows.append(probe(a,out,cell,a.seconds,0,True,waits=True))
        rows.append(run(out,'liveness','strict_order_live.py',['--port',a.port],a.client_cores,240))
        if not a.probes_only: rows+=batteries(a,out,cfg,reserved)
    # Exercise the generic database namespace and the TLS NoBorrow parser in
    # both thread modes. The twenty paper configurations use databases=1.
    if name in ('1s-rl1-ro1-at1-epoll','2s-rl0-ro0-at1-epoll'):
        extra_out=out/'tls-multidb';extra_out.mkdir(exist_ok=True)
        cert=extra_out/'server.crt';key=extra_out/'server.key'
        with (extra_out/'certificate.log').open('w') as log:
            subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes',
                            '-keyout',str(key),'-out',str(cert),'-days','1','-subj','/CN=localhost'],
                           check=True,stdout=log,stderr=subprocess.STDOUT)
        extra=['--strict-order','1','--databases','16','--tls-port',str(a.port+2),
               '--tls-cert-file',str(cert),'--tls-key-file',str(key),'--tls-auth-clients','no']
        reserved.pop(a.port+2).close()
        with boot(a.binary,a.port,a.cores,extra_out,**cfg,extra=extra):
            rows.append(run(extra_out,'liveness','strict_order_live.py',
                            ['--port',a.port,'--tls-port',a.port+2],a.client_cores,240))
    result=dict(configuration=name,strict_order=1,status='FAIL' if any(r['returncode'] for r in rows) else 'PASS',
                partial=a.probes_only,tests=rows)
    (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    return result


def control(a,name):
    out=Path(a.output)/(name+'-control');out.mkdir(parents=True,exist_ok=True);cfg=config(name);rows=[]
    keyed=['set-pair-skewed','get-pair','get-pair-piped','strlen-prefix','mget-pair']
    def seen(cell):
        return any(r['label']==cell and r['returncode']==0 and r['probe'].get('violations',0)>0 for r in rows)
    # Broad PUBLISH now waits for its older ROB prefix. Notification delivery
    # still has a separate strict P rule, but its remaining window depends on
    # owner/broker placement. Re-arm on a fresh boot/hash seed, alternating
    # natural and CPU-directed connects; never count a missed window as a PASS.
    sensitive=False
    for attempt in range(4):
        trial=out/('attempt'+str(attempt+1));trial.mkdir(exist_ok=True)
        cells=(list(keyed) if not any(seen(c) for c in keyed) else [])
        if not seen('notify-publish'): cells += ['notify-publish']
        if cfg['atomic'] and not seen('watermark'): cells += ['watermark']
        with boot(a.binary,a.port,a.cores,trial,**cfg,extra=('--strict-order','0','--databases','1')):
            rows += [probe(a,trial,cell,max(a.seconds,6) if cfg['mode']=='2s' else a.seconds,
                           max(1,a.skew),False,place_connections=bool(attempt % 2)) for cell in cells]
        sensitive=(any(seen(c) for c in keyed) and seen('notify-publish') and
                   (not cfg['atomic'] or seen('watermark')))
        if sensitive or any(r['returncode'] for r in rows): break
    # An inversion in one cell must not hide a crashed or invalid sibling cell.
    # All probes run without --require-zero here, so their nonzero exits are
    # harness/product failures, never the expected relaxed-order observation.
    failed=any(r['returncode'] for r in rows)
    result=dict(configuration=name,strict_order=0,
                status='FAIL' if failed else 'PASS' if sensitive else 'NOT-SENSITIVE',tests=rows)
    (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(dict(configuration=name,status=result['status'])),flush=True)
    return result


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary',required=True);p.add_argument('--output',required=True)
    p.add_argument('--config',choices=CONFIGS,action='append');p.add_argument('--control',action='store_true')
    p.add_argument('--cores',default='0-7');p.add_argument('--client-cores',default='8-15')
    p.add_argument('--port',type=int,default=26000);p.add_argument('--seconds',type=float,default=3)
    p.add_argument('--skew',type=int,default=4);p.add_argument('--probes-only',action='store_true')
    a=p.parse_args();a.output=str(Path(a.output).resolve());Path(a.output).mkdir(parents=True,exist_ok=True)
    assert 1024<=a.port<=65533,'strictorder needs three consecutive leased user ports'
    rows=[]
    for name in a.config or CONFIGS:
        try: rows.append((control if a.control else strict)(a,name))
        except BaseException:
            failure=dict(configuration=name,status='FAIL',exception=traceback.format_exc())
            rows.append(failure);print(json.dumps(failure),flush=True)
    (Path(a.output)/'campaign.json').write_text(json.dumps(rows,indent=2)+'\n')
    return int(any(r['status']!='PASS' for r in rows))


if __name__=='__main__':raise SystemExit(main())
