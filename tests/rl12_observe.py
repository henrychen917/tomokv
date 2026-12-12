#!/usr/bin/env python3
"""MONITOR completeness and tracking registration for actual local string/hash reads."""
import argparse
import json
import _lib


def pipe(c,commands):
    c.raw(b''.join(_lib.encode(*cmd) for cmd in commands))
    return [c.read() for _ in commands]


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--port',type=int,required=True);a=p.parse_args()
    def connect():return _lib.Conn('127.0.0.1',a.port,timeout=10)
    c=connect();admin=connect();mon=connect();tracker=connect()
    try:
        admin.must('SET','rl12:monitor:s','string');admin.must('HSET','rl12:monitor:h','f','hash')
        for _ in range(3):c.must('HGET','rl12:monitor:h','f')
        mon.must('MONITOR'); before=_lib.info(admin,'stats')
        clean=[('GET','rl12:monitor:s'),('HGET','rl12:monitor:h','f')]*32
        assert pipe(c,clean)==[b'string',b'hash']*32
        after=_lib.info(admin,'stats')
        delta={k:int(after[k])-int(before[k]) for k in ('read_local_hits','read_local_hash_hits')}
        assert min(delta.values())>0,('NOT-ARMED: monitored reads were not local',delta)
        mixed=[('GET','rl12:monitor:s'),('GETRANGE','rl12:monitor:s',0,-1),
               ('HGET','rl12:monitor:h','f'),('HLEN','rl12:monitor:h')]*32
        wire=b''.join(_lib.encode(*cmd) for cmd in mixed)
        c.raw(wire[:17]);c.raw(wire[17:])
        assert [c.read() for _ in mixed]==[b'string',b'string',b'hash',1]*32
        c.must('ECHO','rl12:monitor:end')
        observed=[]
        for _ in range(1024):
            line=mon.read();assert isinstance(line,bytes),line
            if b'"rl12:monitor:end"' in line:break
            if b'"rl12:monitor:' in line:
                observed.append(line.split(b'] ',1)[1])
        else:raise AssertionError('MONITOR terminator absent')
        expected=[b' '.join(b'"'+str(x).encode()+b'"' for x in cmd) for cmd in clean+mixed]
        assert observed==expected,('MONITOR missing, duplicate or reordered command',observed,expected)
        mon.close()
        tracker.must('HELLO',3);tracker.must('CLIENT','TRACKING','ON')
        counts=dict(local_string=0,local_hash=0,invalidated_string=0,invalidated_hash=0,rounds=0)
        for i in range(16):
            s=f'rl12:track:s:{i}';h=f'rl12:track:h:{i}'
            admin.must('SET',s,'old');admin.must('HSET',h,'f','old')
            for _ in range(3):admin.must('HGET',h,'f')
            before=_lib.info(admin,'stats')
            assert pipe(tracker,[('GET',s),('HGET',h,'f')])==[b'old',b'old']
            after=_lib.info(admin,'stats')
            dh=int(after['read_local_hash_hits'])-int(before['read_local_hash_hits'])
            ds=int(after['read_local_hits'])-int(before['read_local_hits'])-dh
            assert dh>0 and ds>0,('NOT-ARMED: tracked reads not local',ds,dh)
            counts['local_string']+=ds;counts['local_hash']+=dh
            admin.must('SET',s,'new');admin.must('HSET',h,'f','new')
            tracker.send('PING');got=set();pong=False
            # Push placement relative to PONG is intentionally unconstrained.
            for _ in range(16):
                frame=tracker.read()
                if frame==b'PONG':pong=True
                else:
                    assert isinstance(frame,list) and frame[0]==b'invalidate',frame
                    assert frame[1] is not None,'unexpected broad invalidation'
                    got.update(frame[1])
                if pong and {s.encode(),h.encode()} <= got:break
            assert pong and {s.encode(),h.encode()} <= got,('tracked read lost invalidation',got)
            assert pipe(tracker,[('GET',s),('HGET',h,'f')])==[b'new',b'new']
            counts['invalidated_string']+=1;counts['invalidated_hash']+=1;counts['rounds']+=1
        assert min(counts.values())>0,counts
        print(json.dumps(dict(status='PASS',monitor_commands=len(observed),monitor_local=delta,tracking=counts)))
    finally:
        for conn in (c,admin,mon,tracker):conn.close()


if __name__=='__main__':main()
