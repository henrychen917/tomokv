#!/usr/bin/env python3
"""FIN18 item 2 live check: RANDOMKEY beside a multi-key atomic write load (default engine unless --strict 1).

One server image, CPU-pinned, booted with LC_ALL=C (bugs15_live's flags: 1s, read-local 0, reorder 0, atomic 1,
io_uring, no persistence, one database) and stopped by its PID. Load: bugs15_live's multi-key cell through
sect-respgen (MGET:MSET 1:1, 32 keys, 4194304 keys of 256 bytes, 256 connections, closed loop, pipeline
--pipeline; the strict10eff char1 specs). Phases:
  preload  respgen preload of every key
  load     four load runs of --seconds each in the order base, probe, probe, base. A probe run adds --probe-conns
           connections that each send one RANDOMKEY every --probe-gap-ms (fixed schedule, one request at a
           time) from 1.5 s after the load starts until 1.5 s before it ends. Checks: every reply a key; RANDOMKEY
           p99 (both probe runs together) <= --p99-bound-ms; the load rate of the probe runs (mean completed/s of
           the respgen windows the probes covered) >= (1 - --load-tolerance) x the base runs' rate over the same
           windows; no respgen connection dies or times out
  small    a second boot without load: RANDOMKEY of the empty database is nil; --small-keys keys, --small-draws
           RANDOMKEYs return only those keys, every one of them, uniformly (chi-square below the p = 0.001 critical
           value); the same draws again while one more connection rewrites all the keys with one MSET in a loop
           (cross-shard atomic groups: the owners hold version records, the path this lane changed); after DEL of
           all, nil again
Writes OUTPUT/result.json; exit 0 when every check passes.
negative-control: the image before fin18 (bins/final17-rel-86ca56d3): under version records its default engine
walks the drawn shard 256 slots per owner pass while holding that owner's inbox (RANDOMKEY ~20 ms, load collapse).
"""
import argparse, json, os, socket, subprocess, sys, threading, time
from pathlib import Path

# The multi-key load generator (respgen) and its spec directory are not part of this repository: pass
# --respgen and --spec-dir, or set TOMOKV_RESPGEN and TOMOKV_RESPGEN_SPECS.
SPEC_DIR = os.environ.get('TOMOKV_RESPGEN_SPECS')
RESPGEN = os.environ.get('TOMOKV_RESPGEN')
# chi-square critical values at p = 0.001 by degrees of freedom (k - 1)
CHI2_001 = {7: 24.32, 15: 37.70, 31: 61.10, 63: 103.4}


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


