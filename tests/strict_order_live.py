#!/usr/bin/env python3
"""Bounded strict-order progress checks against an already running server.

No throughput measurements. The blocked-frame check measures only whether the IO
keeps revisiting an unchanged frame, with a real blocking command as its witness.
"""
import argparse
from contextlib import closing
import json
import os
import select
from pathlib import Path
import socket
import ssl
import threading
import time
import _lib
from strict3gate_live import Witnesses, task_ticks, task_deltas


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--port',type=int,required=True)
    p.add_argument('--tls-port',type=int)
    p.add_argument('--case',action='append')
    a=p.parse_args(); tag=f'solive:{os.getpid()}'
    def conn(): return _lib.Conn('127.0.0.1',a.port,timeout=15)
    ctl=conn(); c=conn(); rows=[]
    assert ctl.must('CONFIG','GET','strict-order')[1]==b'1','requires strict-order 1'
    def run(name, fn):
        if a.case and name not in a.case: return
        start=time.monotonic()
        try:
            detail=fn() or {}; row=dict(case=name,status='PASS',seconds=round(time.monotonic()-start,3),**detail)
        except Exception as e:
            row=dict(case=name,status='FAIL',error=repr(e))
        rows.append(row); print(json.dumps(row),flush=True)
    def pipe(client, commands):
        client.raw(b''.join(_lib.encode(*x) for x in commands)); return [client.read() for _ in commands]
    def counters():
        return {k:int(v) for k,v in _lib.info(ctl,'server').items() if k.startswith('strict_') and v.lstrip('-').isdigit()}
    iop='strict_gate_checks' in counters()
    # The earlier parser counted unfinished frames. Current strict execution
    # parks at the executor gate, where an actual park has its own counter.
    progress='strict_gate_parks' if iop else 'strict_order_waits_unfinished'
    def cpu_ticks(pid):
        # /proc comm may contain spaces; utime/stime follow the closing parenthesis.
        data=Path(f'/proc/{pid}/stat').read_text().rsplit(')',1)[1].split()
        return int(data[11])+int(data[12])
    def pipeline():
        commands=[]
        for i in range(200): commands += [('SET',f'{tag}:p:{i}',i),('GET',f'{tag}:p:{i}')]
        expected=[x for i in range(200) for x in (b'OK',str(i).encode())]
        assert pipe(c,commands)==expected
        packet=_lib.encode('GET',f'{tag}:p:199')+_lib.encode('PING')
        for byte in packet: c.raw(bytes([byte]))
        assert [c.read(),c.read()]==[b'199',b'PONG']
        return dict(frames=402,byte_split=True)
    run('deep-and-split-frames',pipeline)
    def slow_owner():
        key=tag+':large'
        for _ in range(200): ctl.must('RPUSH',key,*([b'x']*1000))
        before=counters(); c.raw(_lib.encode('LRANGE',key,0,-1)+b''.join(_lib.encode('GET',tag+':absent') for _ in range(1000)))
        assert len(c.read())==200000
        assert all(c.read() is None for _ in range(1000))
        delta=counters()[progress]-before[progress]
        assert 0<=delta<64000 and (iop or delta>0),('completion-driven waits',delta)
        ctl.must('DEL',key)
        return dict(commands=1001, **{progress: delta})
    run('slow-owner-then-1000-reads',slow_owner)
    def no_spin():
        key=tag+':park'; ctl.must('DEL',key)
        with closing(conn()) as victim:
            pid=int(_lib.info(ctl,'server')['process_id']); before=counters()
            tasks=task_ticks(pid); ticks=cpu_ticks(pid)
            start=time.monotonic()
            victim.raw(_lib.encode('BLPOP',key,0)+_lib.encode('PING'))
            try:
                time.sleep(.3)
                elapsed=time.monotonic()-start; cpu=(cpu_ticks(pid)-ticks)/os.sysconf('SC_CLK_TCK')
                after=counters(); waits=after[progress]-before[progress]
                assert int(_lib.info(ctl,'clients')['blocked_clients'])>=1, 'NOT-ARMED: blocking owner never parked'
                # Blocking barriers can suppress parser entry entirely; the preceding
                # slow-owner row separately requires the S counter to fire.
                assert waits<=16,('IO repeatedly parsed a blocked frame',waits)
                assert cpu<elapsed*.6+.04,('waiting IO consumed a busy CPU',cpu,elapsed,task_deltas(pid,tasks))
            finally:
                ctl.must('LPUSH',key,'wake')
            assert victim.read()==[key.encode(),b'wake']; assert victim.read()==b'PONG'
        return dict(wait_seconds=round(elapsed,3),cpu_seconds=cpu, **{progress: waits})
    run('waiting-frame-does-not-spin',no_spin)
    def unfinished_no_spin():
        if iop:
            witness=Witnesses(a.port,int(_lib.info(ctl,'server')['process_id']))
            witness.ids={}
            try:
                witness.m_and_idle()
                return dict(iop_replacement=witness.rows)
            finally:
                for connection in witness.connections:connection.close()
        from iowake import io_thread
        # With client balancing disabled, all accepts may stay on one IO.
        # Choose that real victim first, then arm two different remote owners;
        # hunting another accepting IO after choosing keys can never succeed.
        victim=conn(); tid=io_thread(victim)
        topo=_lib.topology(ctl); keys={}
        for i in range(4096):
            key=f'{tag}:held:{i}'; owner=topo.shard_owner[_lib.shard_of(ctl,key)]
            if owner==tid: continue
            keys.setdefault(owner,key)
            if len(keys)==2: break
        if len(keys)!=2:
            victim.close()
            raise AssertionError('NOT-ARMED: need two owners away from victim IO')
        old=ctl.must('CONFIG','GET','atomic')[1]
        def cpu(): return next(t.cpu_ns for t in _lib.lbsignals(ctl).threads if t.tid==tid)
        try:
            ctl.must('CONFIG','SET','atomic',1)
            ctl.must('DEBUG','ATOMIC-COMMIT-HOLD',1); before=counters()
            pair=list(keys.values())
            victim.raw(_lib.encode('MSET',pair[0],'a',pair[1],'b')+_lib.encode('GET',pair[0]))
            deadline=time.monotonic()+5
            while counters()['strict_order_waits_unfinished']==before['strict_order_waits_unfinished']:
                assert time.monotonic()<deadline,'NOT-ARMED: unfinished frame never waited'
                time.sleep(.005)
            assert not select.select([victim.sock],[],[],0)[0],'held command replied'
            armed=counters(); start_cpu=cpu(); start=time.monotonic(); time.sleep(.3)
            elapsed=time.monotonic()-start; used=(cpu()-start_cpu)/1e9
            waits=counters()['strict_order_waits_unfinished']-armed['strict_order_waits_unfinished']
            # io_uring timeout CQEs legitimately revisit an active connection.
            # The CPU clock distinguishes those bounded timer wakes from a
            # runnable parser spinning on the unfinished frame. The forced
            # hold and counter witness above are required on every attempt.
            assert used<elapsed*.25,('waiting IO spins',tid,used,elapsed,waits)
            ctl.must('DEBUG','ATOMIC-COMMIT-HOLD',0)
            assert [victim.read(),victim.read()]==[b'OK',b'a']
            return dict(io_thread=tid,cpu_seconds=used,wait_seconds=elapsed,extra_waits=waits)
        finally:
            ctl.must('DEBUG','ATOMIC-COMMIT-HOLD',0)
            victim.close(); ctl.must('CONFIG','SET','atomic',old)
    run('unfinished-frame-io-does-not-spin',unfinished_no_spin)
    def kill_quit():
        victim=conn(); identity=victim.must('CLIENT','ID'); key=tag+':kill'
        victim.raw(_lib.encode('BLPOP',key,0)+_lib.encode('SET',tag+':killed-tail',1))
        assert ctl.must('CLIENT','KILL','ID',identity)==1
        try: assert victim.file.read(1)==b''
        except (ConnectionResetError,EOFError): pass
        victim.close(); assert ctl.must('GET',tag+':killed-tail') is None
        victim=conn(); key=tag+':quit'
        victim.raw(_lib.encode('BLPOP',key,0)+_lib.encode('QUIT')+_lib.encode('SET',tag+':quit-tail',1))
        ctl.must('LPUSH',key,'wake')
        assert victim.read()==[key.encode(),b'wake']; assert victim.read()==b'OK'
        assert victim.file.read(1)==b''; victim.close()
        assert ctl.must('GET',tag+':quit-tail') is None
    run('kill-and-quit-while-waiting',kill_quit)
    def transaction():
        key=tag+':watch'
        replies=pipe(c,[('SET',key,'v'),('WATCH',key),('MULTI',),('GET',key),('EXEC',)])
        assert replies==[b'OK',b'OK',b'OK',b'QUEUED',[b'v']],replies
        key=tag+':block'; ctl.must('DEL',key)
        c.raw(_lib.encode('STRLEN',tag+':watch')+_lib.encode('BLPOP',key,1)+_lib.encode('GET',tag+':watch'))
        ctl.must('LPUSH',key,'released')
        assert [c.read(),c.read(),c.read()]==[1,[key.encode(),b'released'],b'v']
    run('watch-exec-and-blocking',transaction)
    def subscriptions():
        sub=conn()
        result=pipe(sub,[('SUBSCRIBE',tag+':channel'),('RESET',),('PING',)])
        assert result==[[b'subscribe',(tag+':channel').encode(),1],b'RESET',b'PONG'],result
        sub.close()
    run('subscribe-reset',subscriptions)
    def databases():
        count=int(ctl.must('CONFIG','GET','databases')[1]); key=tag+':move'
        if count>1:
            assert pipe(c,[('SELECT',0),('SET',key,'v'),('MOVE',key,1),('SELECT',1),('GET',key),('SELECT',0),('GET',key)])==[b'OK',b'OK',1,b'OK',b'v',b'OK',None]
        else:
            result=pipe(c,[('SELECT',0),('SET',key,'v'),('MOVE',key,1),('GET',key)])
            assert result[:2]==[b'OK',b'OK'] and isinstance(result[2],_lib.RespError) and result[3]==b'v',result
        return dict(databases=count)
    run('select-and-move',databases)
    def tracking_monitor():
        tracker=conn(); tracker.must('HELLO',3); tracker.must('CLIENT','TRACKING','ON','BCAST')
        key=tag+':tracked'; ctl.must('SET',key,'v')
        message=tracker.read(); assert message[0]==b'invalidate' and key.encode() in message[1],message
        tracker.must('CLIENT','TRACKING','OFF'); tracker.close()
        mon=conn(); mon.must('MONITOR')
        keys=[tag+':monitor:'+str(i) for i in range(3)]
        assert pipe(c,[('SET',key,i) for i,key in enumerate(keys)])==[b'OK']*3
        lines=[]
        for _ in range(12):
            line=mon.read()
            if isinstance(line,bytes) and any(key.encode() in line for key in keys): lines.append(line)
            if len(lines)==3: break
        assert len(lines)==3 and all(key.encode() in line for key,line in zip(keys,lines)),lines
        mon.close()
    run('tracking-and-monitor',tracking_monitor)
    def pause_latency():
        ctl.must('CLIENT','PAUSE',50,'WRITE')
        assert pipe(c,[('SET',tag+':pause','v'),('GET',tag+':pause')])==[b'OK',b'v']
        previous=ctl.must('CONFIG','GET','latency-tracking')[1]
        try:
            ctl.must('CONFIG','SET','latency-tracking','yes')
            assert pipe(c,[('GET',tag+':pause')]*200)==[b'v']*200
        finally: ctl.must('CONFIG','SET','latency-tracking',previous)
    run('pause-and-latency-tracking',pause_latency)
    def snapshot():
        # Real snapshot production and younger writes on two distinct shards.
        topo=_lib.topology(ctl); keys=[]; first_owner=None; first_shard=None
        for i in range(4096):
            key=f'{tag}:snapshot:{i}'; shard=_lib.shard_of(ctl,key); owner=topo.shard_owner[shard]
            if first_owner is None: first_owner=owner; first_shard=shard; keys.append(key)
            elif owner==first_owner and shard!=first_shard: keys.append(key); break
        assert len(keys)==2,'cannot arm two shards on one owner'
        for i in range(0,4000,100):
            assert pipe(ctl,[('SET',f'{tag}:save:{j}','x'*256) for j in range(i,i+100)])==[b'OK']*100
        ctl.must('BGSAVE')
        commands=[x for i in range(100) for key in keys for x in [('SET',key,i),('GET',key)]]
        expected=[x for i in range(100) for key in keys for x in [b'OK',str(i).encode()]]
        assert pipe(c,commands)==expected
        deadline=time.monotonic()+10
        while _lib.info(ctl,'persistence').get('rdb_bgsave_in_progress')=='1':
            assert time.monotonic()<deadline,'BGSAVE stuck'; time.sleep(.01)
        assert _lib.info(ctl,'persistence').get('rdb_last_bgsave_status')=='ok'
    run('bgsave-two-shards-one-owner',snapshot)
    def busy_script():
        old=ctl.must('CONFIG','GET','busy-reply-threshold')[1]
        ctl.must('CONFIG','SET','busy-reply-threshold',1)
        own=conn(); other=conn(); key=tag+':script'; ctl.must('SET',key,'ready')
        body="local n=0 for i=1,100000000 do n=n+i end return redis.call('GET',KEYS[1])"
        replies=[]; failures=[]
        def receive():
            try: replies.extend([own.read(),own.read()])
            except Exception as e: failures.append(repr(e))
        try:
            own.raw(_lib.encode('EVAL',body,1,key)+_lib.encode('GET',key))
            t=threading.Thread(target=receive); t.start(); busy=False; deadline=time.monotonic()+10
            while t.is_alive() and time.monotonic()<deadline:
                response=other.cmd('PING')
                busy |= isinstance(response,_lib.RespError) and b'BUSY' in response.message
            t.join(timeout=10); assert not t.is_alive() and not failures,(replies,failures)
            assert busy,'NOT-ARMED: script busy window never opened'
            assert replies==[b'ready',b'ready'],('own younger frame answered BUSY',replies)
            return dict(other_client_busy=True,own_replies=2)
        finally:
            ctl.must('CONFIG','SET','busy-reply-threshold',old); own.close(); other.close()
    run('busy-script-own-connection',busy_script)
    if a.tls_port:
        def tls():
            context=ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT); context.check_hostname=False; context.verify_mode=ssl.CERT_NONE
            sock=context.wrap_socket(socket.create_connection(('127.0.0.1',a.tls_port),timeout=15),server_hostname='localhost')
            client=object.__new__(_lib.Conn); client.host='127.0.0.1'; client.port=a.tls_port
            client.sock=sock; client.file=sock.makefile('rb'); client._read_deadline=None
            try:
                commands=[x for i in range(200) for x in [('SET',tag+':tls',i),('GET',tag+':tls')]]
                assert pipe(client,commands)==[x for i in range(200) for x in [b'OK',str(i).encode()]]
            finally: client.close()
        run('tls-no-borrow',tls)
    c.close(); ctl.close()
    assert rows, 'no liveness case selected'
    return int(any(r['status']!='PASS' for r in rows))


if __name__=='__main__': raise SystemExit(main())
