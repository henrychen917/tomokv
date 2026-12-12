#!/usr/bin/env python3
"""Functional receipts only: one owned loopback server, finite smokes, exact bytes.
No rates are compared. Never invokes the gate. Outputs and default server data
live under build/; --data-dir can select another directory inside this worktree.
"""
import argparse
import contextlib
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import threading
import time
from busyrecv import Conn, RespError, frame, info, require, free_port

ROOT = Path(__file__).resolve().parents[1]
MEMTIER = '/home/user/Projects/cx-benchint/tools/memtier/bin/memtier_benchmark'
ARMS = {'default': [], 'off': ['--uring-recv-ring', '0', '--pass-requests', '0'],
        'ring64': ['--uring-recv-ring', '64', '--pass-requests', '0'],
        'ringauto': ['--uring-recv-ring', '-1', '--pass-requests', '0'],
        'pass256': ['--uring-recv-ring', '0', '--pass-requests', '256'],
        'passauto': ['--uring-recv-ring', '0', '--pass-requests', '-1'],
        'auto': ['--uring-recv-ring', '-1', '--pass-requests', '-1']}

class Server:
    def __init__(self, args, mode, arm, pressure=False):
        self.port = args.port
        self.client_cores = getattr(args, 'client_cores', None) or '64-111'  # memtier CPUs (recvstall)
        label = mode + '-' + arm + ('-pressure' if pressure else '')
        self.out = args.output / label
        self.out.mkdir(parents=True, exist_ok=False)
        data_root = getattr(args, 'data_dir', None)
        data = data_root / label if data_root else self.out / 'data'
        data.mkdir(parents=True, exist_ok=False)
        free_port(self.port)
        # --cores / --pressure-cores (recvstall): default to the original fixed CPUs.
        cores = ((getattr(args, 'pressure_cores', None) or ('0-1' if mode == '1s' else '0-3')) if pressure
                 else (getattr(args, 'cores', None) or '0-7'))
        argv = ['taskset', '-c', cores, str(args.binary), '--bind', '127.0.0.1',
                '--port', str(self.port), '--save', '', '--appendonly', 'no',
                '--protected-mode', 'no', '--dir', str(data), '--thread-mode', mode,
                '--shards', '16', '--enable-debug-command', 'yes', '--net-io', 'uring']
        if mode == '2s': argv += ['--ratio', '2:2' if pressure else '6:2']
        argv += ARMS[arm] + getattr(args, 'extra', [])
        self.settings = dict.fromkeys(('uring-recv-ring', 'pass-requests'), -1)
        for index, option in enumerate(argv[:-1]):
            if option.startswith('--') and option[2:] in self.settings:
                self.settings[option[2:]] = int(argv[index + 1])
        self.log = (self.out / 'server.log').open('w')
        (self.out / 'argv.json').write_text(json.dumps(argv))
        self.process = subprocess.Popen(argv, stdout=self.log, stderr=subprocess.STDOUT,
                                        env={**os.environ, 'LC_ALL': 'C'})
        (self.out / 'server.pid').write_text(str(self.process.pid))
    def __enter__(self):
        try:
            deadline = time.monotonic() + 30
            while True:
                require(self.process.poll() is None, 'server exited at boot')
                try:
                    with Conn(self.port, .5) as c:
                        require(c.call('PING') == b'PONG', 'boot ping')
                    break
                except (OSError, EOFError):
                    require(time.monotonic() < deadline, 'boot timeout')
                    time.sleep(.05)
            snapshot = info(self.port)
            require(snapshot['net_io'] == 'uring', 'unexpected fallback')
            with Conn(self.port, 5) as c:
                for knob, value in self.settings.items():
                    require(c.call('CONFIG', 'GET', knob) == [knob.encode(), str(value).encode()],
                            ('CONFIG GET setting differs', knob, value))
            rings = metrics(snapshot, 'recv_ring_thread_')
            passes = metrics(snapshot, 'pass_requests_thread_')
            require(bool(rings) == bool(self.settings['uring-recv-ring']), 'receive policy presence')
            require(bool(passes) == bool(self.settings['pass-requests']), 'pass policy presence')
            require(int(snapshot['net_io_recv_multishot_threads']) > 0, 'multishot never enabled')
            require(int(snapshot['net_io_recv_adaptive_threads']) ==
                    (0 if self.settings['uring-recv-ring'] else int(snapshot['net_io_recv_multishot_threads'])),
                    'legacy switching selection')
            (self.out / 'boot-info.json').write_text(json.dumps(snapshot, indent=2))
            return self
        except BaseException:
            self.__exit__(None, None, None)
            raise
    def __exit__(self, *_):
        if self.process.poll() is None:
            try:
                with Conn(self.port, 2) as c: c.call('SHUTDOWN', 'NOSAVE')
            except (OSError, EOFError): pass
            try: self.process.wait(timeout=15)
            except subprocess.TimeoutExpired:
                self.process.terminate()
                try: self.process.wait(timeout=5)
                except subprocess.TimeoutExpired: self.process.kill(); self.process.wait()
        self.log.close()
        free_port(self.port)
        require(self.process.returncode == 0, 'unclean server exit')


