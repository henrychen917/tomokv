#!/usr/bin/env python3
"""hang11: busy-script and script-liveness behaviour against the Redis 7.4.10 oracle.

Each case boots its own candidate (and, where replies are compared, the oracle on --port+1)
and stops every process it started by PID. LC_ALL=C for every boot. Exit 0 = pass, 1 = fail.

  loadtimeout  H2: a FUNCTION LOAD / RESTORE library body that never returns fails with Redis's
               "FUNCTION LOAD timeout" after 500 ms instead of occupying its thread forever
               (one-CPU server must stay reachable); a killed load names ERR once.
  setgrowth    H4: the per-call cost of SADD does not grow with the set's size (ratio of two
               sizes, same process; a complexity check, not a rate claim).
  killkind     H5: SCRIPT KILL against FCALL / FUNCTION KILL against EVAL answer Redis's BUSY
               texts; FUNCTION STATS answers BUSY during EVAL and names the running function.
  shutdown     H5: the SHUTDOWN forms Redis admits during a busy script (any NOSAVE form, ABORT,
               syntax errors) on the busy thread.
  multibusy    H5: inside MULTI during a busy period, allow-busy commands are QUEUED, SHUTDOWN is
               refused, WATCH is refused, EXEC aborts with the BUSY reason and leaves MULTI.
  busyall      H1/H3 candidate: every thread answers BUSY to the commands Redis refuses while any
               thread is past busy-reply-threshold; commands needing every thread do not wait.
"""
import argparse, json, os, signal, socket, subprocess, sys, time

BUSY_EVAL = 'BUSY Redis is busy running a script. You can only call SCRIPT KILL or SHUTDOWN NOSAVE.'
BUSY_FCALL = 'BUSY Redis is busy running a script. You can only call FUNCTION KILL or SHUTDOWN NOSAVE.'
LIB = ("#!lua name=test\nredis.register_function('test', function(KEYS, ARGV)\n "
       "local a = 1 while true do a = a + 1 end \nend)")
FAILURES = []


def check(name, cond, detail=''):
    print(('ok   ' if cond else 'FAIL ') + name + ('' if cond else '  ' + str(detail)), flush=True)
    if not cond:
        FAILURES.append(name)
    return cond


class NoReply(Exception):
    pass


class Err(str):
    pass


def enc(*args):
    out = [b'*%d\r\n' % len(args)]
    for a in args:
        a = a if isinstance(a, bytes) else str(a).encode()
        out.append(b'$%d\r\n%s\r\n' % (len(a), a))
    return b''.join(out)


class Conn:
    def __init__(self, port, timeout=5.0):
        self.s = socket.create_connection(('127.0.0.1', port), timeout=timeout)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = b''

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass

    def send(self, *args):
        self.s.sendall(enc(*args))

    def _fill(self, deadline):
        left = deadline - time.monotonic()
        if left <= 0:
            raise NoReply()
        self.s.settimeout(left)
        try:
            data = self.s.recv(1 << 20)
        except socket.timeout:
            raise NoReply()
        except ConnectionResetError:
            raise EOFError('reset')
        if not data:
            raise EOFError('closed')
        self.buf += data

    def _line(self, deadline):
        while b'\r\n' not in self.buf:
            self._fill(deadline)
        line, self.buf = self.buf.split(b'\r\n', 1)
        return line

    def _value(self, deadline):
        line = self._line(deadline)
        t, rest = line[:1], line[1:]
        if t == b'+':
            return rest.decode()
        if t == b'-':
            return Err(rest.decode())
        if t == b':':
            return int(rest)
        if t == b'$':
            n = int(rest)
            if n < 0:
                return None
            while len(self.buf) < n + 2:
                self._fill(deadline)
            data, self.buf = self.buf[:n], self.buf[n + 2:]
            return data.decode(errors='replace')
        if t in (b'*', b'%'):
            n = int(rest)
            if n < 0:
                return None
            return [self._value(deadline) for _ in range(n * (2 if t == b'%' else 1))]
        if t == b'_':
            return None
        raise ValueError('unexpected RESP %r' % line)

    def read(self, timeout=3.0):
        return self._value(time.monotonic() + timeout)

    def cmd(self, *args, timeout=3.0):
        self.send(*args)
        return self.read(timeout)

    def ask(self, *args, timeout=3.0):
        """Reply, or the string 'NOREPLY' / 'EOF'."""
        try:
            self.send(*args)
        except OSError:
            return 'EOF'
        try:
            return self.read(timeout)
        except NoReply:
            return 'NOREPLY'
        except (EOFError, OSError):
            return 'EOF'


