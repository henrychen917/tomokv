#!/usr/bin/env python3
"""Cross-key session-order probe, derived from paper3/orderprobe/order_probe.py.

One JSON record per cell; no process launch of the server and no rate verdicts.
The sequential writer establishes a-before-b causality. Readers request b then a;
b > a is forbidden by IOP only when the reader waits for b's reply before
requesting a. Pipelined pairs are observations, not IOP violations. Torn MGETs
are always checked separately.
"""
import argparse
import json
import multiprocessing as mp
import os
import queue
import random
import time
import traceback
import _lib

CELLS = ('get-pair', 'get-pair-piped', 'strlen-prefix', 'mget-pair', 'mget-pair-piped',
         'set-pair-skewed', 'watermark', 'watermark-ack', 'publish', 'notify-publish', 'scan-then-set', 'exec')
CONNECT_CPUS = ()


def connect(port, placement=None):
    # CPU-directed listeners can map all SMT load CPUs to one IO. Place only
    # the connect syscall on an explicitly authorized server CPU; all protocol
    # work resumes on the caller's original load allocation.
    previous = os.sched_getaffinity(0)
    try:
        if CONNECT_CPUS:
            index = os.getpid() if placement is None else placement
            os.sched_setaffinity(0, {CONNECT_CPUS[index % len(CONNECT_CPUS)]})
        return _lib.Conn('127.0.0.1', port, timeout=20)
    finally:
        os.sched_setaffinity(0, previous)


def read(c):
    value = c.read()
    if isinstance(value, Exception): raise value
    return value


def stats(c):
    return {k: int(v) for k,v in _lib.info(c, 'server').items()
            if k.startswith('strict_') and v.lstrip('-').isdigit()}


def wait_reader(port, cell, groups, depth, seed, stop):
    c=connect(port,seed);rnd=random.Random(seed);checks=violations=torn=0;examples=[]
    try:
        while not stop.is_set():
            a1,a2,b1,b2=groups[rnd.randrange(len(groups))]
            if cell.startswith('mget'):
                b=c.must('MGET',b1,b2);a=c.must('MGET',a1,a2)
            else:
                b=c.must('GET',b1)
                if cell=='exec':
                    c.must('MULTI');c.must('GET',a1);a=c.must('EXEC')[0]
                elif cell=='set-pair-skewed':a=c.must('GETRANGE',a1,0,19)
                else:a=c.must('GET',a2 if cell=='watermark' else a1)
            av=[int(x) for x in a] if isinstance(a,list) else [int(a)]
            bv=[int(x) for x in b] if isinstance(b,list) else [int(b)]
            torn+=int(len(set(av))>1)+int(len(set(bv))>1)
            bad=max(bv)>min(av);violations+=bad;checks+=1
            if bad and len(examples)<5:examples.append(dict(a=av,b=bv))
        return dict(checks=checks,violations=violations,torn=torn,examples=examples)
    finally:c.close()


