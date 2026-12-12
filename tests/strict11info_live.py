#!/usr/bin/env python3
"""STRICT11INFO live check: whole-store reads stay available on a loaded strict server.

One server image (strict engine unless --strict 0), CPU-pinned, booted with LC_ALL=C and stopped by its
PID. Load: quickab's multi-key cell through sect-respgen (MGET:MSET 1:1, 32 keys, 4194304 keys of 256
bytes, 256 connections, pipeline 8, closed loop; the strict10eff char1 specs). Phases:
  preload  respgen preload of every key
  quiet-0  DBSIZE and INFO keyspace before any load: exact (n_main keys)
  base     --seconds of load without the sampler (throughput reference), before the sampled phase,
           and again after it (base-b); each phase records the busy share of the box's other half (another
           lane runs there): the reference is the mean of the base phases whose share is within
           --busy-match points of the sampled phase's (of both when neither is, flagged)
  sampled  --seconds of load with the census sampler: once per second, each sampled command on its own
           persistent connection (INFO, INFO keyspace, DBSIZE, SCAN 0 COUNT 100); every reply must
           arrive within its bound (--bound-ms, per command overrides with --bound CMD=MS) and be well
           formed, and the phase's throughput (commands/s over the full windows) must be at least
           --min-ratio of the base phase's
  walks    --seconds of load with the whole-table readers once per second (RANDOMKEY, KEYS with a
           pattern that matches nothing): every reply within --walk-bound-ms and well formed; their
           throughput is reported, not gated (each is an O(keys) table walk under whole-shard claims,
           which hold the shards' writers for the walk, as Redis's KEYS holds its server; --walks 0
           skips the phase)
  quiet    after the load: DBSIZE and INFO keyspace keys exact (n_main), RANDOMKEY names a key that
           EXISTS, KEYS of the non-matching pattern is empty
Passes when every sampled reply is in bound, no respgen connection died and no request timed out in
any load phase, the census phase's throughput ratio holds, and every quiet count is exact. Writes
OUTPUT/result.json.
negative-control: the final image before the fix (its INFO keyspace census stalls for tens of seconds).
"""
import argparse, json, os, signal, socket, subprocess, sys, threading, time
from pathlib import Path

# The multi-key load generator (respgen) and its spec directory are not part of this repository: pass
# --respgen and --spec-dir, or set TOMOKV_RESPGEN and TOMOKV_RESPGEN_SPECS.
SPEC_DIR = os.environ.get('TOMOKV_RESPGEN_SPECS')
RESPGEN = os.environ.get('TOMOKV_RESPGEN')
CENSUS = [('INFO',), ('INFO', 'keyspace'), ('DBSIZE',), ('SCAN', '0', 'COUNT', '100')]
WALKS = [('RANDOMKEY',), ('KEYS', 'strict11info-nomatch:*')]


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
        self.f = self.s.makefile('rb')

    def call(self, *args):
        self.s.sendall(resp(*args))
        return read_reply(self.f)

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


def keyspace_keys(info):
    for ln in info.split('\r\n'):
        if ln.startswith('db0:'):
            return int(ln.split('keys=')[1].split(',')[0])
    return 0