class Server:
    def __init__(self, args, binary, port, cores, mode=None, oracle=False, extra=()):
        self.port = port
        self.dir = os.path.join(args.output, 'srv-%d-%s' % (port, mode or 'oracle'))
        os.makedirs(self.dir, exist_ok=True)
        argv = ['taskset', '-c', cores, binary, '--port', str(port), '--bind', '127.0.0.1',
                '--save', '', '--appendonly', 'no', '--dir', self.dir, '--enable-debug-command', 'yes']
        if not oracle:
            argv += ['--thread-mode', mode, '--shards', '16', '--databases', '16',
                     '--net-io', args.net_io]
            if mode == '2s' and args.ratio:
                argv += ['--ratio', args.ratio]
        argv += list(extra)
        with socket.socket() as probe:
            probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            probe.bind(('127.0.0.1', port))
        self.log = open(os.path.join(self.dir, 'server.log'), 'a')
        self.proc = subprocess.Popen(argv, stdout=self.log, stderr=subprocess.STDOUT,
                                     env=dict(os.environ, LC_ALL='C'), start_new_session=True)
        deadline = time.monotonic() + 60
        while True:
            if self.proc.poll() is not None:
                raise RuntimeError('server exited during boot: ' + ' '.join(argv))
            try:
                c = Conn(port, 1)
                ok = c.cmd('PING', timeout=1) == 'PONG'
                c.close()
                if ok:
                    break
            except (OSError, NoReply, EOFError):
                pass
            if time.monotonic() > deadline:
                self.stop()
                raise RuntimeError('server not ready')
            time.sleep(0.05)

    def conn(self, timeout=5.0):
        return Conn(self.port, timeout)

    def alive(self):
        return self.proc.poll() is None

    def stop(self):
        if self.proc.poll() is None:
            for sig, wait in ((signal.SIGTERM, 10), (signal.SIGKILL, 10)):
                try:
                    os.kill(self.proc.pid, sig)
                except ProcessLookupError:
                    break
                try:
                    self.proc.wait(timeout=wait)
                    break
                except subprocess.TimeoutExpired:
                    continue
        self.log.close()
        return self.proc.returncode


def io_thread(c):
    r = c.ask('DEBUG', 'IO-THREAD', timeout=2)
    return r if isinstance(r, int) else None


class Pool:
    """Connections placed on IO threads before any busy period (DEBUG answers BUSY there)."""

    def __init__(self, srv, per=6, single=False):
        self.srv, self.by = srv, {}
        if single:
            self.by[0] = [srv.conn() for _ in range(per * 4)]
            return
        for _ in range(400):
            c = srv.conn()
            t = io_thread(c)
            self.by.setdefault(t, []).append(c)
            if len(self.by) > 1 and min(len(v) for v in self.by.values()) >= per:
                break

    def threads(self):
        return sorted(self.by)

    def take(self, t):
        return self.by[t].pop()


def busy_threads(pool, replies=None):
    busy = []
    for t in pool.threads():
        r = pool.take(t).ask('PING', timeout=1)
        if replies is not None:
            replies[t] = r
        if str(r).startswith('BUSY'):
            busy.append(t)
    return busy


def shard_keys(c, count=256):
    keys = ['hk:%d' % i for i in range(count)]
    return {k: row[1] for k, row in zip(keys, c.cmd('DEBUG', 'SHARDS', *keys))}


def norm(v):
    """Make a FUNCTION STATS reply comparable: duration_ms is a measurement."""
    if isinstance(v, list):
        out = []
        for i, x in enumerate(v):
            out.append('<ms>' if i and v[i - 1] == 'duration_ms' and isinstance(x, int) else norm(x))
        return out
    return v


