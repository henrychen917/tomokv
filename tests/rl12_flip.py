#!/usr/bin/env python3
"""Supported 2s FLIP with hash traffic and parked hash-read frames.

Read-local views cannot be armed in 2s; report that scope explicitly. The 1s
migration row covers live views and requires FLIP's fused-mode rejection.
"""
import argparse
import json
import time
import _lib
from respresume_flip import flip_report, owners


def main():
    p=argparse.ArgumentParser(description=__doc__); p.add_argument('--port',type=int,required=True)
    a=p.parse_args(); c=_lib.Conn('127.0.0.1',a.port,timeout=30)
    assert c.must('CONFIG','GET','thread-mode') == [b'thread-mode',b'2s']
    assert c.must('CONFIG','GET','read-local') == [b'read-local',b'0']
    readers=[_lib.Conn('127.0.0.1',a.port,timeout=30) for _ in range(48)]
    ids=[int(reader.must('CLIENT','ID')) for reader in readers]
    rows=[]
    try:
        for turn,(nio,nex) in enumerate(((4,4),(6,2),(4,4),(6,2))):
            before=owners(readers); keys=[f'rl12-flip:{i}' for i in range(len(readers))]
            placement=_lib.shards_of(c,keys); tails=[]; expected=[]
            for i,(reader,key) in enumerate(zip(readers,keys)):
                value=f'{turn}:{i}'.encode()+b'h'*128; expected.append(value)
                assert c.must('HSET',key,'a',value,'b',value) in (0,2)
                assert reader.must('HMGET',key,'a','b') == [value,value]
                frame=_lib.encode('HMGET',key,'a','b'); cut=len(frame)-2
                reader.raw(frame[:cut]); tails.append(frame[cut:])
            # The round trip on a different socket alone does not prove partial frames arrived.
            # Observe each partial receive buffer before requesting the role transition.
            deadline=time.monotonic()+5
            while True:
                clients=c.must('CLIENT','LIST').splitlines()
                fields=[dict(item.split(b'=',1) for item in line.split()) for line in clients]
                buffered={int(row[b'id']):int(row.get(b'qbuf',b'0')) for row in fields}
                pending=sum(buffered.get(cid,0)>0 for cid in ids)
                if pending==len(readers): break
                assert time.monotonic()<deadline, ('NOT-ARMED: parked hash frames absent',pending)
                time.sleep(.01)
            assert c.must('FLIP',nio,nex)==b'OK'
            report=flip_report(c)
            assert int(report['live_io'])==nio and int(report['live_ex'])==nex,report
            assert int(report['last_transfers'])>0,report
            for reader,tail in zip(readers,tails): reader.raw(tail)
            for reader,value in zip(readers,expected): assert reader.read()==[value,value]
            after=owners(readers); moved=sum(x!=y for x,y in zip(before,after))
            assert moved>0, 'NOT-ARMED: no parked hash connection changed owner'
            now=_lib.shards_of(c,keys); shard_moves=sum(x!=y for x,y in zip(placement,now))
            assert shard_moves>0, 'NOT-ARMED: no hash key changed executor'
            for reader,key,value in zip(readers,keys,expected):
                assert reader.must('HGET',key,'a')==value
                assert reader.must('HMGET',key,'a','b')==[value,value]
            rows.append(dict(turn=turn,io=nio,ex=nex,parked=len(readers),client_moves=moved,
                             key_owner_changes=shard_moves,transfers=int(report['last_transfers'])))
        print(json.dumps(dict(status='PASS',scope='2s read-local=0; runtime 1s/2s switching unsupported',rounds=rows)))
    finally:
        for reader in readers:reader.close()
        c.close()


if __name__=='__main__':main()