def smoke(server):
    results = []
    with Conn(server.port, 30) as c:
        for start in range(1, 10001, 128):
            keys = range(start, min(start+128, 10001))
            c.sock.sendall(b''.join(frame('SET', 'adapt1:'+str(k), b'v'*256) for k in keys))
            for _ in keys: require(c.read() == b'OK', 'seed')
    for pipeline in (1, 32):
        for ratio in ('0:1', '1:0'):
            label = 'p%d-%s' % (pipeline, 'get' if ratio == '0:1' else 'set')
            argv = ['taskset', '-c', server.client_cores, MEMTIER, '--server', '127.0.0.1', '--port', str(server.port),
                    '--threads', '4', '--clients', '32', '--distinct-client-seed', '--test-time', '10',
                    '--pipeline', str(pipeline), '--ratio', ratio, '--data-size', '256',
                    '--key-prefix', 'adapt1:', '--key-minimum', '1', '--key-maximum', '10000', '--hide-histogram']
            before = info(server.port)
            log = server.out / (label+'.log')
            with log.open('w') as output:
                proc = subprocess.Popen(argv, stdout=output, stderr=subprocess.STDOUT, env={**os.environ, 'LC_ALL':'C'})
                (server.out/(label+'.pid')).write_text(str(proc.pid))
                try: proc.wait(timeout=45)
                finally:
                    if proc.poll() is None: proc.terminate(); proc.wait(timeout=5)
            text = log.read_text()
            bad = [line for line in text.splitlines() if re.search(r'\b(error|errors|failed)\b', line, re.I)]
            require(proc.returncode == 0 and not bad and 'Totals' in text, (label, bad, text[-500:]))
            after = info(server.port)
            require(int(after['total_error_replies']) == int(before['total_error_replies']), 'server errors in smoke')
            if ratio == '0:1': require(int(after['keyspace_misses']) == int(before['keyspace_misses']), 'GET misses')
            results.append(dict(cell=label, status='PASS', errors=0, seconds=10, connections=128))
            print(server.out.name, label, 'PASS', flush=True)
    return results


