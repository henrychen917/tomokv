#!/usr/bin/env python3
"""SELECT, MOVE and SWAPDB with identical raw names and prewarmed hash views."""
import argparse
import json
import _lib
from rl12_observe import pipe


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--port',type=int,required=True);a=p.parse_args()
    c=_lib.Conn('127.0.0.1',a.port);admin=_lib.Conn('127.0.0.1',a.port)
    counts=dict(select=0,swap=0,move=0,conflict=0)
    try:
        assert c.must('CONFIG','GET','databases')==[b'databases',b'16']
        before=_lib.info(admin,'stats')
        for n in range(32):
            values=[f'db0:{n}'.encode(),f'db1:{n}'.encode()]
            admin.must('FLUSHALL')
            for db in (0,1):
                c.must('SELECT',db);c.must('SET','rl12:s',values[db]);c.must('HSET','rl12:h','f',values[db])
                for _ in range(4):assert c.must('HGET','rl12:h','f')==values[db]
            commands=[];expected=[]
            for db in (0,1,0,1,0):
                commands += [('SELECT',db),('GET','rl12:s'),('HGET','rl12:h','f')]
                expected += [b'OK',values[db],values[db]]
            assert pipe(c,commands)==expected,'SELECT mixed hash/string namespaces'
            counts['select']+=5
            assert pipe(c,[('HGET','rl12:h','f'),('GET','rl12:s'),('SWAPDB',0,1),
                           ('HGET','rl12:h','f'),('GET','rl12:s')])==[
                               values[0],values[0],b'OK',values[1],values[1]],'SWAPDB view stayed with old logical DB'
            counts['swap']+=1
            assert c.must('MOVE','rl12:h',1)==0,'MOVE overwrote a destination hash';counts['conflict']+=1
            admin.must('SELECT',1);assert admin.must('DEL','rl12:h')==1
            assert pipe(c,[('HGET','rl12:h','f'),('MOVE','rl12:h',1),('HGET','rl12:h','f'),
                           ('SELECT',1),('HGET','rl12:h','f'),('GET','rl12:s')])==[
                               values[1],1,None,b'OK',values[1],values[0]],'MOVE exposed a stale hash view'
            counts['move']+=1
            c.must('SELECT',0);c.must('HSET','rl12:h','f','replacement')
            for _ in range(3):assert c.must('HGET','rl12:h','f')==b'replacement'
            assert pipe(c,[('SELECT',1),('HGET','rl12:h','f'),('SELECT',0),('HGET','rl12:h','f')])==[
                b'OK',values[1],b'OK',b'replacement'],'source replacement contaminated moved view'
        after=_lib.info(admin,'stats')
        delta={k:int(after[k])-int(before[k]) for k in ('read_local_hits','read_local_hash_hits')}
        assert min(delta.values())>0,('NOT-ARMED: views/local reads absent',delta)
        print(json.dumps(dict(status='PASS',checks=counts,counters=delta)))
    finally:c.close();admin.close()


if __name__=='__main__':main()
