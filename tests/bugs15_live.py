#!/usr/bin/env python3
"""BUGS15 items 2 and 3 live checks: FLUSHALL/FLUSHDB and RANDOMKEY/KEYS beside a multi-key write load.

One server image (strict engine unless --strict 0), CPU-pinned, booted with LC_ALL=C and stopped by its
PID. Load: quickab's multi-key cell through sect-respgen (MGET:MSET 1:1, 32 keys, 4194304 keys of 256
bytes, 256 connections, pipeline 8, closed loop; the strict10eff char1 specs), the load under which
FLUSHALL waited until the load stopped (20-24 s) and a strict RANDOMKEY took ~165 ms. Phases:
  preload  respgen preload of every key
  random   --seconds of load; RANDOMKEY every 50 ms on one persistent connection: every reply a key,
           within --random-bound-ms (strict engine; the default engine's are reported); one KEYS of a
           pattern that matches nothing at half time: its time is reported and the writers must not be
           held past its walk (every 0.1 s INFO stats window that starts >= 0.2 s after its reply keeps
           >= --keys-recover of the load's mean rate before it)
  flush    --seconds of load; once per second on one persistent connection SET bugs15:own:<i>, then
           FLUSHALL or FLUSHDB (alternating) pipelined with EXISTS bugs15:own:<i>: the FLUSH reply within
           --flush-bound-ms and the EXISTS answers 0 (the connection's order: the FLUSH covers its own
           earlier write); the load keeps running (no respgen connection dies or times out)
  small    a second boot of the same image without load: RANDOMKEY of the empty database is nil; with
           --small-keys keys, --small-draws RANDOMKEYs return every key; after DEL of all, nil again
Passes when every check passes. Writes OUTPUT/result.json.
negative-control: the image before bugs15 (FLUSH replies only when the load stops; strict RANDOMKEY
walks every key under claims).
"""
import argparse, json, os, socket, subprocess, sys, threading, time
from pathlib import Path

# The multi-key load generator (respgen) and its spec directory are not part of this repository: pass
# --respgen and --spec-dir, or set TOMOKV_RESPGEN and TOMOKV_RESPGEN_SPECS.
SPEC_DIR = os.environ.get('TOMOKV_RESPGEN_SPECS')
RESPGEN = os.environ.get('TOMOKV_RESPGEN')


def resp(*args):
    out = b'*%d\r\n' % len(args)
    for a in args:
        a = a if isinstance(a, bytes) else str(a).encode()
        out += b'$%d\r\n%s\r\n' % (len(a), a)
    return out


def read_reply(f):
    line = f.readline()
    if not line:
        raise OSError('connection closed')
    t = line[:1]
    if t in (b'+', b':'):
        return line[1:-2].decode()
    if t == b'-':
        return ('ERR', line[1:-2].decode())
    if t == b'$':
        n = int(line[1:])
        return None if n < 0 else f.read(n + 2)[:-2].decode(errors='replace')
    if t == b'*':
        n = int(line[1:])
        return None if n < 0 else [read_reply(f) for _ in range(n)]
    raise RuntimeError('bad reply %r' % line)


class Conn:
    def __init__(self, port, timeout):
        self.s = socket.create_connection(('127.0.0.1', port), timeout=timeout)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.f = self.s.makefile('rb')

    def call(self, *args):
        self.s.sendall(resp(*args))
        return read_reply(self.f)

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


def cpu_set(text):
    out = set()
    for part in text.split(','):
        lo, _, hi = part.partition('-')
        out.update(range(int(lo), int(hi or lo) + 1))
    return out