def integrity(server):
    pairs = 0
    for size in (100, 4096, 65536):
        for chunked in (False, True):
            with Conn(server.port, 30) as c:
                values = [(hashlib.sha256(str(i).encode()).digest()*((size+31)//32))[:size] for i in range(96)]
                payload = b''.join(frame('SET', 'integrity', v)+frame('GET', 'integrity') for v in values)
                errors=[]
                def write():
                    try:
                        if not chunked: c.sock.sendall(payload)
                        else:
                            at=0; sizes=(1,7,509,4093,6553); step=0
                            while at<len(payload):
                                n=sizes[step % len(sizes)]; c.sock.sendall(payload[at:at+n]); at+=n; step+=1
                    except BaseException as e: errors.append(repr(e))
                t=threading.Thread(target=write); t.start()
                try:
                    for v in values:
                        require(c.read()==b'OK' and c.read()==v, ('byte mismatch', size, chunked)); pairs+=1
                finally:
                    if t.is_alive(): c.sock.shutdown(socket.SHUT_RDWR)
                    t.join(5)
                require(not t.is_alive() and not errors, ('writer failure', errors))
    with Conn(server.port, 30) as c:
        c.sock.sendall(frame('MULTI')+b''.join(frame('SET', 'tx:'+str(i), str(i)) for i in range(80))+frame('EXEC')+frame('GET','tx:79'))
        require(c.read()==b'OK', 'MULTI')
        for _ in range(80): require(c.read()==b'QUEUED', 'queued')
        require(c.read()==[b'OK']*80 and c.read()==b'79', 'EXEC order')
        require(c.call('EVAL', "return redis.call('GET', KEYS[1])", 1, 'tx:79')==b'79', 'script')
        for knob in ('uring-recv-ring','pass-requests'):
            require(c.call('CONFIG','GET',knob)==[knob.encode(),str(server.settings[knob]).encode()], 'config get')
            try: c.call('CONFIG','SET',knob,0)
            except RespError as e: require('immutable' in str(e), str(e))
            else: raise AssertionError('boot-only knob changed live')
    with Conn(server.port,30) as a, Conn(server.port,30) as b:
        a.send('BLPOP','adapt1:block',5)
        require(b.call('LPUSH','adapt1:block','ready')==1, 'blocking producer')
        require(a.read()==[b'adapt1:block',b'ready'], 'blocking reply')
        a.send('SUBSCRIBE','adapt1:channel'); require(a.read()==[b'subscribe',b'adapt1:channel',1], 'subscribe')
        require(b.call('PUBLISH','adapt1:channel','hello')==1, 'publish')
        require(a.read()==[b'message',b'adapt1:channel',b'hello'], 'pubsub')
    for _ in range(16):
        c=Conn(server.port,10)
        c.sock.sendall(frame('ECHO',b'x'*65536)*4)
        c.sock.setsockopt(socket.SOL_SOCKET,socket.SO_LINGER,struct.pack('ii',1,0)); c.close()
    with Conn(server.port,30) as admin:
        for _ in range(4):
            c=Conn(server.port,30); cid=c.call('CLIENT','ID'); started=threading.Event(); failed=[]
            c.sock.setsockopt(socket.SOL_SOCKET,socket.SO_SNDBUF,4096)
            c.sock.setsockopt(socket.SOL_SOCKET,socket.SO_RCVBUF,4096)
            # bugs9: the kill must land while this pipeline is still being sent. The old check
            # slept 20 ms and required the 8 MiB writer to still be blocked; under concurrent
            # load the sleep overran while the server drained the whole flood, a timing flake on
            # every image. Now the flood (64 KiB ECHO frames, up to 64 MiB) runs until the kill,
            # the kill waits for >= 4 frames to have left the client, and the writer must still
            # be mid-pipeline when the kill is sent and must end by the kill, never by finishing.
            chunk=frame('ECHO',b'k'*65536); sent=[0]; finished=[False]
            def flood():
                started.set()
                try:
                    for _ in range(1024):
                        c.sock.sendall(chunk); sent[0]+=1
                    finished[0]=True
                except OSError as e: failed.append(str(e))
            t=threading.Thread(target=flood); t.start(); started.wait()
            deadline=time.monotonic()+10
            while sent[0]<4 and t.is_alive() and time.monotonic()<deadline: time.sleep(.001)
            require(t.is_alive() and not finished[0] and not failed and sent[0]>=4,
                    ('kill window never opened', sent[0], finished[0], failed))
            require(admin.call('CLIENT','KILL','ID',cid)==1, 'kill selected client')
            # The writer is mid-send, so the kill's reset can disconnect the socket first (ENOTCONN).
            try: c.sock.shutdown(socket.SHUT_RDWR)
            except OSError: pass
            t.join(5); c.close()
            require(not t.is_alive(), 'killed writer survived')
            require(not finished[0], ('flood completed before the kill', sent[0]))
    return dict(status='PASS', exact_pairs=pairs, resets=16, killed_pipelines=4,
                multi_exec=True, blocking=True, pubsub=True, scripts=True, boot_only_config=True)


def metrics(snapshot, prefix):
    return [dict((k,int(v)) for k,v in (item.split('=') for item in value.split(',')))
            for name,value in snapshot.items() if name.startswith(prefix)]


def pressure(server, arm):
    with contextlib.ExitStack() as stack:
        clients=[stack.enter_context(Conn(server.port,30)) for _ in range(512)]
        for c in clients: require(c.call('PING')==b'PONG','pressure ready')
        pauser=stack.enter_context(Conn(server.port,30))
        end=time.monotonic()+10; rounds=0
        while time.monotonic()<end:
            # Queue a bounded burst while all IO workers are parked. Serial Python
            # sends alone can let a fast receiver recycle every buffer without pressure.
            pauser.send('DEBUG','SLEEP','0.15')
            time.sleep(.025)
            for c in clients: c.sock.sendall(frame('PING')*2048)
            require(pauser.read()==b'OK','pressure pause completed')
            for c in clients:
                for _ in range(2048): require(c.read()==b'PONG','pressure pipeline')
            rounds+=1; snap=info(server.port)
            rings=metrics(snap,'recv_ring_thread_'); passes=metrics(snap,'pass_requests_thread_')
            growth = arm not in ('ringauto','auto','default') or any(s['grows'] for s in rings)
            cap = arm not in ('pass256','passauto','auto','default') or any(s['capped'] for s in passes)
            engaged = arm not in ('passauto','auto','default') or any(s['engages'] for s in passes)
            if growth and cap and engaged: break
        require(growth and cap and engaged, ('mechanism never fired',rounds,rings,passes))
    deadline=time.monotonic()+10
    while True:
        after=info(server.port); rings=metrics(after,'recv_ring_thread_'); passes=metrics(after,'pass_requests_thread_')
        shrunk=arm not in ('ringauto','auto','default') or (any(s['grows'] for s in rings) and
            all(s['size']==64 and s['grows']==s['shrinks'] and s['retired']>=2*s['grows'] for s in rings))
        disengaged=arm not in ('passauto','auto','default') or (any(s['disengages'] for s in passes) and
            all(not s['active'] and s['owned_bytes']==0 for s in passes))
        if shrunk and disengaged: break
        require(time.monotonic()<deadline,('mechanism did not return to small-load state',rings,passes))
        time.sleep(.03)
    if arm=='pass256': require(max(s['peak'] for s in passes)<=256,'fixed budget exceeded')
    (server.out/'pressure-fired.json').write_text(json.dumps(snap,indent=2))
    (server.out/'pressure-idle.json').write_text(json.dumps(after,indent=2))
    return dict(status='PASS',rounds=rounds,rings=rings,passes=passes)


def migration(server):
    with contextlib.ExitStack() as stack:
        clients=[stack.enter_context(Conn(server.port,30)) for _ in range(48)]
        moved=0; attempts=[]
        for attempt in range(6):
            owners={}
            for c in clients: owners.setdefault(c.call('DEBUG','IO-THREAD'),[]).append(c)
            source,peers=max(owners.items(),key=lambda kv:len(kv[1]))
            dest_id,dests=next((k,v) for k,v in owners.items() if k!=source)
            selected,waker=peers[:2]; dest=dests[0]; cid=selected.call('CLIENT','ID')
            require(selected.call('SET','move',b'before')==b'OK','pre-move value')
            time.sleep(.02)
            # DEBUG's destination may itself be inside the executor-pointer grace
            # scope sampled by the first request. Re-arm without touching selected:
            # changing its dispatch ID would recapture that scope on every retry.
            for retry in range(4 if attempt%2==0 else 1):
                before=int(info(server.port)['tomokv_clientlb_moves'])
                deadline=time.monotonic()+20
                while True:
                    try:
                        dest.sock.sendall(frame('DEBUG','CLIENT-LB',cid)+frame('DEBUG','IO-THREAD'))
                        try: reply=dest.read()
                        except RespError as e:
                            dest.read()
                            raise e
                        require(reply==b'OK','move request'); dest_id=dest.read(); break
                    except RespError as e:
                        require('no owner observation' in str(e) and time.monotonic()<deadline,str(e)); time.sleep(.02)
                waker.call('PING')
                if attempt%2: selected.sock.sendall(frame('ECHO',b'race')*32)
                deadline=time.monotonic()+.5
                while int(info(server.port)['tomokv_clientlb_moves'])==before and time.monotonic()<deadline:
                    # GET also advances an executor while another client owns the input race.
                    waker.call('GET','move'); time.sleep(.01)
                after=info(server.port)
                attempts.append(dict(client=cid,source=source,destination=dest_id,retry=retry,
                    counters={k:v for k,v in after.items() if k.startswith(('tomokv_clientlb','tomokv_lbstall'))}))
                (server.out/'migration-attempts.json').write_text(json.dumps(attempts,indent=2))
                if int(after['tomokv_clientlb_moves'])>before: break
            if attempt%2:
                for _ in range(32): require(selected.read()==b'race','migration racing input')
            now=selected.call('DEBUG','IO-THREAD'); moved+=int(now==dest_id)
            attempts[-1]['selected_after']=now
            (server.out/'migration-attempts.json').write_text(json.dumps(attempts,indent=2))
            require(selected.call('GET','move')==b'before','moved value')
            require(selected.call('SET','move',b'm'*65536)==b'OK','post-move large SET')
            require(selected.call('GET','move')==b'm'*65536,'post-move large GET')
            selected.sock.sendall(frame('ECHO',b'after')*64)
            for _ in range(64): require(selected.read()==b'after','post-move pipeline')
        require(moved>0,'no selected connection migrated')
        return dict(status='PASS',selected_moves=moved,requests=len(attempts))


def main():
    p=argparse.ArgumentParser(); p.add_argument('--binary',type=Path,required=True); p.add_argument('--output',type=Path,required=True)
    p.add_argument('--data-dir',type=Path,help='optional server data directory inside this worktree')
    p.add_argument('--port',type=int,default=24101); p.add_argument('--arms',nargs='+',choices=ARMS,default=list(ARMS))
    p.add_argument('--modes',nargs='+',choices=['1s','2s'],default=['1s','2s'])
    p.add_argument('--cores',default='0-7'); p.add_argument('--pressure-cores',default=None)
    p.add_argument('--client-cores',default='64-111')
    p.add_argument('--extra', nargs=argparse.REMAINDER, default=[])
    p.add_argument('--phase',choices=['all','smoke','integrity','pressure','migration'],default='all'); args=p.parse_args()
    args.binary=args.binary.resolve(); args.output=args.output.resolve()
    if args.data_dir:
        args.data_dir=args.data_dir.resolve()
        require(args.data_dir.is_relative_to(ROOT),'server data outside worktree')
    require(args.binary.is_relative_to(ROOT) and args.output.is_relative_to(ROOT/'build'),'paths outside worktree')
    require(1024<=args.port<65536,'invalid port'); args.output.mkdir(parents=True,exist_ok=True)
    summary=[]
    for mode in args.modes:
        for arm in args.arms:
            row=dict(mode=mode,arm=arm); summary.append(row)
            try:
                if args.phase!='pressure':
                    with Server(args,mode,arm) as server:
                        if args.phase in ('all','smoke'): row['smokes']=smoke(server)
                        if args.phase in ('all','integrity'): row['integrity']=integrity(server)
                        if mode=='2s' and args.phase in ('all','migration'): row['migration']=migration(server)
                        snapshot=info(server.port); (server.out/'info.json').write_text(json.dumps(snapshot,indent=2))
                        row['rings']=metrics(snapshot,'recv_ring_thread_'); row['passes']=metrics(snapshot,'pass_requests_thread_')
                if args.phase in ('all','pressure') and arm!='off':
                    with Server(args,mode,arm,pressure=True) as server: row['pressure']=pressure(server,arm)
                row['status']='PASS'; print(mode,arm,'PASS',flush=True)
            except BaseException as e: row.update(status='FAIL',error=repr(e)); raise
            finally: (args.output/'summary.json').write_text(json.dumps(summary,indent=2)+'\n')
if __name__=='__main__': main()