def geometry(c, tag, pairs):
    topo = _lib.topology(c)
    shards = sorted(topo.shard_owner)
    pools = {s: [] for s in shards}
    needed = max(12, pairs * 4 // len(shards) + 8)
    for batch in range(200):
        keys = [f'{tag}:k:{batch*512+i}' for i in range(512)]
        rows = c.must('DEBUG', 'SHARDS', *keys)
        for key, row in zip(keys, rows): pools[int(row[0])].append(key)
        if all(len(v) >= needed for v in pools.values()): break
    assert all(len(v) >= needed for v in pools.values()), 'NOT-ARMED: shard keys missing'
    groups = []
    for i in range(pairs):
        s = shards[i % len(shards)]
        si = shards.index(s)
        other = next(shards[(si+j) % len(shards)] for j in range(1,len(shards))
                     if topo.shard_owner[shards[(si+j) % len(shards)]] != topo.shard_owner[s])
        groups.append([pools[s].pop(), pools[other].pop(), pools[other].pop(), pools[s].pop()])
    return groups, [pools[s].pop() for s in shards]


def pair_writer(port, cell, groups, indices, stop):
    c = connect(port, indices[0]); rounds = 0; generations = {i: 0 for i in indices}
    padding = b'x' * (256 * 1024) if cell == 'set-pair-skewed' else b''
    try:
        while not stop.is_set():
            for i in indices:
                if stop.is_set(): break
                generations[i] += 1; v = generations[i]; a1,a2,b1,b2 = groups[i]
                if cell == 'set-pair-skewed':
                    # Immutable replacement makes the first owner's real SET
                    # substantially longer. The second SET is still an ordinary
                    # keyed command on a distinct owner, in the same TCP frame.
                    first = ('SET', a1, f'{v:020d}'.encode() + padding)
                    second = ('SET', b1, v)
                elif cell.startswith('mget'):
                    first, second = ('MSET',a1,v,a2,v), ('MSET',b1,v,b2,v)
                elif cell == 'watermark':
                    first, second = ('MSET',a1,v,a2,v), ('SET',b1,v)
                else: first, second = ('SET',a1,v), ('SET',b1,v)
                if cell.endswith('piped') or cell in ('watermark', 'set-pair-skewed'):
                    c.raw(_lib.encode(*first)+_lib.encode(*second)); read(c); read(c)
                else: c.must(*first); c.must(*second)
                rounds += 1
        return {'writes': rounds}
    finally: c.close()


def pair_reader(port, cell, groups, depth, seed, stop):
    c = connect(port, seed); rnd = random.Random(seed); checks = violations = torn = 0; examples = []
    try:
        while not stop.is_set():
            ids = [rnd.randrange(len(groups)) for _ in range(depth)]
            batch = []
            for i in ids:
                a1,a2,b1,b2 = groups[i]
                if cell == 'strlen-prefix': batch.append(_lib.encode('STRLEN',b1))
                if cell == 'set-pair-skewed':
                    # Read just the generation; payload transfer must not become
                    # the stimulus. b > a has the same program-order oracle.
                    batch += [_lib.encode('GET',b1),_lib.encode('GETRANGE',a1,0,19)]
                elif cell.startswith('mget'):
                    batch += [_lib.encode('MGET',b1,b2),_lib.encode('MGET',a1,a2)]
                elif cell == 'exec':
                    batch += [_lib.encode('GET',b1),_lib.encode('MULTI'),
                              _lib.encode('GET',a1),_lib.encode('EXEC')]
                else:
                    # In 2s both executors participate in the group. Read the
                    # version on b's owner: routing the second read to the
                    # delayed owner can hide the gap until that owner resumes.
                    earlier = a2 if cell == 'watermark' else a1
                    batch += [_lib.encode('GET',b1),_lib.encode('GET',earlier)]
            c.raw(b''.join(batch))
            for i in ids:
                if cell == 'strlen-prefix': read(c)
                b = read(c)
                if cell == 'exec':
                    assert read(c) == b'OK'; assert read(c) == b'QUEUED'; a = read(c)
                    assert isinstance(a,list) and len(a)==1; a = a[0]
                else: a = read(c)
                av = [int(x) for x in a] if isinstance(a,list) else [int(a)]
                bv = [int(x) for x in b] if isinstance(b,list) else [int(b)]
                torn += int(len(set(av)) > 1) + int(len(set(bv)) > 1)
                checks += 1
                if max(bv) > min(av):
                    violations += 1
                    if len(examples) < 5: examples.append(dict(pair=i,a=av,b=bv))
        return dict(checks=checks,violations=violations,torn=torn,examples=examples)
    finally: c.close()


def skew_worker(port, keys, index, stop):
    c=connect(port); rounds=0
    try:
        while not stop.is_set():
            result=c.must('LRANGE', keys[index % len(keys)], 0, -1)
            assert len(result)==20000, 'skew list changed'
            index += 1; rounds += 1
        return dict(skew_rounds=rounds)
    finally: c.close()


def commit_worker(port, keys, stop):
    c=connect(port); n=0
    try:
        while not stop.is_set():
            n += 1; c.must('MSET', keys[0], n, keys[1], n)
        return dict(commit_rounds=n)
    finally: c.close()


def ack_rival_worker(port, keys, stop):
    # Use a transaction on the OTHER owner. In 2s, cross-owner MSETs alone
    # can share one commit coordinator and never overlap their brackets.
    c=connect(port); n=0
    try:
        while not stop.is_set():
            n+=1
            c.raw(b''.join(_lib.encode(*args) for args in
                          [('MULTI',),('SET',keys[0],n),('SET',keys[1],n),('EXEC',)]))
            assert [c.read() for _ in range(4)]==[b'OK',b'QUEUED',b'QUEUED',[b'OK',b'OK']]
        return dict(commit_rounds=n)
    finally:c.close()


def child(fn, args, q, stop):
    try: q.put(fn(*args,stop))
    except BaseException: q.put(dict(error=traceback.format_exc())); stop.set()


def run_workers(jobs, seconds):
    stop=mp.Event(); q=mp.Queue(); workers=[mp.Process(target=child,args=(fn,args,q,stop)) for fn,args in jobs]
    rows=[]
    try:
        for w in workers: w.start()
        stop.wait(seconds); stop.set()
        for _ in workers: rows.append(q.get(timeout=30))
        for w in workers:
            w.join(timeout=5)
            assert w.exitcode==0, ('probe process failed',w.pid,w.exitcode)
        errors=[r['error'] for r in rows if 'error' in r]
        assert not errors, '\n'.join(errors)
    finally:
        stop.set()
        for w in workers:
            if w.is_alive(): w.terminate()
            w.join(timeout=5)
            if w.is_alive(): w.kill(); w.join()
    totals={k:sum(r.get(k,0) for r in rows) for k in
            ('checks','violations','torn','writes','skew_rounds','commit_rounds')}
    totals['examples']=[x for r in rows for x in r.get('examples',[])][:5]
    totals['ack_latency_us']=[x for r in rows for x in r.get('ack_latency_us',[])]
    return totals


def publication(port, cell, key, channel, seconds):
    sub=connect(port); writer=connect(port); observer=connect(port)
    notified=cell=='notify-publish'; n=checks=violations=0; examples=[]
    sharded=channel+':shard'; kinds={'publish':0,'spublish':0}
    event='__keyspace@0__:'+key
    try:
        if notified: writer.must('CONFIG','SET','notify-keyspace-events','K$')
        sub.send('SUBSCRIBE',channel,*([event] if notified else []))
        for _ in range(2 if notified else 1): assert read(sub)[0]==b'subscribe'
        sub.send('SSUBSCRIBE',sharded); assert read(sub)[0]==b'ssubscribe'
        deadline=time.monotonic()+seconds
        while time.monotonic()<deadline:
            n+=1
            command,target=('SPUBLISH',sharded) if n%2==0 else ('PUBLISH',channel)
            writer.raw(_lib.encode('SET',key,n)+_lib.encode(command,target,n))
            frames=[read(sub) for _ in range(2 if notified else 1)]
            assert all(f[0] in (b'message',b'smessage') for f in frames),frames
            if notified:
                bad=frames[0][1]!=event.encode()
                assert {f[1] for f in frames}=={event.encode(),target.encode()},frames
            else:
                message=int(frames[0][2]); current=int(observer.must('GET',key)); bad=current<message
            # Observe the signal before waiting for the writer's ordered ROB
            # replies; waiting first would conceal a premature publication.
            assert read(writer)==b'OK'; assert read(writer)==1
            checks+=1; kinds[command.lower()]+=1
            if bad:
                violations+=1
                if len(examples)<5: examples.append([repr(f) for f in frames])
        assert min(kinds.values())>0,'both publication commands must be observed'
        return dict(checks=checks,violations=violations,writes=n,torn=0,examples=examples,
                    publication_commands=kinds)
    finally:
        if notified: writer.must('CONFIG','SET','notify-keyspace-events','')
        sub.close(); writer.close(); observer.close()


def scan_set(port, tag, seconds):
    c=connect(port); checks=violations=0
    try:
        # The long-yield boundary needs an occupied scan, not an empty database.
        for i in range(0,12000,200):
            c.raw(b''.join(_lib.encode('SET',f'{tag}:seed:{j}',j) for j in range(i,i+200)))
            for _ in range(200): assert read(c)==b'OK'
        deadline=time.monotonic()+seconds
        while time.monotonic()<deadline:
            key=f'{tag}:younger:{checks}'
            c.raw(_lib.encode('SCAN',0,'COUNT',100000)+_lib.encode('SET',key,'new'))
            result=read(c); assert read(c)==b'OK'
            assert isinstance(result,list) and len(result)==2
            violations += key.encode() in result[1]; checks+=1
            c.must('DEL',key)
        return dict(checks=checks,violations=violations,writes=checks,torn=0,examples=[])
    finally: c.close()


def run_cell(a,cell):
    if cell == 'watermark-ack': return watermark_ack(a)
    admin=connect(a.port); tag=f'so:{os.getpid()}:{cell}'
    config={k:int(admin.must('CONFIG','GET',k)[1]) for k in ('strict-order','read-local','atomic')}
    if cell=='watermark': assert config['atomic']==1, 'watermark requires atomic 1'
    if cell=='scan-then-set': assert _lib.info(admin,'server')['thread_mode']=='1s'
    groups,spread=geometry(admin,tag,a.pairs)
    for group in groups:
        admin.raw(b''.join(_lib.encode('SET',k,0) for k in group))
        for _ in group: assert read(admin)==b'OK'
    jobs=[]
    if a.skew:
        for key in spread:
            for _ in range(40): admin.must('RPUSH',key,*([b'skew-value-000000']*500))
        jobs += [(skew_worker,(a.port,spread,i)) for i in range(a.skew)]
    before=stats(admin)
    if config['read-local']:
        for _ in range(3): assert admin.must('GET',groups[0][0])==b'0'
    try:
        if cell in ('publish','notify-publish'):
            # Publisher/subscriber protocol uses exactly one signal in flight;
            # its verdict is event order, independent of scheduling timestamps.
            if jobs:
                jobs += [(publication_worker,(a.port,cell,groups[0][0],tag+':ch',a.seconds))]
                result=run_workers(jobs,a.seconds+0.1)
            else: result=publication(a.port,cell,groups[0][0],tag+':ch',a.seconds)
        elif cell=='scan-then-set': result=scan_set(a.port,tag,a.seconds)
        else:
            if cell=='watermark':
                admin.must('DEBUG','ATOMIC-COMMIT-DELAY',2000)
                # Cross-owner MSETs can share one coordinator in split mode and
                # serialize their delays. Same-owner transactions on both owners
                # create independent commit brackets, on disjoint verified keys.
                extra,_=geometry(admin,tag+':committer',8)
                jobs += [(ack_rival_worker,(a.port,keys[1:3])) for keys in extra]
            jobs += [(pair_writer,(a.port,cell,groups,list(range(i,a.pairs,a.writers)))) for i in range(a.writers)]
            jobs += [(wait_reader if a.reader_waits else pair_reader,(a.port,cell,groups,a.depth,1000+i)) for i in range(a.readers)]
            result=run_workers(jobs,a.seconds)
    finally:
        if cell=='watermark': admin.must('DEBUG','ATOMIC-COMMIT-DELAY',0)
    after=stats(admin); admin.close()
    delta={k:after[k]-before.get(k,0) for k in after if k!='strict_order'}
    result.update(cell=cell,strict_order=config['strict-order'],read_local=config['read-local'],
                  atomic=config['atomic'],seconds=a.seconds,skew=a.skew,counters=delta)
    failures=[]
    if result['checks']<1 or result['writes']<1: failures.append('NOT-ARMED: no observations or writes')
    if a.require_zero and result['violations']: failures.append('program-order violations')
    if config['atomic'] and result['torn']: failures.append('atomic MGET torn')
    if result['violations']<a.require_violations: failures.append('NOT-SENSITIVE')
    if config['strict-order'] and 'strict_gate_checks' not in delta:
        if delta.get('strict_order_waits_unfinished',0)<=0: failures.append('NOT-ARMED: unfinished wait')
        if config['read-local']:
            if delta.get('strict_order_local_inline_hits',0)<=0: failures.append('NOT-ARMED: inline hit')
        if cell=='watermark' and delta.get('strict_order_waits_watermark',0)<=0:
            failures.append('NOT-ARMED: watermark wait')
    result['failures']=failures; result['status']='FAIL' if failures else 'PASS'
    print(json.dumps(result),flush=True)
    return result


def ack_observer(port, key, pipe):
    c = connect(port)
    try:
        while True:
            expected = pipe.recv()  # writer sends only after it has received OK
            if expected is None: return
            pipe.send(int(c.must('GET', key)))
    finally:
        c.close(); pipe.close()


def ack_writer(port, keys, stop):
    parent, child_pipe = mp.Pipe()
    observer = mp.Process(target=ack_observer, args=(port, keys[1], child_pipe))
    observer.start(); child_pipe.close()
    c = connect(port); n = violations = 0; latencies = []; examples = []
    try:
        while not stop.is_set():
            n += 1; start = time.monotonic_ns()
            assert c.must('MSET', keys[0], n, keys[1], n) == b'OK'
            latencies.append((time.monotonic_ns() - start) / 1000)
            parent.send(n)
            assert parent.poll(20), 'third-party observer did not reply'
            observed = parent.recv()
            if observed < n:
                violations += 1
                if len(examples) < 5: examples.append(dict(ack=n, observed=observed))
        parent.send(None); observer.join(10)
        assert observer.exitcode == 0, 'third-party observer failed'
        return dict(checks=n, writes=n, violations=violations, torn=0,
                    examples=examples, ack_latency_us=latencies)
    finally:
        c.close(); parent.close()
        if observer.is_alive(): observer.terminate(); observer.join()


def ack_quantiles(latencies):
    latencies = sorted(latencies)
    return {q:latencies[min(len(latencies)-1, int(len(latencies)*fraction))]
            for q,fraction in [('p50',.5),('p95',.95),('p99',.99),('max',1)]} if latencies else {}


# A commit-overlap window opens only when a younger commit bracket publishes while an older one
# is still open, so it needs commits in flight on two owners at once. That concurrency is driven
# by the client processes: gate-run.lJ26IK (strict3live regression-3) drew 13,031 tickets in 3 s
# (one per ~230 us against a 200 us bracket; ack p50 3.4 ms) and opened none, while the 23 other
# strict3live watermark-ack runs drew 23,674-88,408 (ack p50 0.39-0.87 ms) and opened 14-151.
# An attempt that opens no window is re-run on fresh keys, worker processes and connections.
# Every attempt's checks keep the zero-violation verdict; a violation ends the cell; a cell
# with no armed attempt is still NOT-ARMED.
ACK_ARM_ATTEMPTS = 3


def watermark_ack(a):
    admin = connect(a.port)
    cfg = {k:int(admin.must('CONFIG','GET',k)[1]) for k in ('strict-order','read-local','atomic')}
    assert cfg['atomic'] == 1, 'watermark-ack requires atomic 1'
    totals = dict(checks=0, violations=0, torn=0, writes=0, skew_rounds=0, commit_rounds=0)
    examples, latencies, counters, attempts = [], [], {}, []
    for attempt in range(1, ACK_ARM_ATTEMPTS + 1):
        tag = f'ack:{os.getpid()}:{attempt}'
        groups, _ = geometry(admin, tag, 16)
        for keys in groups:
            admin.must('MSET', keys[0], 0, keys[1], 0)
        before = {**_lib.info(admin, 'stats'), **stats(admin)}
        jobs = [(ack_rival_worker, (a.port, keys[1:3])) for keys in groups[:8]]
        jobs += [(ack_writer, (a.port, keys[:2])) for keys in groups[8:]]
        try:
            admin.must('DEBUG','ATOMIC-COMMIT-DELAY',200)
            result = run_workers(jobs, a.seconds)
        finally:
            admin.must('DEBUG','ATOMIC-COMMIT-DELAY',0)
        after = {**_lib.info(admin, 'stats'), **stats(admin)}
        delta = {k:int(v)-int(before.get(k,0)) for k,v in after.items()
                 if k.startswith('strict_order_') or k == 'atomic_commit_windows'}
        for key in totals: totals[key] += result[key]
        examples += result['examples']; latencies += result['ack_latency_us']
        for key, value in delta.items(): counters[key] = counters.get(key, 0) + value
        armed = bool(result['checks'] and result['commit_rounds'] and delta.get('atomic_commit_windows',0) > 0)
        attempts.append(dict(attempt=attempt, armed=armed, checks=result['checks'],
                             violations=result['violations'], commit_rounds=result['commit_rounds'],
                             atomic_commit_windows=delta.get('atomic_commit_windows',0),
                             ack_latency_us=ack_quantiles(result['ack_latency_us'])))
        if armed or result['violations']: break
    admin.close()
    result = dict(totals, examples=examples[:5], ack_latency_us=ack_quantiles(latencies))
    armed = any(row['armed'] for row in attempts)
    failures = []
    if not armed and not any(row['checks'] and row['commit_rounds'] for row in attempts):
        failures.append('NOT-ARMED: no ack/read or rival commits')
    elif not armed: failures.append('NOT-ARMED: commit overlap absent')
    if a.require_zero and result['violations']: failures.append('acknowledged write invisible to third party')
    if result['violations'] < a.require_violations: failures.append('NOT-SENSITIVE')
    result.update(cell='watermark-ack', strict_order=cfg['strict-order'], counters=counters,
                  attempts=attempts, status='FAIL' if failures else 'PASS', failures=failures)
    print(json.dumps(result), flush=True)
    return result


def publication_worker(port,cell,key,channel,seconds,stop):
    return publication(port,cell,key,channel,seconds)


def main():
    global CONNECT_CPUS
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--port',type=int,required=True)
    p.add_argument('--cell',choices=CELLS,action='append')
    p.add_argument('--seconds',type=float,default=3)
    p.add_argument('--pairs',type=int,default=64)
    p.add_argument('--writers',type=int,default=8)
    p.add_argument('--readers',type=int,default=16)
    p.add_argument('--depth',type=int,default=8)
    p.add_argument('--skew',type=int,default=0)
    p.add_argument('--connect-cores',default='',help='authorized CPUs for connect only; load affinity is restored')
    p.add_argument('--require-zero',action='store_true')
    p.add_argument('--reader-waits',action='store_true',help='receive the first read reply before sending the second')
    p.add_argument('--require-violations',type=int,default=0)
    a=p.parse_args()
    for part in filter(None, a.connect_cores.split(',')):
        bounds = list(map(int, part.split('-')))
        CONNECT_CPUS += tuple(range(bounds[0], bounds[-1]+1))
    if min(a.seconds,a.pairs,a.writers,a.readers,a.depth)<=0 or a.writers>a.pairs or a.skew<0:
        p.error('positive limits and writers <= pairs required')
    rows=[run_cell(a,c) for c in a.cell or ['get-pair']]
    return int(any(r['failures'] for r in rows))


if __name__=='__main__': raise SystemExit(main())