def well_formed(cmd, reply):
    if isinstance(reply, tuple):
        return False
    if cmd[0] == 'INFO':
        return isinstance(reply, str) and ('# Keyspace' in reply) == (len(cmd) == 1 or cmd[1] == 'keyspace')
    if cmd[0] == 'DBSIZE':
        return isinstance(reply, str) and reply.isdigit()
    if cmd[0] == 'RANDOMKEY':
        return isinstance(reply, str)
    if cmd[0] == 'SCAN':
        return isinstance(reply, list) and len(reply) == 2 and isinstance(reply[1], list)
    if cmd[0] == 'KEYS':
        return reply == []
    return True


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='64-79', help='server CPUs (16 owners)')
    p.add_argument('--client-cores', default='80-111,208-239', help='respgen CPUs')
    p.add_argument('--sampler-cores', default='110-111', help='this script (sampler) CPUs')
    p.add_argument('--port', type=int, default=22520)
    p.add_argument('--strict', default='1')
    p.add_argument('--databases', default='1', help='1: the one-database image; >1: the multi-database image')
    p.add_argument('--net', default='uring')
    p.add_argument('--seconds', type=int, default=30)
    p.add_argument('--pipeline', type=int, default=8)
    p.add_argument('--bound-ms', type=float, default=50.0)
    p.add_argument('--bound', action='append', default=[], help='CMD=MS per sampled command (first word '
                   'or "INFO keyspace")')
    p.add_argument('--min-ratio', type=float, default=0.9)
    p.add_argument('--walks', type=int, default=1, help='run the whole-table readers phase')
    p.add_argument('--walk-bound-ms', type=float, default=1000.0)
    p.add_argument('--busy-match', type=float, default=20.0,
                   help='max difference (points) of the other half busy share between a base phase and the '
                        'sampled phase for that base phase to be the throughput reference')
    p.add_argument('--reply-timeout', type=float, default=60.0)
    p.add_argument('--spec-dir', default=SPEC_DIR)
    p.add_argument('--respgen', default=RESPGEN)
    a = p.parse_args()
    if not a.respgen or not a.spec_dir:
        p.error('the load generator is external: pass --respgen and --spec-dir '
                '(or set TOMOKV_RESPGEN and TOMOKV_RESPGEN_SPECS)')
    os.sched_setaffinity(0, {c for part in a.sampler_cores.split(',') for c in (
        range(int(part.split('-')[0]), int(part.split('-')[-1]) + 1))})
    out = a.output
    out.mkdir(parents=True, exist_ok=True)
    data = out / 'data'
    data.mkdir(exist_ok=True)
    bounds = {}
    for b in a.bound:
        k, v = b.rsplit('=', 1)
        bounds[k] = float(v)
    specs = {}
    for name in ('preload', 'measure'):
        s = json.load(open(f'{a.spec_dir}/{name}.SPEC.json'))
        s['target']['port'] = a.port
        s['cpus'] = a.client_cores
        if name == 'measure':
            s['pipeline'] = a.pipeline
            s['duration_s'] = float(a.seconds)
        specs[name] = s
    n_main = specs['preload']['keyspace']['n_main']
    env = dict(os.environ, LC_ALL='C')
    cmd = ['taskset', '-c', a.cores, a.binary, '--port', str(a.port), '--bind', '127.0.0.1',
           '--thread-mode', '1s', '--read-local', '0', '--reorder', '0', '--atomic', '1', '--wb-policy', '2',
           '--wb-small-pipe', '64', '--wb-complete-visits', '3', '--shards', '-1', '--net-io', a.net,
           '--flip-auto', '0', '--tcp-backlog', '4096', '--save', '', '--appendonly', 'no', '--tls-port', '0',
           '--maxmemory', '0', '--maxmemory-policy', 'noeviction', '--protected-mode', 'no', '--dir', str(data),
           '--databases', a.databases, '--strict-order', a.strict]
    log = open(out / 'server.log', 'w')
    server = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, env=env)
    checks, samples, phases = [], [], {}

    def check(name, ok, **detail):
        checks.append(dict(check=name, status='PASS' if ok else 'FAIL', **detail))
        print('PASS' if ok else 'FAIL', name, json.dumps(detail)[:300], flush=True)

    def respgen(mode, spec, tag):
        path = out / f'{tag}.SPEC.json'
        path.write_text(json.dumps(spec))
        with open(out / f'{tag}.log', 'w') as fh:
            rc = subprocess.call(['taskset', '-c', a.client_cores, a.respgen, mode, '--spec', str(path), '--out',
                                  str(out / f'{tag}.json')], stdout=fh, stderr=subprocess.STDOUT, env=env)
        return rc

    def load_summary(tag):
        r = json.load(open(out / f'{tag}.json'))
        windows = [w['completed'] for w in r['windows']]
        full = windows[1:-1] if len(windows) > 2 else windows
        deaths = sum(sum(v.values()) for v in r['connection_deaths'].values())
        timeouts = sum(w['errors'].get('timeout', 0) for w in r['windows'])
        return dict(windows_k=[round(x / 1000) for x in windows], rate=sum(full) / max(1, len(full)),
                    deaths=deaths, timeouts=timeouts,
                    min_window_k=round(min(full) / 1000) if full else 0)

    def quiet(tag):
        c = Conn(a.port, a.reply_timeout)
        try:
            dbsize = int(c.call('DBSIZE'))
            info = keyspace_keys(c.call('INFO', 'keyspace'))
            key = c.call('RANDOMKEY')
            exists = c.call('EXISTS', key) if isinstance(key, str) else None
            keys = c.call('KEYS', 'strict11info-nomatch:*')
            # Writers are admitted after the census readers (no census barrier count left behind).
            t0 = time.time()
            mset = c.call('MSET', 'strict11info-quiet:a', '1', 'strict11info-quiet:b', '2')
            mset_ms = (time.time() - t0) * 1000
            deleted = c.call('DEL', 'strict11info-quiet:a', 'strict11info-quiet:b')
        finally:
            c.close()
        check(f'{tag}-dbsize-exact', dbsize == n_main, got=dbsize, want=n_main)
        check(f'{tag}-info-keyspace-exact', info == n_main, got=info, want=n_main)
        check(f'{tag}-randomkey-exists', exists == '1', key=key, exists=exists)
        check(f'{tag}-keys-nomatch-empty', keys == [], got=keys if not isinstance(keys, list) else len(keys))
        check(f'{tag}-mset-admitted', mset == 'OK' and deleted == '2' and mset_ms < 1000, mset=mset,
              deleted=deleted, ms=round(mset_ms, 3))

    rc = 1
    try:
        deadline = time.time() + 60
        while True:
            try:
                socket.create_connection(('127.0.0.1', a.port), timeout=0.2).close()
                break
            except OSError:
                if time.time() > deadline or server.poll() is not None:
                    raise RuntimeError('server did not start')
                time.sleep(0.1)
        check('preload', respgen('preload', specs['preload'], 'preload') == 0)
        quiet('quiet-0')
        def other_half_busy(fn):
            def snap():
                d = {}
                for ln in open('/proc/stat'):
                    if ln.startswith('cpu') and ln[3].isdigit():
                        f = ln.split()
                        v = list(map(int, f[1:8]))
                        d[int(f[0][3:])] = (sum(v), v[3] + v[4])
                return d
            before = snap()
            result = fn()
            after = snap()
            cpus = [c for c in after if c < 64 or 128 <= c < 192]
            total = sum(after[c][0] - before[c][0] for c in cpus)
            idle = sum(after[c][1] - before[c][1] for c in cpus)
            return result, round(100.0 * (total - idle) / max(1, total), 1)
        ran, busy = other_half_busy(lambda: respgen('run', specs['measure'], 'base'))
        check('base-load-ran', ran == 0)
        phases['base'] = load_summary('base')
        phases['base']['other_half_busy_pct'] = busy
        def sampler(commands, stop, start, phase):
            conns = {}
            nxt = time.time() + 1.0
            while not stop.is_set():
                time.sleep(max(0.0, nxt - time.time()))
                if stop.is_set():
                    break
                nxt += 1.0
                for c in commands:
                    name = ' '.join(c[:2]) if c[0] == 'INFO' and len(c) > 1 else c[0]
                    t0 = time.time()
                    rec = dict(cmd=name, phase=phase, t=round(t0 - start, 3))
                    try:
                        if name not in conns:
                            conns[name] = Conn(a.port, a.reply_timeout)
                        reply = conns[name].call(*c)
                        rec['ms'] = round((time.time() - t0) * 1000, 3)
                        rec['well_formed'] = well_formed(c, reply)
                        if not rec['well_formed']:
                            rec['reply'] = str(reply)[:200]
                    except (OSError, RuntimeError, ValueError) as e:
                        rec['ms'] = None
                        rec['error'] = str(e)
                        broken = conns.pop(name, None)
                        if broken:
                            broken.close()
                    samples.append(rec)
            for c in conns.values():
                c.close()

        load_phases = [('sampled', CENSUS)] + ([('walks', WALKS)] if a.walks else [])
        for tag, commands in load_phases:
            stop = threading.Event()
            th = threading.Thread(target=sampler, args=(commands, stop, time.time(), tag), daemon=True)
            th.start()
            ran, busy = other_half_busy(lambda: respgen('run', specs['measure'], tag))
            stop.set()
            th.join(timeout=a.reply_timeout + 5)
            check(f'{tag}-load-ran', ran == 0)
            phases[tag] = load_summary(tag)
            phases[tag]['other_half_busy_pct'] = busy
            if tag == 'sampled':
                ran, busy = other_half_busy(lambda: respgen('run', specs['measure'], 'base-b'))
                check('base-b-load-ran', ran == 0)
                phases['base-b'] = load_summary('base-b')
                phases['base-b']['other_half_busy_pct'] = busy
        time.sleep(1.0)
        quiet('quiet')
        by_cmd = {}
        for s in samples:
            by_cmd.setdefault(s['cmd'], []).append(s)
        for name, rows in sorted(by_cmd.items()):
            bound = bounds.get(name, a.walk_bound_ms if rows[0]['phase'] == 'walks' else a.bound_ms)
            lat = [r['ms'] for r in rows if r['ms'] is not None]
            worst = max(lat) if lat else None
            ok = len(lat) == len(rows) and all(r.get('well_formed') for r in rows) and worst is not None \
                and worst <= bound
            lat.sort()
            check(f'sampled-{name.replace(" ", "-")}-within-{bound:g}ms', ok, samples=len(rows),
                  failed=len(rows) - len(lat), max_ms=worst,
                  p50_ms=lat[len(lat) // 2] if lat else None,
                  p90_ms=lat[int(len(lat) * 0.9)] if lat else None,
                  malformed=sum(1 for r in rows if r['ms'] is not None and not r.get('well_formed')))
        census_rows = {k: v for k, v in by_cmd.items() if v[0]['phase'] == 'sampled'}
        check('sampled-count', len(census_rows) == len(CENSUS) and
              all(len(v) >= a.seconds - 3 for v in census_rows.values()),
              per_command={k: len(v) for k, v in by_cmd.items()})
        for tag in phases:
            check(f'{tag}-no-client-timeouts', phases[tag]['deaths'] == 0 and phases[tag]['timeouts'] == 0,
                  deaths=phases[tag]['deaths'], timeouts=phases[tag]['timeouts'])
        # The reference: the base phases run under a comparable box load, i.e. whose other-half busy share
        # is within --busy-match points of the sampled phase's (both when both are; the two when neither
        # is, flagged): the other lane's load moves this half's throughput by up to ~20% on its own.
        busy_sampled = phases['sampled']['other_half_busy_pct']
        matched = [t for t in ('base', 'base-b')
                   if abs(phases[t]['other_half_busy_pct'] - busy_sampled) <= a.busy_match]
        used = matched or ['base', 'base-b']
        reference = sum(phases[t]['rate'] for t in used) / len(used)
        ratio = phases['sampled']['rate'] / reference if reference else 0
        check(f'throughput-within-{round((1 - a.min_ratio) * 100)}pct', ratio >= a.min_ratio,
              ratio=round(ratio, 4), base_rate=round(phases['base']['rate']),
              base_b_rate=round(phases['base-b']['rate']), sampled_rate=round(phases['sampled']['rate']),
              other_half_busy_pct=[phases[t]['other_half_busy_pct'] for t in ('base', 'sampled', 'base-b')],
              reference_phases=used, covariate_matched=bool(matched))
        if 'walks' in phases:
            phases['walks']['ratio_to_base'] = round(phases['walks']['rate'] / reference, 4) if reference else 0
            print('walks phase throughput (reported, not gated):', json.dumps(phases['walks']), flush=True)
    except Exception as e:  # noqa: BLE001 -- recorded as a failed check
        check('harness', False, error=repr(e))
    finally:
        server.send_signal(signal.SIGTERM)
        try:
            src = server.wait(timeout=120)
        except subprocess.TimeoutExpired:
            server.kill()
            src = server.wait()
        log.close()
    status = 'PASS' if checks and all(c['status'] == 'PASS' for c in checks) and src == 0 else 'FAIL'
    (out / 'result.json').write_text(json.dumps(dict(status=status, server_exit=src, binary=a.binary,
                                                     phases=phases, checks=checks), indent=1))
    with open(out / 'samples.jsonl', 'w') as fh:
        for s in samples:
            fh.write(json.dumps(s) + '\n')
    print('RESULT', status, 'server_exit', src, flush=True)
    rc = 0 if status == 'PASS' else 1
    return rc


if __name__ == '__main__':
    sys.exit(main())