def chi2(counts):
    n = sum(counts)
    e = n / len(counts)
    return sum((c - e) ** 2 / e for c in counts)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='64-79', help='server CPUs (16 owners)')
    p.add_argument('--client-cores', default='80-111,208-239', help='respgen CPUs')
    p.add_argument('--sampler-cores', default='110-111', help='this script (probe connections) CPUs')
    p.add_argument('--port', type=int, default=22560)
    p.add_argument('--strict', default='0')
    p.add_argument('--net', default='uring')
    p.add_argument('--seconds', type=int, default=12)
    p.add_argument('--pipeline', type=int, default=1)
    p.add_argument('--phases', default='load,small')
    p.add_argument('--probe-conns', type=int, default=2)
    p.add_argument('--probe-gap-ms', type=float, default=50.0)
    p.add_argument('--p99-bound-ms', type=float, default=5.0)
    p.add_argument('--load-tolerance', type=float, default=0.05)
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
        print('PASS' if ok else 'FAIL', name, json.dumps(detail)[:600], flush=True)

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
        (out / f'server-{tag}.pid').write_text(f'{proc.pid}\n')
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

    def load_summary(tag, lo, hi):
        r = json.load(open(out / f'{tag}.json'))
        windows = [w['completed'] for w in r['windows']]
        deaths = sum(sum(v.values()) for v in r['connection_deaths'].values())
        timeouts = sum(w['errors'].get('timeout', 0) for w in r['windows'])
        covered = windows[lo:hi]
        rate = sum(covered) / len(covered) if covered else None
        return dict(windows_k=[round(x / 1000, 1) for x in windows], covered=[lo, hi],
                    rate=round(rate) if rate else None, deaths=deaths, timeouts=timeouts)

    def probe(idx, t_start, t_end, sink):
        c = Conn(a.port, a.reply_timeout)
        gap = a.probe_gap_ms / 1000.0
        nxt = t_start + idx * gap / max(1, a.probe_conns)
        try:
            while True:
                now = time.time()
                if nxt > now:
                    time.sleep(nxt - now)
                if time.time() >= t_end:
                    break
                t0 = time.perf_counter()
                r = c.call('RANDOMKEY')
                sink.append(((time.perf_counter() - t0) * 1000.0, r, idx))
                nxt += gap
        finally:
            c.close()

    if 'load' in phases:
        proc, log = boot('load')
        try:
            pre, fh = respgen_start('preload', specs['preload'], 'preload')
            rc = pre.wait()
            fh.close()
            check('preload', rc == 0, rc=rc)
            # windows covered by the probes: [2, seconds - 1) (1 s windows; probes from 1.5 s to seconds - 1.5 s)
            lo, hi = 2, max(3, a.seconds - 1)
            runs = []
            samples = []
            for i, kind in enumerate(('base', 'probe', 'probe', 'base')):
                tag = f'run{i + 1}-{kind}'
                gen, fh = respgen_start('run', specs['measure'], tag)
                t_begin = time.time()
                sink = []
                if kind == 'probe':
                    t_start, t_end = t_begin + 1.5, t_begin + a.seconds - 1.5
                    ths = [threading.Thread(target=probe, args=(j, t_start, t_end, sink), daemon=True)
                           for j in range(a.probe_conns)]
                    for th in ths:
                        th.start()
                    for th in ths:
                        th.join(timeout=a.seconds + a.reply_timeout)
                rc = gen.wait()
                fh.close()
                summ = load_summary(tag, lo, hi)
                summ.update(tag=tag, kind=kind, rc=rc)
                if kind == 'probe':
                    lat = [x[0] for x in sink]
                    summ['randomkey'] = dict(samples=len(sink),
                                             p50_ms=round(pct(lat, 0.5), 3) if lat else None,
                                             p99_ms=round(pct(lat, 0.99), 3) if lat else None,
                                             max_ms=round(max(lat), 3) if lat else None,
                                             nil_or_error=sum(1 for x in sink if not isinstance(x[1], str) or not x[1]))
                    samples += sink
                runs.append(summ)
                print(json.dumps(summ)[:800], flush=True)
            with open(out / 'randomkey-samples.jsonl', 'w') as fh:
                for ms, r, idx in samples:
                    fh.write(json.dumps(dict(ms=round(ms, 4), conn=idx, reply=r if isinstance(r, str) else repr(r))) + '\n')
            lat = [x[0] for x in samples]
            base = [r['rate'] for r in runs if r['kind'] == 'base' and r['rate']]
            probed = [r['rate'] for r in runs if r['kind'] == 'probe' and r['rate']]
            base_rate = sum(base) / len(base) if base else None
            probe_rate = sum(probed) / len(probed) if probed else None
            res = dict(runs=runs, samples=len(samples),
                       p50_ms=round(pct(lat, 0.5), 3) if lat else None,
                       p99_ms=round(pct(lat, 0.99), 3) if lat else None,
                       p999_ms=round(pct(lat, 0.999), 3) if lat else None,
                       max_ms=round(max(lat), 3) if lat else None,
                       base_rate=round(base_rate) if base_rate else None,
                       probe_rate=round(probe_rate) if probe_rate else None,
                       ratio=round(probe_rate / base_rate, 4) if base_rate and probe_rate else None)
            results['load'] = res
            check('load-alive', all(r['rc'] == 0 and r['deaths'] == 0 and r['timeouts'] == 0 for r in runs),
                  rcs=[r['rc'] for r in runs], deaths=[r['deaths'] for r in runs],
                  timeouts=[r['timeouts'] for r in runs])
            keyed = [x for x in samples if isinstance(x[1], str) and x[1]]
            expect = 2 * a.probe_conns * (a.seconds - 3) * 1000.0 / a.probe_gap_ms
            check('randomkey-every-reply-a-key', len(keyed) == len(samples) and len(samples) >= 0.5 * expect,
                  samples=len(samples), keyed=len(keyed), expected_about=round(expect))
            check('randomkey-p99-within-bound', res['p99_ms'] is not None and res['p99_ms'] <= a.p99_bound_ms,
                  p50_ms=res['p50_ms'], p99_ms=res['p99_ms'], max_ms=res['max_ms'], bound_ms=a.p99_bound_ms)
            check('load-within-tolerance-of-no-probe-runs',
                  res['ratio'] is not None and res['ratio'] >= 1.0 - a.load_tolerance,
                  base_rate=res['base_rate'], probe_rate=res['probe_rate'], ratio=res['ratio'],
                  tolerance=a.load_tolerance, base_runs=base, probe_runs=probed)
        finally:
            stop(proc, log, 'load')
    if 'small' in phases:
        proc, log = boot('small')
        try:
            c = Conn(a.port, a.reply_timeout)
            empty = c.call('RANDOMKEY')
            names = [f'fin18:small:{j}' for j in range(a.small_keys)]
            for k in names:
                c.call('SET', k, 'v')

            def draws(label):
                counts = {k: 0 for k in names}
                other = []
                lat = []
                for _ in range(a.small_draws):
                    t0 = time.perf_counter()
                    r = c.call('RANDOMKEY')
                    lat.append((time.perf_counter() - t0) * 1000.0)
                    if r in counts:
                        counts[r] += 1
                    else:
                        other.append(r)
                vals = list(counts.values())
                stat = chi2(vals)
                crit = CHI2_001.get(len(vals) - 1)
                row = dict(counts=counts, other=len(other), other_sample=[repr(x) for x in other[:5]],
                           min=min(vals), max=max(vals), chi2=round(stat, 2), chi2_crit_p001=crit,
                           p50_ms=round(pct(lat, 0.5), 3), p99_ms=round(pct(lat, 0.99), 3))
                results[f'small-{label}'] = row
                check(f'small-{label}-only-these-keys', not other, other=len(other), sample=row['other_sample'])
                check(f'small-{label}-every-key-returned', min(vals) > 0, min=min(vals), max=max(vals),
                      expected=round(a.small_draws / a.small_keys))
                check(f'small-{label}-uniform', crit is None or stat <= crit, chi2=row['chi2'], crit_p001=crit)
                return row

            draws('quiet')
            # Version records on the owners: one more connection rewrites every key with one cross-shard MSET.
            stop_w = threading.Event()
            wcount = [0, 0]

            def writer():
                w = Conn(a.port, a.reply_timeout)
                args = []
                for k in names:
                    args += [k, 'w']
                try:
                    while not stop_w.is_set():
                        r = w.call('MSET', *args)
                        wcount[0] += 1
                        if r != 'OK':
                            wcount[1] += 1
                finally:
                    w.close()
            th = threading.Thread(target=writer, daemon=True)
            th.start()
            time.sleep(0.2)
            draws('records')
            stop_w.set()
            th.join(timeout=30)
            results['small-records']['writer_msets'] = wcount[0]
            check('small-records-writer-ran', wcount[0] > 100 and wcount[1] == 0, msets=wcount[0], errors=wcount[1])
            c.call('DEL', *names)
            empty2 = c.call('RANDOMKEY')
            c.close()
            results['small-empty'] = dict(empty=empty, empty_after=empty2)
            check('small-empty-nil', empty is None, reply=empty)
            check('small-empty-after-del-nil', empty2 is None, reply=empty2)
        finally:
            stop(proc, log, 'small')
    status = 'PASS' if checks and all(c['status'] == 'PASS' for c in checks) else 'FAIL'
    (out / 'result.json').write_text(json.dumps(dict(status=status, binary=a.binary, strict=a.strict,
                                                     net=a.net, pipeline=a.pipeline, checks=checks,
                                                     results=results), indent=1))
    print(status, flush=True)
    return 0 if status == 'PASS' else 1


if __name__ == '__main__':
    sys.exit(main())
