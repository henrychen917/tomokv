#!/usr/bin/env python3
"""Forced IOP wire schedules. Correctness only; each hold must arm on fresh state.
All servers are LC_ALL=C, CPU-pinned and terminated by their owned PID.
"""
import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import select
import time
import _lib
from strict_boot import launch
from strictplumb_live import counters, await_count


def task_ticks(pid):
    # Diagnostic snapshots bracket the process sample. A short-lived task can
    # exit between listing its directory and reading stat.
    result = {}
    for path in Path(f'/proc/{pid}/task').glob('*/stat'):
        try:
            fields = path.read_text().rsplit(')', 1)[1].split()
        except FileNotFoundError:
            continue
        # utime, stime and last processor (stat fields 14, 15 and 39).
        result[int(path.parent.name)] = (int(fields[11]) + int(fields[12]), int(fields[36]))
    return result


def task_deltas(pid, before):
    return {'ticks_by_tid_cpu': [(tid, cpu, ticks - before[tid][0])
                                 for tid, (ticks, cpu) in task_ticks(pid).items()
                                 if tid in before and ticks > before[tid][0]]}


class Witnesses:
    def __init__(self, port, pid):
        self.port, self.pid, self.serial = port, pid, 0
        self.connections = []
        self.ctl = self.conn()
        self.rows = []

    def conn(self):
        c = _lib.Conn('127.0.0.1', self.port, timeout=15)
        self.connections.append(c)
        return c

    def keys(self):
        self.serial += 1
        keys = [f'strict3:{self.serial}:{i}' for i in range(256)]
        places = _lib.shards_of(self.ctl, keys)
        selected = []
        for key, place in zip(keys, places):
            if all(place[1] != item[1][1] for item in selected):
                selected.append((key, place))
            if len(selected) == 3: break
        assert len(selected) == 3, 'three distinct owners must arm'
        return [x[0] for x in selected], [x[1][0] for x in selected]

    def row(self, name, **fields):
        row = dict(name=name, status='PASS', armed=True, **fields)
        self.rows.append(row)
        print(json.dumps(row), flush=True)

    def hold(self, c, shard, on):
        cid = c.must('CLIENT', 'ID') if on else self.ids[id(c)]
        if on: self.ids[id(c)] = cid
        self.ctl.must('DEBUG', 'STRICT-HOLD', cid, shard, 'on' if on else 'off')

    @staticmethod
    def send(c, *commands):
        c.raw(b''.join(_lib.encode(*args) for args in commands))

    @staticmethod
    def quiet(c):
        assert not select.select([c.sock], [], [], .03)[0], 'held reply escaped'
        c.sock.setblocking(False)
        try:
            assert not c.file.peek(1), 'held reply escaped into the reader buffer'
        finally:
            c.sock.settimeout(15)

    def until(self, predicate, label):
        deadline = time.monotonic() + 10
        while not predicate():
            assert time.monotonic() < deadline, label + ' never ARMED'
            time.sleep(.002)

    def gate(self):
        for verb in ('SET', 'INCR', 'MSET', 'DEL', 'UNLINK'):
            k, sh = self.keys(); p = self.conn()
            for key in k: self.ctl.must('SET', key, 0)
            self.hold(p, sh[0], True)
            successor = (verb, k[1], 1) if verb == 'SET' else (verb, k[1])
            if verb == 'MSET': successor = (verb, k[1], 1, k[2], 1)
            if verb in ('DEL', 'UNLINK'): successor = (verb, k[1], k[2])
            self.send(p, ('SET', k[0], 1), successor, ('GET', k[1]))
            # One held first write, one/two gated fragments, same-key follower. A delete over two
            # shards takes claims, so it waits in the parser behind the held write instead.
            await_count(self.ctl, dict(SET=3, INCR=3, MSET=4).get(verb, 1))
            assert self.ctl.must('GET', k[0]) == b'0'
            assert self.ctl.must('GET', k[1]) == b'0'
            self.hold(p, sh[0], False)
            assert p.read() == b'OK'
            expected = b'OK' if verb in ('SET', 'MSET') else 1 if verb == 'INCR' else 2
            assert p.read() == expected
            assert p.read() == (None if verb in ('DEL', 'UNLINK') else b'1')
            await_count(self.ctl, 0)
            self.row('G/R6/' + verb, target=0)

    def allowed(self):
        for kind in ('MP-pipelined', 'SB-pipelined', 'LB-pipelined'):
            reached = False
            for attempt in range(8):
                k, sh = self.keys(); p, q = self.conn(), self.conn()
                for key in k: self.ctl.must('SET', key, 0)
                if kind == 'MP-pipelined':
                    self.hold(q, sh[1], True)
                    self.send(q, ('GET', k[1]), ('GET', k[0]))
                    await_count(self.ctl, 1); time.sleep(.03)
                    p.must('SET', k[0], 1); p.must('SET', k[1], 1)
                    self.hold(q, sh[1], False)
                    observed = (q.read(), q.read()); reached = observed == (b'1', b'0')
                elif kind == 'SB-pipelined':
                    self.hold(p, sh[0], True); self.hold(q, sh[1], True)
                    self.send(p, ('SET', k[0], 1), ('GET', k[1]))
                    self.send(q, ('SET', k[1], 1), ('GET', k[0]))
                    await_count(self.ctl, 2); time.sleep(.03)
                    self.hold(p, sh[0], False); self.hold(q, sh[1], False)
                    assert p.read() == q.read() == b'OK'
                    observed = (p.read(), q.read()); reached = observed == (b'0', b'0')
                else:
                    self.hold(p, sh[0], True); self.hold(q, sh[1], True)
                    self.send(p, ('GET', k[0]), ('SET', k[1], 1))
                    self.send(q, ('GET', k[1]), ('SET', k[0], 1))
                    await_count(self.ctl, 2)
                    self.until(lambda: self.ctl.must('GET', k[0]) == self.ctl.must('GET', k[1]) == b'1', 'LB writes')
                    self.hold(p, sh[0], False); self.hold(q, sh[1], False)
                    observed = (p.read(), q.read()); assert p.read() == q.read() == b'OK'
                    reached = observed == (b'1', b'1')
                await_count(self.ctl, 0)
                if reached: break
            assert reached, (kind, 'ALLOW witness never opened on eight fresh states', observed)
            self.row(kind, target=1, attempts=attempt+1)
        k,sh=self.keys();seed,p,q=self.conn(),self.conn(),self.conn()
        for key in k:self.ctl.must('SET',key,0)
        self.ctl.must('DEBUG','STRICT-M-HOLD','on');drawn=counters(self.ctl)['strict_order_m_drawn']
        self.send(seed,('MSET',k[0],1,k[1],1))
        self.until(lambda:counters(self.ctl)['strict_order_m_drawn']>drawn,'SB retained versions')
        self.hold(p,sh[0],True);self.hold(q,sh[1],True)
        self.send(p,('SET',k[0],2),('GET',k[1]));self.send(q,('SET',k[1],2),('GET',k[0]))
        await_count(self.ctl,2);time.sleep(.03)
        self.hold(p,sh[0],False);self.hold(q,sh[1],False)
        self.ctl.must('DEBUG','STRICT-M-HOLD','off')
        assert seed.read()==p.read()==q.read()==b'OK'
        assert p.read()==q.read()==b'0';await_count(self.ctl,0)
        self.row('SB-pipelined-MVCC',target=1)

    def writer_litmus(self):
        for kind in ('MP','MP+overwrite','ISA2','R','S','INCR-reveal'):
            k,sh=self.keys();p,q,r=self.conn(),self.conn(),self.conn()
            for key in k:self.ctl.must('SET',key,0)
            self.hold(p,sh[0],True)
            self.send(p,('SET',k[0],2 if kind=='S' else 1),('SET',k[1],1))
            await_count(self.ctl,2)
            before=q.must('GET',k[1]);assert before==b'0','G must prevent the first causal publication'
            if kind=='MP':
                old=q.must('GET',k[0]);target=before==b'1' and old==b'0'
            elif kind=='MP+overwrite':
                q.must('SET',k[1],2);observed=(r.must('GET',k[1]),r.must('GET',k[0]))
                target=before==b'1' and observed==(b'2',b'0')
            elif kind=='ISA2':
                q.must('SET',k[2],1);observed=(r.must('GET',k[2]),r.must('GET',k[0]))
                target=before==b'1' and observed==(b'1',b'0')
            elif kind in ('R','INCR-reveal'):
                reveal=q.must('INCR',k[1]) if kind=='INCR-reveal' else q.must('SET',k[1],2)
                old=q.must('GET',k[0]);target=(reveal==2 if kind=='INCR-reveal' else before==b'1') and old==b'0'
            else:
                q.must('SET',k[0],1);target=before==b'1'
            self.hold(p,sh[0],False);assert p.read()==p.read()==b'OK'
            if kind=='S':assert q.must('GET',k[0])==b'2'
            await_count(self.ctl,0);assert not target,kind
            self.row(kind,target=0,co_prerequisite_blocked=kind in ('R','MP+overwrite'))
        for incr in (False,True):
            k,sh=self.keys();p,q=self.conn(),self.conn()
            for key in k:self.ctl.must('SET',key,0)
            self.hold(p,sh[0],True);self.hold(q,sh[1],True)
            command=lambda key,value:('INCR',key) if incr else ('SET',key,value)
            self.send(p,command(k[0],1),command(k[1],2))
            self.send(q,command(k[1],1),command(k[0],2));await_count(self.ctl,4)
            self.hold(p,sh[0],False);self.hold(q,sh[1],False)
            replies=[p.read(),p.read(),q.read(),q.read()]
            target=(replies[0]==replies[2]==2) if incr else self.ctl.must('GET',k[0])==self.ctl.must('GET',k[1])==b'1'
            assert not target,(incr,replies)
            await_count(self.ctl,0);self.row('INCR-2+2W' if incr else '2+2W',target=0)
        # A parked first task permits overtaking even on a single owner. Use
        # different shards on that owner so DEBUG's shard hold names only a.
        k,sh=self.keys();pool=[k[0]+':same-owner:'+str(i) for i in range(256)]
        owner=_lib.shards_of(self.ctl,[k[0]])[0][1]
        b,sb=next((key,place[0]) for key,place in zip(pool,_lib.shards_of(self.ctl,pool)) if place[1]==owner and place[0]!=sh[0])
        p=self.conn();self.ctl.must('SET',k[0],0);self.ctl.must('SET',b,0)
        self.hold(p,sh[0],True);self.send(p,('SET',k[0],1),('SET',b,1));await_count(self.ctl,2)
        assert self.ctl.must('GET',b)==b'0';self.hold(p,sh[0],False)
        assert p.read()==p.read()==b'OK';await_count(self.ctl,0);self.row('MP-one-owner',target=0)
        # Prove both pipelines share their producer, with bounded fresh connects.
        from iowake import io_thread
        by_io={};pair=None
        for _ in range(9):
            c=self.conn();tid=io_thread(c)
            if tid in by_io:pair=(by_io[tid],c,tid);break
            by_io[tid]=c
        assert pair is not None,'shared producer must arm on eight workers'
        p,q,tid=pair;k,sh=self.keys()
        for key in k:self.ctl.must('SET',key,0)
        self.hold(p,sh[0],True);self.send(p,('SET',k[0],1),('SET',k[1],1));await_count(self.ctl,2)
        assert q.must('GET',k[1])==q.must('GET',k[0])==b'0'
        self.hold(p,sh[0],False);assert p.read()==p.read()==b'OK';await_count(self.ctl,0)
        self.row('MP-shared-producer',target=0,producer=tid)
        k,sh=self.keys();p,q=self.conn(),self.conn()
        for key in k:self.ctl.must('SET',key,0)
        self.hold(p,sh[0],True);self.hold(q,sh[1],True)
        self.send(p,('SET',k[0],1),('SET',k[1],2),('GET',k[0]))
        self.send(q,('SET',k[1],1),('SET',k[0],2),('GET',k[1]));await_count(self.ctl,6)
        self.hold(p,sh[0],False);self.hold(q,sh[1],False)
        for c in (p,q):assert c.read()==c.read()==b'OK' and c.read() in (b'1',b'2')
        assert (self.ctl.must('GET',k[0]),self.ctl.must('GET',k[1]))!=(b'1',b'1')
        await_count(self.ctl,0);self.row('2+2W-read-holds',target=0)
        k,sh=self.keys();p,q,r=self.conn(),self.conn(),self.conn()
        for key in k:self.ctl.must('SET',key,0)
        self.hold(p,sh[0],True);self.send(p,*[('SET',key,1) for key in k]);await_count(self.ctl,3)
        assert q.must('GET',k[2])==b'0';self.hold(p,sh[0],False)
        assert [p.read() for _ in range(3)]==[b'OK']*3;assert q.must('GET',k[2])==b'1'
        self.send(q,('SET',k[1],2),('SET',k[0],2));assert q.read()==q.read()==b'OK'
        assert [r.must('GET',k[i]) for i in (1,0,2)]==[b'2',b'2',b'1']
        await_count(self.ctl,0);self.row('3x3-chain',target=0)

    def waits(self):
        k,_=self.keys();p,q,r,t=self.conn(),self.conn(),self.conn(),self.conn()
        p.must('SET',k[0],1)
        assert q.must('GET',k[0])==b'1';self.row('out-of-band',target=0)
        assert q.must('GET',k[0])==b'1';self.row('cross-connection-CoRR/RYOW',target=0)
        q.must('SET',k[1],1);assert r.must('GET',k[1])==r.must('GET',k[0])==b'1'
        self.row('WRC',target=0)
        assert p.must('GET',k[1])==q.must('GET',k[0])==b'1';self.row('SB-waits',target=0)
        assert r.must('GET',k[0])==t.must('GET',k[1])==b'1'
        assert r.must('GET',k[1])==t.must('GET',k[0])==b'1';self.row('IRIW-waits',target=0)

    @contextmanager
    def m_held(self):
        # A failed idle check must not leave later probes on this boot parked.
        self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
        try:
            yield
        finally:
            self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'off')

    def m_and_idle(self):
        k, _ = self.keys(); p = self.conn()
        for key in k: self.ctl.must('SET', key, 0)
        with self.m_held():
            before = counters(self.ctl)
            self.send(p, ('MSET', k[0], 1, k[1], 1), ('SET', k[2], 1), ('GET', k[2]))
            self.until(lambda: counters(self.ctl)['strict_order_m_drawn'] > before['strict_order_m_drawn'], 'MSET precise X')
            await_count(self.ctl, 2)
            assert self.ctl.must('GET', k[0]) == self.ctl.must('GET', k[2]) == b'0'
            self.quiet(p)
            def ticks():
                values = Path(f'/proc/{self.pid}/stat').read_text().rsplit(')', 1)[1].split()
                return int(values[11]) + int(values[12])
            tasks = task_ticks(self.pid)
            start = ticks(); begin = time.monotonic(); time.sleep(1.0)
            elapsed = time.monotonic()-begin; cpu = (ticks()-start)/os.sysconf('SC_CLK_TCK')
            assert cpu < .25, ('owner/IO spun during M hold', cpu, elapsed, task_deltas(self.pid, tasks))
        assert p.read() == p.read() == b'OK'; assert p.read() == b'1'
        await_count(self.ctl, 0)
        self.row('M-gate/R/MSET/R6/idle', target=0, seconds=elapsed, process_cpu_seconds=cpu)
        # A plain overwrite on retained records must also hold its own reply.
        with self.m_held():
            before = counters(self.ctl)['strict_order_m_drawn']
            self.send(p, ('MSET', k[0], 2, k[1], 2))
            self.until(lambda: counters(self.ctl)['strict_order_m_drawn'] > before, 'retained record write')
            q=self.conn(); q.raw(_lib.encode('SET', k[0], 3))
            self.until(lambda: counters(self.ctl)['strict_order_m_drawn'] > before+1, 'plain SET precise X')
            self.quiet(q)
            assert self.ctl.must('GET', k[0]) == b'1'
        assert p.read() == q.read() == b'OK'
        assert self.ctl.must('GET', k[0]) == b'3'
        self.row('R/plain-SET/MVCC/out-of-band', target=0)
        k,_=self.keys();p,q,r=self.conn(),self.conn(),self.conn()
        for key in k:self.ctl.must('SET',key,0)
        with self.m_held():
            before=counters(self.ctl)['strict_order_m_drawn']
            self.send(p,('MSET',k[0],1,k[2],1))
            self.until(lambda:counters(self.ctl)['strict_order_m_drawn']>before,'WRC versioned x')
            self.send(q,('INCR',k[0]))
            self.until(lambda:counters(self.ctl)['strict_order_m_drawn']>before+1,'WRC RMW precise X')
            self.quiet(q);assert r.must('GET',k[0])==b'0'
        assert p.read()==b'OK' and q.read()==2
        q.must('SET',k[1],1)
        assert r.must('GET',k[1])==b'1' and r.must('GET',k[0])==b'2'
        self.row('WRC-RMW-MVCC',target=0)

    def exec_watch_publish(self):
        k, sh = self.keys(); p, watcher = self.conn(), self.conn()
        for key in k: self.ctl.must('SET', key, 0)
        self.hold(p, sh[0], True)
        self.send(p, ('SET', k[0], 1), ('MULTI',), ('SET', k[1], 1), ('EXEC',), ('PUBLISH', k[2], 'event'))
        await_count(self.ctl, 1); time.sleep(.03)
        assert self.ctl.must('GET', k[1]) == b'0'
        self.hold(p, sh[0], False)
        assert [p.read() for _ in range(5)] == [b'OK', b'OK', b'QUEUED', [b'OK'], 0]
        self.row('A/EXEC/PUBLISH', target=0)
        watcher.must('WATCH', k[0]); self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
        before = counters(self.ctl)['strict_order_m_drawn']
        self.send(p, ('MSET', k[0], 2, k[1], 2))
        self.until(lambda: counters(self.ctl)['strict_order_m_drawn'] > before, 'WATCH mutation')
        time.sleep(.03)
        self.send(watcher, ('MULTI',), ('GET', k[0]), ('EXEC',))
        assert watcher.read() == b'OK'; assert watcher.read() == b'QUEUED'
        self.quiet(watcher)
        self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'off')
        assert watcher.read() is None; assert p.read() == b'OK'
        self.row('W/WATCH-abort', target=0)
        watcher.must('WATCH',k[0]);cid=watcher.must('CLIENT','ID')
        p.must('SET',k[0],3);watcher.close()
        self.until(lambda:('id='+str(cid)+' ').encode() not in self.ctl.must('CLIENT','LIST'),
                   'dirty WATCH connection close')
        for _ in range(8):
            assert self.ctl.must('PING')==b'PONG';time.sleep(.002)
        self.row('W/dirty-WATCH-disconnect',target=0)

    def blocking(self):
        k, _ = self.keys(); p, consumer = self.conn(), self.conn()
        self.ctl.must('LPUSH', k[0], 'seed'); self.ctl.must('LPOP', k[0])
        self.ctl.must('SET', k[1], 0)
        consumer.raw(_lib.encode('BLPOP', k[0], 0))
        self.until(lambda: b'blocked_clients:1\r\n' in self.ctl.must('INFO', 'clients'), 'blocking consumer')
        self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'on')
        before = counters(self.ctl)['strict_order_m_drawn']
        self.send(p, ('MULTI',), ('LPUSH', k[0], 'value'), ('SET', k[1], 1), ('EXEC',))
        assert [p.read() for _ in range(3)] == [b'OK', b'QUEUED', b'QUEUED']
        self.until(lambda: counters(self.ctl)['strict_order_m_drawn'] > before, 'atomic LPUSH')
        self.quiet(consumer)
        self.ctl.must('DEBUG', 'STRICT-M-HOLD', 'off')
        assert p.read() == [1, b'OK']
        assert consumer.read() == [k[0].encode(), b'value']
        self.row('R3/blocking-M-cut-and-wake', target=0)

    def chain(self):
        k, sh = self.keys(); p=self.conn(); self.hold(p, sh[0], True)
        self.send(p, *[('SET', k[i%3], i) for i in range(64)])
        await_count(self.ctl, 64); self.hold(p, sh[0], False)
        assert [p.read() for _ in range(64)] == [b'OK']*64
        await_count(self.ctl, 0); self.row('64-write-chain')

    def r3_reads(self):
        k,_=self.keys();p=self.conn()
        assert self.ctl.must('PFADD',k[0],'old')==1
        # Leave the old cardinality cache invalid, so PFCOUNT must compute it.
        self.ctl.must('DEBUG','STRICT-M-HOLD','on')
        before=counters(self.ctl)['strict_order_m_drawn']
        p.raw(_lib.encode('EVAL','redis.call("PFADD",KEYS[1],"new");return redis.call("SET",KEYS[2],"1")',2,k[0],k[1]))
        self.until(lambda:counters(self.ctl)['strict_order_m_drawn']>before,'writing cross-shard script X')
        assert self.ctl.must('PFCOUNT',k[0])==1,'PFCOUNT reads the M cut'
        self.quiet(p);self.ctl.must('DEBUG','STRICT-M-HOLD','off');assert p.read()==b'OK'
        assert self.ctl.must('PFCOUNT',k[0])==2,'old-cut cache fill must preserve newer HLL'
        self.row('R3/PFCOUNT-cut-preserves-newer-version',target=0)
        self.ctl.must('FLUSHDB')
        self.ctl.must('DEBUG','STRICT-M-HOLD','on');before=counters(self.ctl)['strict_order_m_drawn']
        p.raw(_lib.encode('MSET',k[0],1,k[1],1))
        self.until(lambda:counters(self.ctl)['strict_order_m_drawn']>before,'invisible RANDOMKEY population')
        assert self.ctl.must('RANDOMKEY') is None,'RANDOMKEY cannot expose an unperformed group'
        self.ctl.must('DEBUG','STRICT-M-HOLD','off');assert p.read()==b'OK'
        assert self.ctl.must('RANDOMKEY') in [k[0].encode(),k[1].encode()]
        self.row('R3/RANDOMKEY-cut',target=0)

    def run(self):
        self.ids = {}
        try:
            self.gate(); self.writer_litmus(); self.waits(); self.allowed(); self.m_and_idle(); self.exec_watch_publish(); self.blocking(); self.r3_reads(); self.chain()
            final = counters(self.ctl)
            assert final['strict_order_m'] == final['strict_order_m_drawn']
            return dict(status='PASS', rows=self.rows, final=final)
        finally:
            for c in self.connections: c.close()

    def local_models(self):
        self.ids={}
        def stats():return _lib.info(self.ctl,'server','stats')
        try:
            assert stats()['read_local']=='1'
            for mvcc in (False,True):
                k,sh=self.keys();p,q=self.conn(),self.conn()
                for key in k:self.ctl.must('SET',key,0)
                before=stats()
                if mvcc:
                    self.ctl.must('DEBUG','STRICT-M-HOLD','on');drawn=counters(self.ctl)['strict_order_m_drawn']
                    self.send(p,('MSET',k[0],1,k[2],1),('SET',k[1],1))
                    self.until(lambda:counters(self.ctl)['strict_order_m_drawn']>drawn,'local MP records')
                    await_count(self.ctl,1)
                else:
                    self.hold(p,sh[0],True);self.send(p,('SET',k[0],1),('SET',k[1],1));await_count(self.ctl,2)
                assert q.must('GET',k[1])==q.must('GET',k[0])==b'0'
                observed=stats()
                assert int(observed['read_local_hits'])>int(before['read_local_hits']),'clean local read must arm'
                if mvcc:
                    assert int(observed['read_local_fallback_atomic_pending'])>int(before['read_local_fallback_atomic_pending']),'record refusal must arm'
                    self.ctl.must('DEBUG','STRICT-M-HOLD','off')
                else:self.hold(p,sh[0],False)
                assert p.read()==p.read()==b'OK';await_count(self.ctl,0)
                assert q.must('GET',k[1])==q.must('GET',k[0])==b'1'
                self.row('MP'+('-MVCC' if mvcc else '')+'-local',target=0)
                k,sh=self.keys();p,seed=self.conn(),self.conn()
                for key in k:self.ctl.must('SET',key,0)
                if mvcc:
                    self.ctl.must('DEBUG','STRICT-M-HOLD','on');drawn=counters(self.ctl)['strict_order_m_drawn']
                    self.send(seed,('MSET',k[0],1,k[2],1))
                    self.until(lambda:counters(self.ctl)['strict_order_m_drawn']>drawn,'RYOW retained versions')
                    drawn=counters(self.ctl)['strict_order_m_drawn']
                    self.send(p,('SET',k[0],2),('GET',k[0]))
                    self.until(lambda:counters(self.ctl)['strict_order_m_drawn']>drawn,'RYOW overwrite precise X')
                    self.quiet(p);self.ctl.must('DEBUG','STRICT-M-HOLD','off');assert seed.read()==b'OK'
                else:
                    self.hold(p,sh[0],True);self.send(p,('SET',k[0],1),('GET',k[0]));await_count(self.ctl,2)
                    self.hold(p,sh[0],False)
                assert p.read()==b'OK' and p.read()==(b'2' if mvcc else b'1');await_count(self.ctl,0)
                self.row('same-connection-RYOW'+('-MVCC' if mvcc else '')+'-local',target=0)
            return dict(status='PASS',rows=self.rows,final=counters(self.ctl))
        finally:
            for c in self.connections:c.close()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary',required=True);p.add_argument('--output',required=True)
    p.add_argument('--cores',default='0-7');p.add_argument('--port',type=int,default=37010)
    p.add_argument('--reorder',type=int,default=0);p.add_argument('--net',choices=('epoll','uring'),default='epoll')
    p.add_argument('--local-only',action='store_true',help='four model read-local/refusal schedules')
    a=p.parse_args();out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    args=['--port',a.port,'--shards',16,'--thread-mode','1s','--strict-order',1,'--atomic',1,
          '--read-local',int(a.local_only),'--reorder',a.reorder,'--net-io',a.net,'--key-lb',0,'--client-lb',0,
          '--save','','--enable-debug-command','yes']
    with launch(Path(a.binary).resolve(),args,a.cores,out,a.port) as proc:
        witness=Witnesses(a.port,proc.pid)
        result=witness.local_models() if a.local_only else witness.run()
    (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')


if __name__=='__main__':main()
