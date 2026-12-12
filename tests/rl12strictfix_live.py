#!/usr/bin/env python3
"""Strictfix wire checks against a running server. Correctness only, no rates."""
import argparse
import json
import os
import time
import _lib


def check(port, rounds=16):
    tag='strictfix:%d:' % os.getpid()
    def connect(): return _lib.Conn('127.0.0.1', port, timeout=10)
    ctl=connect(); writer=connect(); sub=connect(); tracker=None
    assert ctl.must('CONFIG','GET','strict-order')[1] == b'1'
    key=tag+'key'; channel=tag+'channel'; shard=tag+'shard'
    event=('__keyspace@0__:'+key).encode(); messages=[]; rows=[]
    def pipe(commands):
        writer.raw(b''.join(_lib.encode(*cmd) for cmd in commands))
        result=[writer.read() for _ in commands]
        assert not any(isinstance(x,_lib.RespError) for x in result), result
        return result
    def read_pushes(n):
        result=[sub.read() for _ in range(n)]
        messages.extend(result);return result
    try:
        ctl.must('CONFIG','SET','notify-keyspace-events','K$')
        sub.must('HELLO',3)
        sub.raw(_lib.encode('SUBSCRIBE',event,channel))
        assert sub.read()[0]==b'subscribe';assert sub.read()[0]==b'subscribe'
        assert sub.must('SSUBSCRIBE',shard)[0]==b'ssubscribe'
        for i in range(rounds):
            token=('prefix-%d' % i).encode()
            assert pipe([('SET',key,i),('MULTI',),('PUBLISH',channel,token),('EXEC',)]) == [b'OK',b'OK',b'QUEUED',[1]]
            assert read_pushes(2)==[[b'message',event,b'set'],[b'message',channel.encode(),token]]
            a=('first-%d'%i).encode();b=('second-%d'%i).encode()
            replies=pipe([('MULTI',),('SET',key,i),('PUBLISH',channel,a),('SET',key,i+1),('SPUBLISH',shard,b),('EXEC',)])
            assert replies==[b'OK',b'QUEUED',b'QUEUED',b'QUEUED',b'QUEUED',[b'OK',1,b'OK',1]],replies
            assert read_pushes(4)==[[b'message',event,b'set'],[b'message',channel.encode(),a],
                                    [b'message',event,b'set'],[b'smessage',shard.encode(),b]]
            replies=pipe([('MULTI',),('PUBLISH',channel,a),('SET',key,i),('PUBLISH',channel,b),('EXEC',)])
            assert replies==[b'OK',b'QUEUED',b'QUEUED',b'QUEUED',[1,b'OK',1]],replies
            assert read_pushes(3)==[[b'message',channel.encode(),a],[b'message',event,b'set'],
                                    [b'message',channel.encode(),b]]
        rows.append(dict(case='F4-keyspace-and-EXEC',status='PASS',rounds=rounds,pushes=len(messages)))
        ctl.must('CONFIG','SET','notify-keyspace-events','')
        # Direct, BCAST and redirected tracking all share an observer stream with
        # PUBLISH. Every write must invalidate before its following message.
        for kind in ('direct','bcast','redirect'):
            tracker=sub if kind!='redirect' else connect()
            if kind=='redirect':
                target=sub.must('CLIENT','ID')
                tracker.must('CLIENT','TRACKING','ON','BCAST','PREFIX',tag,'REDIRECT',target)
            elif kind=='bcast': tracker.must('CLIENT','TRACKING','ON','BCAST','PREFIX',tag)
            else: tracker.must('CLIENT','TRACKING','ON')
            for i in range(rounds):
                if kind=='direct': tracker.must('GET',key)
                token=('%s-%d'%(kind,i)).encode()
                replies=pipe([('MULTI',),('SET',key,i),('PUBLISH',channel,token),('EXEC',)])
                assert replies==[b'OK',b'QUEUED',b'QUEUED',[b'OK',1]],replies
                observed=read_pushes(2)
                assert observed==[[b'invalidate',[key.encode()]],[b'message',channel.encode(),token]],observed
            tracker.must('CLIENT','TRACKING','OFF')
            if tracker is not sub: tracker.close()
            tracker=None
            rows.append(dict(case='F4-tracking-'+kind,status='PASS',rounds=rounds))
        # A publisher can itself be the RESP3 tracking/subscribing observer.
        # Child read receipts must enroll before their later write invalidates,
        # and ordinary parent retirement must not replay already sent BCASTs.
        for kind in ('self-bcast','self-read'):
            if kind=='self-bcast': sub.must('CLIENT','TRACKING','ON','BCAST','PREFIX',tag)
            else: sub.must('CLIENT','TRACKING','ON')
            for i in range(rounds):
                token=('%s-%d'%(kind,i)).encode()
                commands=[('MULTI',)]
                if kind=='self-read': commands.append(('GET',key))
                commands += [('SET',key,i),('PUBLISH',channel,token),('EXEC',),('PING',)]
                sub.raw(b''.join(_lib.encode(*cmd) for cmd in commands))
                pushes=[]; replies=[]
                for _ in range(len(commands)+5):
                    value=sub.read()
                    if isinstance(value,list) and value and value[0] in (b'invalidate',b'message'):
                        pushes.append(value)
                    else: replies.append(value)
                    if value==b'PONG': break
                assert replies[-1]==b'PONG',replies
                assert pushes==[[b'invalidate',[key.encode()]],[b'message',channel.encode(),token]],pushes
            sub.must('CLIENT','TRACKING','OFF')
            rows.append(dict(case='F4-tracking-'+kind,status='PASS',rounds=rounds))
        # Exercise normal queued prefixes with both reply and write work. The
        # deterministic unit, not this smoke, proves the held-ack interleaving.
        for i in range(64):
            assert pipe([('PING',),('SET',key,i)])==[b'PONG',b'OK']
        rows.append(dict(case='F2-prefix-live-progress',status='PASS',rounds=64))
        ctl.must('CONFIG','SET','notify-keyspace-events','K$')
        ctl.must('CONFIG','SET','latency-tracking','yes')
        latency=connect()
        try:
            def calls():
                value=_lib.info(ctl,'commandstats')['cmdstat_publish']
                return int(dict(field.split('=',1) for field in value.split(','))['calls'])
            before=calls()
            assert isinstance(latency.must('PUBLISH',channel,'latency'),int)
            histogram=ctl.must('LATENCY','HISTOGRAM','PUBLISH')
            assert b'publish' in histogram and b'calls' in histogram[1], histogram
            after=calls()
            assert after==before+1,(before,after)
        finally: latency.close()
        rows.append(dict(case='F6-latency-and-commandstats',status='PASS'))
        # Real disconnects while a shared IO FIFO has concurrent publishers.
        # The forced cleanup-before-chain witness remains the sanitizer unit.
        publishers=[]
        for i in range(64):
            c=connect();publishers.append(c)
        for i,c in enumerate(publishers):
            c.raw(_lib.encode('PUBLISH',channel,'disconnect-%d'%i));c.close()
        assert ctl.must('PING')==b'PONG'
        rows.append(dict(case='F3-disconnect-live-smoke',status='PASS',clients=64))
    finally:
        if tracker is not None and tracker is not sub: tracker.close()
        sub.close();writer.close();ctl.close()
    return rows


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--port',type=int,required=True)
    p.add_argument('--rounds',type=int,default=16);a=p.parse_args()
    for row in check(a.port,a.rounds): print(json.dumps(row),flush=True)


if __name__=='__main__':main()
