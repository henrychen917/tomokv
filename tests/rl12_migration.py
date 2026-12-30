#!/usr/bin/env python3
"""Require real key-LB ownership changes while live hash views serve readers."""
import argparse
import json
import multiprocessing as mp
import queue
import time
import _lib
from rlcache_churn import arm_hot_keys


def worker(port, hot, stop, results, writer, owner_heat=False):
    checks = 0
    try:
        c = _lib.Conn('127.0.0.1', port, timeout=15)
        while not stop.is_set():
            if writer:
                for key in hot:
                    value = str(checks).encode() + b':' + b'h' * 128
                    assert c.must('HSET', key, 'a', value, 'b', value) == 0
                    checks += 1
                # Leave clean views between publications while readers keep the owner hot.
                time.sleep(.001)
            else:
                keys = [hot[i % len(hot)] for i in range(32)]
                c.raw(b''.join(_lib.encode('HRANDFIELD',key,1,'WITHVALUES') if owner_heat else
                              _lib.encode('HMGET', key, 'a', 'b') for key in keys))
                for key in keys:
                    values = c.read()
                    assert isinstance(values, list) and len(values) == 2 and values[0] is not None, (key, values)
                    if owner_heat:
                        assert values[0] in (b'a',b'b') and values[1].endswith(b':'+b'h'*128),(key,values)
                    else:
                        assert values[0] == values[1] and values[0].endswith(b':' + b'h' * 128), (key, values)
                    checks += 1
        c.close(); results.put(dict(writer=writer, owner_heat=owner_heat, checks=checks))
    except Exception as error:
        results.put(dict(writer=writer, checks=checks, error=repr(error))); stop.set()


def main():
    p=argparse.ArgumentParser(description=__doc__); p.add_argument('--port', type=int, required=True)
    a=p.parse_args(); c=_lib.Conn('127.0.0.1', a.port, timeout=20)
    assert c.must('CONFIG','GET','key-lb') == [b'key-lb',b'1']
    keys=[f'rl12-migrate:{i}' for i in range(256)]
    for key in keys:
        value=b'0:'+b'h'*128
        c.must('HSET',key,'a',value,'b',value)
        for _ in range(3): assert c.must('HMGET',key,'a','b') == [value,value]
    seeds=arm_hot_keys(c,keys)
    seed_shards={sid for sid,_ in _lib.shards_of(c,seeds)}
    topology=dict(zip(keys,_lib.shards_of(c,keys)))
    # The planner correctly refuses a single bucket carrying >50% of demand.
    # Four keys per hot shard distribute the stimulus over several buckets;
    # heating only two keys makes tiny sampling differences look indivisible.
    hot=tuple(key for sid in sorted(seed_shards)
              for key in [key for key in keys if topology[key][0]==sid][:4])
    assert len(seed_shards)>=2 and len(hot)==4*len(seed_shards), 'NOT-ARMED: insufficient hot buckets'
    placement=_lib.shards_of(c,hot)
    before=_lib.info(c,'all'); stop=mp.Event(); results=mp.Queue()
    assert int(before['read_local_hash_view_count'])>0, 'NOT-ARMED: no hash views before movement'
    # Local reads alone distribute load across connection threads. Two owner-only
    # HRANDFIELD streams supply balanced movable demand on both hot shards while
    # eight HMGET streams keep the immutable views live across the ownership edge.
    procs=[mp.Process(target=worker,args=(a.port,hot,stop,results,i==0,i>=9)) for i in range(11)]
    for proc in procs: proc.start()
    witness=None; after=None
    try:
        deadline=time.monotonic()+35
        workers=int(before['lb_fused_threads']); first=sorted(seed_shards)[0]
        owner=next(tid for sid,tid in placement if sid==first)
        while time.monotonic()<deadline and not stop.is_set():
            # The balancer moves a shard when that pays. This row needs a move for sure.
            c.cmd('DEBUG','HANDOFF',first,(owner+1)%workers)
            time.sleep(.25); after=_lib.info(c,'all'); now=_lib.shards_of(c,hot)
            moved=[(key,old,new) for key,old,new in zip(hot,placement,now) if old!=new]
            if moved and int(after.get('handoff_moved',0))>int(before.get('handoff_moved',0)):
                assert int(after['read_local_hash_view_count'])>0, 'hash views disappeared during movement'
                assert int(after['read_local_hash_hits'])>int(before['read_local_hash_hits']), 'no local hash reads during movement'
                witness=dict(moved=moved,views=int(after['read_local_hash_view_count']),
                             hits=int(after['read_local_hash_hits']))
                time.sleep(.25)
                after=_lib.info(c,'all')
                assert int(after['read_local_hash_hits'])>witness['hits'], 'no local hash reads after movement'
                break
    finally:
        stop.set()
        for proc in procs:
            proc.join(timeout=20)
            if proc.is_alive(): proc.terminate(); proc.join(); raise AssertionError('worker did not stop')
    rows=[]
    for _ in procs:
        try: rows.append(results.get(timeout=3))
        except queue.Empty: raise AssertionError('worker result missing')
    assert len(rows)==11 and all(r['checks']>0 and 'error' not in r for r in rows), rows
    diagnostic={k:v for k,v in (after or {}).items() if k.startswith(('tomokv_keylb_','read_local_hash_'))}
    assert witness is not None, ('NOT-ARMED: no hot hash shard migrated with live views',hot,placement,diagnostic)
    # Stop all mixed traffic before this counter cut: these local hits must come
    # from the keys that actually crossed the ownership edge, not their unmoved
    # neighbours or the cold views used to populate the cache.
    moved_keys=[entry[0] for entry in witness['moved']]
    moved_before=int(_lib.info(c,'stats')['read_local_hash_hits']); moved_checks=0
    observers=[_lib.Conn('127.0.0.1',a.port) for _ in range(8)]
    try:
        for _ in range(4):
            for observer in observers:
                for key in moved_keys:
                    values=observer.must('HMGET',key,'a','b')
                    assert len(values)==2 and values[0] is not None and values[0]==values[1],(key,values)
                    assert values[0].endswith(b':'+b'h'*128),(key,values)
                    moved_checks+=1
    finally:
        for observer in observers:observer.close()
    moved_hits=int(_lib.info(c,'stats')['read_local_hash_hits'])-moved_before
    assert moved_checks>0 and moved_hits>0, 'NOT-ARMED: moved hash keys never served locally'
    # FLIP changes the IO/EX split only in 2s. A fused boot cannot switch thread modes.
    response=c.cmd('FLIP',4,4)
    assert isinstance(response,Exception), ('fused FLIP unexpectedly accepted',response)
    assert c.must('CONFIG','GET','thread-mode') == [b'thread-mode',b'1s']
    print(json.dumps(dict(status='PASS',witness=witness,workers=rows,
                         shard_moves=int(after['handoff_moved'])-int(before.get('handoff_moved',0)),
                         local_hash_hits=int(after['read_local_hash_hits'])-int(before['read_local_hash_hits']),
                         moved_key_checks=moved_checks,moved_key_local_hits=moved_hits,
                         fused_flip_rejection=str(response))))
    c.close()


if __name__=='__main__': main()