def pct(values, q):
    if not values:
        return None
    s = sorted(values)
    return s[min(len(s) - 1, int(q * (len(s) - 1) + 0.5))]


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='64-79', help='server CPUs (16 owners)')
    p.add_argument('--client-cores', default='80-111,208-239', help='respgen CPUs')
    p.add_argument('--sampler-cores', default='110-111', help='this script CPUs')
    p.add_argument('--port', type=int, default=22560)
    p.add_argument('--strict', default='1')
    p.add_argument('--net', default='uring')
    p.add_argument('--seconds', type=int, default=12)
    p.add_argument('--pipeline', type=int, default=8)
    p.add_argument('--phases', default='random,flush,small')
    p.add_argument('--random-bound-ms', type=float, default=10.0)
    p.add_argument('--flush-bound-ms', type=float, default=100.0)
    p.add_argument('--keys-recover', type=float, default=0.5)
    p.add_argument('--small-keys', type=int, default=16)
    p.add_argument('--small-draws', type=int, default=4000)
    p.add_argument('--reply-timeout', type=float, default=60.0)
    p.add_argument('--spec-dir', default=SPEC_DIR)
    p.add_argument('--respgen', default=RESPGEN)
    a = p.parse_args()
    if not a.respgen or not a.spec_dir:
        p.error('the load generator is external: pass --respgen and --spec-dir '
                '(or set TOMOKV_RESPGEN and TOMOKV_RESPGEN_SPECS)')
    os.sched_setaffinity(0, cpu_set(a.sampler_cores))
    out = a.output
    out.mkdir(parents=True, exist_ok=True)
    phases = a.phases.split(',')
    strict = a.strict == '1'
    specs = {}
    for name in ('preload', 'measure'):
        s = json.load(open(f'{a.spec_dir}/{name}.SPEC.json'))
        s['target']['port'] = a.port
        s['cpus'] = a.client_cores
        if name == 'measure':
            s['pipeline'] = a.pipeline
            s['duration_s'] = float(a.seconds)
        specs[name] = s
    env = dict(os.environ, LC_ALL='C')
    checks, results = [], {}

    def check(name, ok, **detail):
        checks.append(dict(check=name, status='PASS' if ok else 'FAIL', **detail))
        print('PASS' if ok else 'FAIL', name, json.dumps(detail)[:400], flush=True)

    def boot(tag):
        data = out / f'data-{tag}'
        data.mkdir(exist_ok=True)
        cmd = ['taskset', '-c', a.cores, a.binary, '--port', str(a.port), '--bind', '127.0.0.1',
               '--thread-mode', '1s', '--read-local', '0', '--reorder', '0', '--atomic', '1', '--wb-policy', '2',
               '--wb-small-pipe', '64', '--wb-complete-visits', '3', '--shards', '-1', '--net-io', a.net,
               '--flip-auto', '0', '--tcp-backlog', '4096', '--save', '', '--appendonly', 'no', '--tls-port',
               '0', '--maxmemory', '0', '--maxmemory-policy', 'noeviction', '--protected-mode', 'no', '--dir',
               str(data), '--databases', '1', '--strict-order', a.strict]
        log = open(out / f'server-{tag}.log', 'w')
        proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, env=env)
        deadline = time.time() + 60
        while time.time() < deadline:
            if proc.poll() is not None:
                raise SystemExit(f'server exited early: {proc.returncode}')
            try:
                c = Conn(a.port, 2)
                if c.call('PING') == 'PONG':
                    c.close()
                    return proc, log
                c.close()
            except OSError:
                pass
            time.sleep(0.1)
        proc.kill()
        raise SystemExit('server did not become ready')

    def stop(proc, log, tag):
        if proc.poll() is None:
            proc.terminate()  # its own PID
            try:
                proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        log.close()
        check(f'{tag}-server-stopped', proc.returncode is not None, returncode=proc.returncode)

    def respgen_start(mode, spec, tag):
        path = out / f'{tag}.SPEC.json'
        path.write_text(json.dumps(spec))
        fh = open(out / f'{tag}.log', 'w')
        return subprocess.Popen(['taskset', '-c', a.client_cores, a.respgen, mode, '--spec', str(path), '--out',
                                 str(out / f'{tag}.json')], stdout=fh, stderr=subprocess.STDOUT, env=env), fh

    def load_summary(tag):
        r = json.load(open(out / f'{tag}.json'))
        windows = [w['completed'] for w in r['windows']]
        deaths = sum(sum(v.values()) for v in r['connection_deaths'].values())
        timeouts = sum(w['errors'].get('timeout', 0) for w in r['windows'])
        return dict(windows_k=[round(x / 1000) for x in windows], deaths=deaths, timeouts=timeouts)

    def stats_thread(stop_event, sink):
        c = Conn(a.port, a.reply_timeout)
        t0 = time.time()
        nxt = t0
        try:
            while not stop_event.is_set():
                nxt += 0.1
                t = time.time()
                body = c.call('INFO', 'stats')
                for ln in body.split('\r\n'):
                    if ln.startswith('total_commands_processed:'):
                        sink.append((t, time.time(), int(ln.split(':')[1])))
                time.sleep(max(0.0, nxt - time.time()))
        finally:
            c.close()

    if 'random' in phases or 'flush' in phases:
        proc, log = boot('load')
        try:
            pre, fh = respgen_start('preload', specs['preload'], 'preload')
            rc = pre.wait()
            fh.close()
            check('preload', rc == 0, rc=rc)
            if 'random' in phases:
                stats, stop_event = [], threading.Event()
                th = threading.Thread(target=stats_thread, args=(stop_event, stats), daemon=True)
                gen, fh = respgen_start('run', specs['measure'], 'random-load')
                time.sleep(1.0)
                th.start()
                c = Conn(a.port, a.reply_timeout)
                lat, replies, keys_rec, get_lat, get_idle, rk_idle = [], [], None, [], [], []
                t_end = time.time() + a.seconds - 2.0
                t_keys = time.time() + (a.seconds - 2.0) / 2
                while time.time() < t_end:
                    if keys_rec is None and time.time() >= t_keys:
                        k0 = time.time()
                        r = c.call('KEYS', 'bugs15-nomatch:*')
                        keys_rec = dict(sent=k0, replied=time.time(), ms=round((time.time() - k0) * 1000, 3),
                                        reply_items=len(r) if isinstance(r, list) else repr(r))
                        continue
                    # Reference: a point read on the same connection; each sample alternates which
                    # of the two is the first request after the connection's 50 ms idle gap.
                    get_first = len(lat) % 2 == 1 and replies and isinstance(replies[-1], str)
                    if get_first:
                        t0 = time.time()
                        c.call('GET', replies[-1])
                        get_lat.append((time.time() - t0) * 1000)
                        get_idle.append(get_lat[-1])
                    t0 = time.time()
                    r = c.call('RANDOMKEY')
                    lat.append((time.time() - t0) * 1000)
                    replies.append(r)
                    if not get_first:
                        rk_idle.append(lat[-1])
                        if isinstance(r, str) and r:
                            t0 = time.time()
                            c.call('GET', r)
                            get_lat.append((time.time() - t0) * 1000)
                    time.sleep(0.05)
                c.close()
                rc = gen.wait()
                fh.close()
                stop_event.set()
                th.join(timeout=5)
                load = load_summary('random-load')
                keyed = [r for r in replies if isinstance(r, str) and r]
                res = dict(samples=len(lat), max_ms=round(max(lat), 3) if lat else None,
                           p50_ms=round(pct(lat, 0.5), 3) if lat else None,
                           p99_ms=round(pct(lat, 0.99), 3) if lat else None,
                           nil_or_error=len(replies) - len(keyed), load=load, keys=keys_rec,
                           get_reference=dict(samples=len(get_lat),
                                              max_ms=round(max(get_lat), 3) if get_lat else None,
                                              p50_ms=round(pct(get_lat, 0.5), 3) if get_lat else None,
                                              p99_ms=round(pct(get_lat, 0.99), 3) if get_lat else None,
                                              first_after_idle_p50_ms=round(pct(get_idle, 0.5), 3) if get_idle else None,
                                              first_after_idle_max_ms=round(max(get_idle), 3) if get_idle else None),
                           randomkey_first_after_idle=dict(
                               p50_ms=round(pct(rk_idle, 0.5), 3) if rk_idle else None,
                               max_ms=round(max(rk_idle), 3) if rk_idle else None))
                # Writers held past the KEYS walk: 0.1 s windows starting >= 0.2 s after its reply.
                if keys_rec and len(stats) > 3:
                    rates = []
                    for (t1, _, c1), (t2, _, c2) in zip(stats, stats[1:]):
                        rates.append((t1, t2, (c2 - c1) / max(1e-6, t2 - t1)))
                    before = [r for t1, t2, r in rates if t2 <= keys_rec['sent']]
                    during = [r for t1, t2, r in rates if t1 >= keys_rec['sent'] and t2 <= keys_rec['replied']]
                    after = [r for t1, t2, r in rates if t1 >= keys_rec['replied'] + 0.2]
                    base = sum(before) / len(before) if before else None
                    res['keys_rates'] = dict(before_mean=round(base) if base else None,
                                             during=[round(x) for x in during],
                                             after_first=[round(x) for x in after[:5]],
                                             after_min=round(min(after)) if after else None)
                    recovered = bool(base and after and min(after[:5]) >= a.keys_recover * base)
                    check('random-keys-writers-not-held-past-walk', recovered, keys_ms=keys_rec['ms'],
                          **res['keys_rates'])
                results['random'] = res
                check('random-load-alive', rc == 0 and load['deaths'] == 0 and load['timeouts'] == 0,
                      rc=rc, deaths=load['deaths'], timeouts=load['timeouts'])
                check('random-every-reply-a-key', res['nil_or_error'] == 0 and res['samples'] > 20,
                      samples=res['samples'], nil_or_error=res['nil_or_error'])
                if strict:
                    check('random-within-bound', res['max_ms'] is not None and res['max_ms'] <= a.random_bound_ms,
                          max_ms=res['max_ms'], p99_ms=res['p99_ms'], p50_ms=res['p50_ms'],
                          bound_ms=a.random_bound_ms, get_reference=res['get_reference'])
                else:
                    print('INFO random default engine', json.dumps(res)[:400], flush=True)
            if 'flush' in phases:
                gen, fh = respgen_start('run', specs['measure'], 'flush-load')
                time.sleep(1.5)
                c = Conn(a.port, a.reply_timeout)
                rows = []
                i = 0
                t_end = time.time() + a.seconds - 2.5
                while time.time() < t_end:
                    cmd = 'FLUSHALL' if i % 2 == 0 else 'FLUSHDB'
                    own = f'bugs15:own:{i}'
                    set_reply = c.call('SET', own, 'x')
                    t0 = time.time()
                    c.s.sendall(resp(cmd) + resp('EXISTS', own))
                    flush_reply = read_reply(c.f)
                    flush_ms = (time.time() - t0) * 1000
                    exists = read_reply(c.f)
                    rows.append(dict(i=i, cmd=cmd, set=set_reply, reply=flush_reply, ms=round(flush_ms, 3),
                                     exists=exists, t=round(t0, 3)))
                    print(json.dumps(rows[-1]), flush=True)
                    i += 1
                    time.sleep(max(0.0, 1.0 - (time.time() - t0)))
                c.close()
                rc = gen.wait()
                fh.close()
                load = load_summary('flush-load')
                results['flush'] = dict(rows=rows, load=load)
                ms = [r['ms'] for r in rows]
                check('flush-replies-ok', bool(rows) and all(r['reply'] == 'OK' and r['set'] == 'OK' for r in rows),
                      n=len(rows))
                check('flush-within-bound', bool(rows) and max(ms) <= a.flush_bound_ms, max_ms=max(ms) if ms else None,
                      all_ms=ms, bound_ms=a.flush_bound_ms)
                check('flush-covers-own-earlier-write', all(r['exists'] == '0' for r in rows),
                      exists=[r['exists'] for r in rows])
                check('flush-load-alive', rc == 0 and load['deaths'] == 0 and load['timeouts'] == 0, rc=rc,
                      deaths=load['deaths'], timeouts=load['timeouts'])
        finally:
            stop(proc, log, 'load')
    if 'small' in phases:
        proc, log = boot('small')
        try:
            c = Conn(a.port, a.reply_timeout)
            empty = c.call('RANDOMKEY')
            names = [f'bugs15:small:{j}' for j in range(a.small_keys)]
            for k in names:
                c.call('SET', k, 'v')
            counts = {k: 0 for k in names}
            other = 0
            for _ in range(a.small_draws):
                r = c.call('RANDOMKEY')
                if r in counts:
                    counts[r] += 1
                else:
                    other += 1
            c.call('DEL', *names)
            empty2 = c.call('RANDOMKEY')
            c.close()
            results['small'] = dict(empty=empty, empty_after=empty2, counts=counts, other=other)
            check('small-empty-nil', empty is None, reply=empty)
            check('small-every-key-returned', other == 0 and min(counts.values()) > 0,
                  min=min(counts.values()), max=max(counts.values()), other=other,
                  expected=round(a.small_draws / a.small_keys))
            check('small-empty-after-del-nil', empty2 is None, reply=empty2)
        finally:
            stop(proc, log, 'small')
    status = 'PASS' if checks and all(c['status'] == 'PASS' for c in checks) else 'FAIL'
    (out / 'result.json').write_text(json.dumps(dict(status=status, binary=a.binary, strict=a.strict,
                                                     net=a.net, checks=checks, results=results), indent=1))
    print(status, flush=True)
    return 0 if status == 'PASS' else 1


if __name__ == '__main__':
    sys.exit(main())