def wait_busy(conn_factory, timeout=5.0, expect=None):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        r = conn_factory().ask('PING', timeout=1)
        if str(r).startswith('BUSY'):
            return r
        time.sleep(0.05)
    return None


# ------------------------------------------------------------------------------------------------
# H2
# ------------------------------------------------------------------------------------------------

def dump_frame(sources):
    out = bytearray(b'TOMOFUN1')
    out += len(sources).to_bytes(4, 'little')
    for s in sources:
        b = s.encode()
        out += len(b).to_bytes(4, 'little') + b
    h = 1469598103934665603
    for byte in out:
        h = ((h ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return bytes(out + h.to_bytes(8, 'little'))


def case_loadtimeout(args):
    endless = '#!lua name=x\nwhile true do end'
    # Load bodies see no pcall (Redis restricts the registration environment); nest the loop
    # in Lua frames instead so the timeout must unwind through them.
    nested = "#!lua name=y\nlocal function spin() while true do end end\nlocal function outer() spin() end\nouter()"
    finite = "#!lua name=z\nlocal n = 0 for i = 1, 1000000 do n = n + i end\nredis.register_function('z', function() return n end)"
    oracle = Server(args, args.oracle, args.port + 1, args.oracle_cores, oracle=True)
    try:
        o = oracle.conn(10)
        ref_endless = o.cmd('FUNCTION', 'LOAD', endless, timeout=10)
        ref_nested = o.cmd('FUNCTION', 'LOAD', nested, timeout=10)
    finally:
        oracle.stop()
    check('oracle answers the Redis load timeout', ref_endless == 'ERR Error registering functions: ERR FUNCTION LOAD timeout', ref_endless)
    srv = Server(args, args.binary, args.port, args.cores, args.mode)
    try:
        c = srv.conn(10)
        t0 = time.monotonic()
        r = c.ask('FUNCTION', 'LOAD', endless, timeout=5)
        dt = time.monotonic() - t0
        check('FUNCTION LOAD endless body answers the oracle text within 5 s', r == ref_endless, (r, round(dt, 3)))
        check('load deadline is not shorter than Redis 500 ms', dt >= 0.45, round(dt, 3))
        r = c.ask('FUNCTION', 'LOAD', nested, timeout=5)
        check('a loop nested in Lua functions times out with the oracle text', r == ref_nested == ref_endless, (r, ref_nested))
        r = c.ask('FUNCTION', 'RESTORE', dump_frame([endless]), timeout=5)
        check('FUNCTION RESTORE of an endless library times out like LOAD', r == ref_endless, r)
        check('nothing was registered by the failed loads', c.ask('FUNCTION', 'LIST') == [], c.ask('FUNCTION', 'LIST'))
        check('a long finite body still loads', c.ask('FUNCTION', 'LOAD', finite, timeout=5) == 'z')
        check('and materializes for FCALL', c.ask('FCALL', 'z', '0', timeout=5) == 500000500000)
        # A killed load (published at its first count hook) names its error code once.
        c.cmd('CONFIG', 'SET', 'busy-reply-threshold', '10')
        pool = Pool(srv, per=3)
        ts = pool.threads()
        a, b = pool.take(ts[0]), pool.take(ts[-1])
        a.send('FUNCTION', 'LOAD', endless)
        time.sleep(0.15)
        k = b.ask('FUNCTION', 'KILL', timeout=2)
        try:
            r = a.read(5)
        except NoReply:
            r = 'NOREPLY'
        if k == 'OK':
            check('a killed load names ERR once', r == 'ERR Error registering functions: ERR Script killed by user with SCRIPT KILL...', r)
        else:
            check('a load not killed in time still times out', r == ref_endless, (k, r))
    finally:
        srv.stop()
    # One CPU, one fused thread: nothing can serve SCRIPT KILL, only the deadline frees it.
    one = Server(args, args.binary, args.port, args.cores.split(',')[0].split('-')[0], '1s')
    try:
        a, b = one.conn(10), one.conn(10)
        t0 = time.monotonic()
        r = a.ask('FUNCTION', 'LOAD', endless, timeout=5)
        check('one-thread server: endless FUNCTION LOAD answers within 5 s', r == ref_endless, (r, round(time.monotonic() - t0, 3)))
        check('one-thread server: a second client is served afterwards', b.ask('PING', timeout=5) == 'PONG')
    finally:
        one.stop()


# ------------------------------------------------------------------------------------------------
# H4
# ------------------------------------------------------------------------------------------------

def case_setgrowth(args):
    srv = Server(args, args.binary, args.port, args.cores, args.mode)
    body = ("local i = tonumber(ARGV[2]) local e = i + tonumber(ARGV[1]) "
            "while i < e do redis.call('sadd', KEYS[1], i) i = i + 1 end return i")
    try:
        c = srv.conn(600)

        def fill(key, n, base):
            for s in range(base, base + n, 5000):
                e = min(base + n, s + 5000)
                c.s.sendall(b''.join(enc('SADD', key, i) for i in range(s, e)))
                for _ in range(s, e):
                    c.read(120)

        sizes = {'small': 20000, 'big': 400000}
        for key, n in sizes.items():
            fill(key, n, 0)
        per_call = {}
        base = 10 ** 8
        for key in sizes:
            runs = []
            for rep in range(3):
                t0 = time.monotonic()
                r = c.cmd('EVAL', body, '1', key, '20000', str(base), timeout=600)
                runs.append((time.monotonic() - t0) / 20000)
                base += 20000
                assert r == base, r
            per_call[key] = sorted(runs)[1]
        ratio = per_call['big'] / per_call['small']
        print('scripted SADD us/call small=%.3f big=%.3f ratio=%.2f' % (per_call['small'] * 1e6, per_call['big'] * 1e6, ratio))
        check('scripted SADD cost per call does not grow with the set (400k vs 20k members, ratio < 3)', ratio < 3.0, round(ratio, 2))
        plain = {}
        for key in sizes:
            t0 = time.monotonic()
            fill(key, 20000, base)
            base += 20000
            plain[key] = (time.monotonic() - t0) / 20000
        ratio = plain['big'] / plain['small']
        print('plain SADD us/op small=%.3f big=%.3f ratio=%.2f' % (plain['small'] * 1e6, plain['big'] * 1e6, ratio))
        check('plain SADD cost per op does not grow with the set (ratio < 3)', ratio < 3.0, round(ratio, 2))
        check('set sizes are exact', [c.cmd('SCARD', k) for k in sizes] == [sizes['small'] + 80000, sizes['big'] + 80000])
    finally:
        srv.stop()


def case_keysgrowth(args):
    """H4 variant "SET on distinct keys": keys must be declared, so the script carries N KEYS and
    every nested call checks its key against them. Per-call cost must not grow with N."""
    srv = Server(args, args.binary, args.port, args.cores, args.mode)
    body = "for i = 1, #KEYS do redis.call('set', KEYS[i], i) end return #KEYS"
    try:
        c = srv.conn(600)
        per_call = {}
        for n in (1000, 16000):
            runs = []
            for rep in range(3):
                keys = ['kg:%d:%d:%d' % (n, rep, i) for i in range(n)]
                frame = enc('EVAL', body, n, *keys)
                t0 = time.monotonic()
                c.s.sendall(frame)
                r = c.read(600)
                runs.append((time.monotonic() - t0) / n)
                assert r == n, r
            per_call[n] = sorted(runs)[1]
        ratio = per_call[16000] / per_call[1000]
        print('declared-key SET us/call 1k=%.3f 16k=%.3f ratio=%.2f' % (per_call[1000] * 1e6, per_call[16000] * 1e6, ratio))
        check('SET over N declared keys costs the same per call at 16,000 and 1,000 keys (ratio < 3)', ratio < 3.0, round(ratio, 2))
        check('every key written', c.cmd('DBSIZE') == 3 * 17000, c.cmd('DBSIZE'))
    finally:
        srv.stop()


# ------------------------------------------------------------------------------------------------
# H5
# ------------------------------------------------------------------------------------------------

def kill_bodies(args, srv):
    """(label, kind, argv) busy bodies; split mode adds front bodies (two keys on two executors,
    so the claim-first body runs on the decoding IO thread, which then has a busy pass)."""
    spin = 'local a = 1 while true do a = a + 1 end'
    bodies = [('fcall', 'fcall', ['FCALL', 'test', '0']), ('eval', 'eval', ['EVAL', spin, '0'])]
    if args.mode == '2s':
        owner = shard_keys(srv.conn())
        exs = sorted(set(owner.values()))
        ka = next(k for k in owner if owner[k] == exs[0])
        kb = next(k for k in owner if owner[k] == exs[1])
        bodies += [('fcall front', 'fcall', ['FCALL', 'test', '2', ka, kb]),
                   ('eval front', 'eval', ['EVAL', "redis.call('get',KEYS[1]) redis.call('get',KEYS[2]) " + spin, '2', ka, kb])]
    return bodies


def mismatch_kill(kind):
    return ('SCRIPT', 'KILL') if kind == 'fcall' else ('FUNCTION', 'KILL')


def match_kill(kind):
    return ('FUNCTION', 'KILL') if kind == 'fcall' else ('SCRIPT', 'KILL')


def case_killkind(args):
    srv = Server(args, args.binary, args.port, args.cores, args.mode)
    try:
        bodies = kill_bodies(args, srv)
        oracle = Server(args, args.oracle, args.port + 1, args.oracle_cores, oracle=True)
        ref = {}
        try:
            o = oracle.conn()
            o.cmd('CONFIG', 'SET', 'busy-reply-threshold', '10')
            o.cmd('FUNCTION', 'LOAD', 'REPLACE', LIB)
            for label, kind, body in bodies:
                a, b = oracle.conn(), oracle.conn()
                a.send(*body)
                time.sleep(0.25)
                ref[label] = (b.ask(*mismatch_kill(kind)), norm(b.ask('FUNCTION', 'STATS')))
                check('oracle %s: %s kills it' % (label, ' '.join(match_kill(kind))), b.ask(*match_kill(kind)) == 'OK')
                a.read(5)
        finally:
            oracle.stop()
        setup = srv.conn()
        setup.cmd('CONFIG', 'SET', 'busy-reply-threshold', '10')
        setup.cmd('FUNCTION', 'LOAD', 'REPLACE', LIB)
        pool = Pool(srv, per=20)
        runner_thread = pool.threads()[1]
        for label, kind, body in bodies:
            a = pool.take(runner_thread)
            a.send(*body)
            time.sleep(0.25)
            busy = busy_threads(pool)
            others = [t for t in pool.threads() if t not in busy and t != runner_thread]
            where = {'busy thread': busy[0]} if busy else {}
            if others:
                where['other thread'] = others[0]
            else:  # every thread answers BUSY (process-wide busy period): any two threads
                where['other thread'] = next(t for t in pool.threads() if t != busy[0])
            if label.endswith('front') or args.mode == '1s':
                check('%s: a busy thread exists' % label, bool(busy), busy)
            killed = False
            for name, t in sorted(where.items()):
                b = pool.take(t)
                r = b.ask(*mismatch_kill(kind), timeout=2)
                check('%s (%s): %s answers like Redis' % (label, name, ' '.join(mismatch_kill(kind))),
                      r == ref[label][0], (r, ref[label][0]))
                if r == 'OK':
                    killed = True
                    break
                s = norm(b.ask('FUNCTION', 'STATS', timeout=2))
                check('%s (%s): FUNCTION STATS answers like Redis' % (label, name), s == ref[label][1], (s, ref[label][1]))
            if not killed:
                r = pool.take(where['other thread']).ask(*match_kill(kind), timeout=2)
                check('%s: %s kills it' % (label, ' '.join(match_kill(kind))), r == 'OK', r)
            try:
                r = a.read(5)
            except NoReply:
                r = 'NOREPLY'
            check('%s: body ends with the killed error' % label, str(r).startswith('ERR Script killed by user with SCRIPT KILL'), r)
            time.sleep(0.1)
    finally:
        srv.stop()


def written_body_on_known_thread(srv, pool, args):
    """Start an endless written body; return (runner, busy_thread or None)."""
    owner = shard_keys(srv.conn())
    if args.mode == '2s':
        exs = sorted(set(owner.values()))
        ka = next(k for k in owner if owner[k] == exs[0])
        kb = next(k for k in owner if owner[k] == exs[1])
        a = pool.take(pool.threads()[0])
        a.send('EVAL', "redis.call('set',KEYS[1],'1') redis.call('get',KEYS[2]) while true do end", '2', ka, kb)
    else:
        a = pool.take(pool.threads()[0])
        a.send('EVAL', "redis.call('set',KEYS[1],'1') while true do end", '1', 'wkey')
    time.sleep(0.3)
    busy = busy_threads(pool)
    return a, (busy[0] if busy else None)


SHUTDOWN_FORMS = [('SHUTDOWN', 'ABORT'), ('SHUTDOWN', 'BOGUS'), ('SHUTDOWN', 'NOSAVE', 'SAVE'),
                  ('SHUTDOWN', 'SAVE'), ('SHUTDOWN',)]


def case_shutdown(args):
    oracle = Server(args, args.oracle, args.port + 1, args.oracle_cores, oracle=True)
    ref = {}
    try:
        o = oracle.conn()
        o.cmd('CONFIG', 'SET', 'busy-reply-threshold', '10')
        a = oracle.conn()
        a.send('EVAL', "redis.call('set',KEYS[1],'1') while true do end", '1', 'wkey')
        time.sleep(0.3)
        b = oracle.conn()
        for form in SHUTDOWN_FORMS:
            ref[form] = b.ask(*form)
        ref['NOW'] = b.ask('SHUTDOWN', 'NOSAVE', 'NOW', timeout=5)
        time.sleep(0.5)
        ref['exit'] = not oracle.alive()
    finally:
        oracle.stop()
    check('oracle exits on SHUTDOWN NOSAVE NOW during a busy written script', ref['exit'], ref)
    for form in ('NOW', 'FORCE'):
        srv = Server(args, args.binary, args.port, args.cores, args.mode)
        try:
            srv.conn().cmd('CONFIG', 'SET', 'busy-reply-threshold', '10')
            pool = Pool(srv, per=6)
            a, busy = written_body_on_known_thread(srv, pool, args)
            if not check('a busy thread exists for this body', busy is not None):
                continue
            b = pool.take(busy)
            if form == 'NOW':
                for f in SHUTDOWN_FORMS:
                    r = b.ask(*f, timeout=2)
                    check('busy thread: %s answers like Redis' % ' '.join(f), r == ref[f], (r, ref[f]))
            r = b.ask('SHUTDOWN', 'NOSAVE', form, timeout=5)
            deadline = time.monotonic() + 10
            while srv.alive() and time.monotonic() < deadline:
                time.sleep(0.1)
            check('busy thread: SHUTDOWN NOSAVE %s ends the process' % form, not srv.alive(), r)
        finally:
            srv.stop()


MULTI_STEPS = [('SET', 'a', '1'), ('AUTH', 'x'), ('HELLO', '2'), ('SCRIPT', 'KILL'), ('FUNCTION', 'KILL'),
               ('FUNCTION', 'STATS'), ('WATCH', 'k'), ('UNWATCH',), ('PING',), ('EXEC',), ('PING',)]


def warm_slots(conn, count=64):
    """Fill every ROB slot of a connection with a coded +OK reply (fused mode) before the busy
    period, so busy-period replies reuse slots whose previous reply was a code."""
    conn.s.sendall(b''.join(enc('SET', 'warm:%d' % i, 'v') for i in range(count)))
    for _ in range(count):
        assert conn.read(5) == 'OK'


def multi_sequence(b, c):
    out = {'MULTI': b.ask('MULTI')}
    for i, step in enumerate(MULTI_STEPS):
        out['%d %s' % (i, ' '.join(step))] = b.ask(*step, timeout=2)
    out['2nd MULTI'] = c.ask('MULTI')
    out['in MULTI: SHUTDOWN NOSAVE'] = c.ask('SHUTDOWN', 'NOSAVE', timeout=2)
    out['DISCARD'] = c.ask('DISCARD', timeout=2)
    return out


def case_multibusy(args):
    oracle = Server(args, args.oracle, args.port + 1, args.oracle_cores, oracle=True)
    try:
        o = oracle.conn()
        o.cmd('CONFIG', 'SET', 'busy-reply-threshold', '10')
        a = oracle.conn()
        a.send('EVAL', 'while true do end', '0')
        time.sleep(0.3)
        ref = multi_sequence(oracle.conn(), oracle.conn())
        o.cmd('SCRIPT', 'KILL')
    finally:
        oracle.stop()
    srv = Server(args, args.binary, args.port, args.cores, args.mode)
    try:
        srv.conn().cmd('CONFIG', 'SET', 'busy-reply-threshold', '10')
        pool = Pool(srv, per=6)
        # Every ROB slot of every pooled client last carried a coded +OK reply (fused mode).
        for conns in pool.by.values():
            for conn in conns:
                warm_slots(conn)
        if args.mode == '2s':
            owner = shard_keys(srv.conn())
            exs = sorted(set(owner.values()))
            ka = next(k for k in owner if owner[k] == exs[0])
            kb = next(k for k in owner if owner[k] == exs[1])
            a = pool.take(pool.threads()[0])
            a.send('EVAL', "redis.call('get',KEYS[1]) redis.call('get',KEYS[2]) while true do end", '2', ka, kb)
        else:
            a = pool.take(pool.threads()[0])
            a.send('EVAL', 'while true do end', '0')
        time.sleep(0.3)
        pings = {}
        busy = busy_threads(pool, pings)
        check('no busy-period PING answers a stale coded +OK', 'OK' not in pings.values(), pings)
        if check('a busy thread exists for this body', bool(busy)):
            got = multi_sequence(pool.take(busy[0]), pool.take(busy[0]))
            for key in ref:
                check('busy thread, MULTI: %s answers like Redis' % key, got.get(key) == ref[key], (got.get(key), ref[key]))
            check('server survives SHUTDOWN NOSAVE inside MULTI', srv.alive())
        other = ([t for t in pool.threads() if t not in busy and t != pool.threads()[0]] or
                 [t for t in pool.threads() if t not in busy[:1]])  # process-wide busy: any other
        k = pool.take(other[0]).ask('SCRIPT', 'KILL', timeout=3)
        check('script killed after the sequence', k == 'OK', k)
    finally:
        srv.stop()


# ------------------------------------------------------------------------------------------------
# H1 / H3 candidate
# ------------------------------------------------------------------------------------------------

def case_busyall(args):
    srv = Server(args, args.binary, args.port, args.cores, args.mode)
    try:
        c = srv.conn()
        c.cmd('CONFIG', 'SET', 'busy-reply-threshold', '10')
        c.cmd('FUNCTION', 'LOAD', 'REPLACE', LIB)
        pool = Pool(srv, per=40)
        threads = pool.threads()
        for conns in pool.by.values():
            for conn in conns:
                warm_slots(conn)
        for kind, body, busy_text, killer in (
                ('eval', ('EVAL', 'local a = 1 while true do a = a + 1 end', '0'), BUSY_EVAL, ('SCRIPT', 'KILL')),
                ('fcall', ('FCALL', 'test', '0'), BUSY_FCALL, ('FUNCTION', 'KILL'))):
            a = pool.take(threads[0])
            a.send(*body)
            time.sleep(0.3)
            for t in threads:
                r = pool.take(t).ask('PING', timeout=1)
                check('%s: PING on thread %d answers BUSY' % (kind, t), r == busy_text, r)
            t = threads[-1]
            for cmd in (('CONFIG', 'SET', 'busy-reply-threshold', '10'), ('FLUSHALL',), ('KEYS', '*'),
                        ('SWAPDB', '2', '3'), ('INFO',), ('CLIENT', 'LIST'), ('SHUTDOWN',), ('EVAL', 'return 1', '0')):
                r = pool.take(t).ask(*cmd, timeout=1)
                check('%s: %s answers BUSY at once' % (kind, ' '.join(cmd)), r == busy_text, r)
            for u in threads:
                r = pool.take(u).ask('PING', timeout=1)
                check('%s: thread %d still answers after SWAPDB was refused' % (kind, u), r == busy_text, r)
            s = pool.take(t).ask('FUNCTION', 'STATS', timeout=1)
            if kind == 'eval':
                check('eval: FUNCTION STATS answers BUSY', s == BUSY_EVAL, s)
            else:
                check('fcall: FUNCTION STATS names the running function',
                      isinstance(s, list) and len(s) > 1 and isinstance(s[1], list) and s[1][:4] == ['name', 'test', 'command', ['FCALL', 'test', '0']], s)
            m = pool.take(t)
            check('%s: MULTI is admitted' % kind, m.ask('MULTI') == 'OK')
            check('%s: INCR inside MULTI answers BUSY' % kind, m.ask('INCR', 'x') == busy_text)
            r = m.ask('EXEC')
            check('%s: EXEC aborts with the BUSY reason' % kind, r == 'EXECABORT Transaction discarded because of: ' + busy_text, r)
            r = pool.take(t).ask(*killer, timeout=2)
            check('%s: %s answers OK' % (kind, ' '.join(killer)), r == 'OK', r)
            try:
                r = a.read(5)
            except NoReply:
                r = 'NOREPLY'
            check('%s: body ends with the killed error' % kind, str(r).startswith('ERR Script killed by user'), r)
            time.sleep(0.3)
            for u in threads:
                r = pool.take(u).ask('PING', timeout=2)
                check('%s: thread %d answers PONG after the kill' % (kind, u), r == 'PONG', r)
            check('%s: client left MULTI after the aborted EXEC' % kind, m.ask('PING', 'asdf') == 'asdf')
        # The script's own pipeline is not answered BUSY ("false dead client").
        a = pool.take(threads[0])
        a.s.sendall(enc('EVAL', "while 1 do redis.call('ping') end", '0') + enc('PING'))
        time.sleep(0.3)
        r = pool.take(threads[-1]).ask('SCRIPT', 'KILL', timeout=2)
        check('pipelined script killed', r == 'OK', r)
        try:
            r1, r2 = a.read(5), a.read(5)
        except NoReply:
            r1 = r2 = 'NOREPLY'
        check('the script connection gets the killed error, then PONG', str(r1).startswith('ERR Script killed') and r2 == 'PONG', (r1, r2))
        # Written body: UNKILLABLE, still BUSY everywhere, SHUTDOWN NOSAVE from another thread ends it.
        a = pool.take(threads[0])
        a.send('EVAL', "redis.call('set',KEYS[1],'y') while true do end", '1', 'x')
        time.sleep(0.3)
        r = pool.take(threads[-1]).ask('SCRIPT', 'KILL', timeout=2)
        check('written body: SCRIPT KILL answers UNKILLABLE', str(r).startswith('UNKILLABLE'), r)
        r = pool.take(threads[-1]).ask('PING', timeout=1)
        check('written body: PING still answers BUSY', r == BUSY_EVAL, r)
        pool.take(threads[-1]).ask('SHUTDOWN', 'NOSAVE', timeout=3)
        deadline = time.monotonic() + 10
        while srv.alive() and time.monotonic() < deadline:
            time.sleep(0.1)
        check('written body: SHUTDOWN NOSAVE from another thread ends the process', not srv.alive())
    finally:
        srv.stop()


CASES = dict(loadtimeout=case_loadtimeout, setgrowth=case_setgrowth, keysgrowth=case_keysgrowth,
             killkind=case_killkind,
             shutdown=case_shutdown, multibusy=case_multibusy, busyall=case_busyall)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--case', required=True, choices=sorted(CASES))
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', default='/tmp/claude-1000/redis74/src/redis-server')
    p.add_argument('--mode', choices=['1s', '2s'], required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--oracle-cores', required=True)
    p.add_argument('--ratio', default='6:2')
    p.add_argument('--net-io', default=os.environ.get('GATE_NET_IO', 'uring'))
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--output', required=True)
    args = p.parse_args()
    os.makedirs(args.output, exist_ok=True)
    try:
        CASES[args.case](args)
    except Exception as exc:  # a crash is a failure, never a skip
        import traceback
        traceback.print_exc()
        FAILURES.append('exception: %r' % exc)
    print('RESULT %s %s: %s' % (args.case, args.mode, 'PASS' if not FAILURES else 'FAIL %d' % len(FAILURES)))
    return 1 if FAILURES else 0


if __name__ == '__main__':
    sys.exit(main())
