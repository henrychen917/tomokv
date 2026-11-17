#!/usr/bin/env python3
"""h3fix11: differences from Redis 7.4.10 left open by the busy-script lane and the first fix wave.

Each case boots its own candidate (and, where Redis defines the answer, the oracle on --port+1)
and stops every process it started by PID. LC_ALL=C for every boot. Exit 0 = pass, 1 = fail.

  oommulti  G1: under maxmemory, a deny-oom command inside MULTI is refused at queue time with
            Redis's OOM error, the transaction is flagged (EXEC answers EXECABORT ... previous
            errors), and EXEC of a transaction holding a deny-oom command is refused with Redis's
            EXECABORT ... OOM text, WATCH cleared. Replies equal the oracle's. TomoKV admits writes
            per shard (maxmemory / shards); the queue-time and EXEC decisions follow the owner's
            standalone decision for the command's keys, including after SELECT inside MULTI.
  latency   G3: LATENCY HISTOGRAM of a cross-owner script whose execution straddles CONFIG SET
            latency-tracking: Lua run before `no` and APPLY after `yes` (claim-first and the
            optimistic stale-hint form), and Lua run while off with APPLY after `yes`. Redis runs
            a script atomically, so any serial order records the script with every nested command
            or records nothing. Uninterrupted scripts and scripts ending with an error record as
            Redis records them (oracle).
"""
import argparse, os, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hang11_busy as hb  # noqa: E402  (Conn, Server, Err, NoReply)

FAILURES = []
OOM = "OOM command not allowed when used memory > 'maxmemory'."
EXECABORT_OOM = 'EXECABORT Transaction discarded because of: ' + OOM
EXECABORT_PREVIOUS = 'EXECABORT Transaction discarded because of previous errors.'


def check(name, cond, detail=''):
    print(('ok   ' if cond else 'FAIL ') + name + ('' if cond else '  ' + str(detail)), flush=True)
    if not cond:
        FAILURES.append(name)
    return cond


def show(v):
    return '-' + str(v) if isinstance(v, hb.Err) else v


def commandstat(c, name):
    for line in str(c.ask('INFO', 'commandstats')).splitlines():
        if line.startswith('cmdstat_%s:' % name):
            return {k: v for k, v in (f.split('=', 1) for f in line.split(':', 1)[1].split(','))}
    return {}


# ------------------------------------------------------------------------------------------------
# G1
# ------------------------------------------------------------------------------------------------

LIB = ("#!lua name=oomlib\n"
       "redis.register_function('f_plain', function(keys, args) return 1 end)\n"
       "redis.register_function{function_name='f_nw', callback=function(keys, args) return 1 end, flags={'no-writes'}}\n"
       "redis.register_function{function_name='f_oom', callback=function(keys, args) return 1 end, flags={'allow-oom'}}\n")


def oom_sequence(srv):
    """The TCL unit/multi OOM tests and their neighbours; every reply is compared with Redis."""
    out = {}
    admin, rd = srv.conn(10), srv.conn(10)
    admin.ask('FUNCTION', 'LOAD', 'REPLACE', LIB)
    admin.ask('FLUSHALL')
    rd.ask('CONFIG', 'SET', 'maxmemory', '1')
    out['empty server: SET outside MULTI'] = show(admin.ask('SET', 'y', '1'))
    r = srv.conn(10)
    out['empty server: MULTI'] = show(r.ask('MULTI'))
    out['empty server: SET in MULTI'] = show(r.ask('SET', 'x', '1'))
    out['empty server: DISCARD'] = show(r.ask('DISCARD'))
    rd.ask('CONFIG', 'SET', 'maxmemory', '0')
    for i in range(64):
        admin.ask('SET', 'seed:%d' % i, 'v' * 32)
    # "DISCARD should not fail during OOM"
    rd.ask('CONFIG', 'SET', 'maxmemory', '1')
    r = srv.conn(10)
    out['discard-oom: MULTI'] = show(r.ask('MULTI'))
    out['discard-oom: SET x 1'] = show(r.ask('SET', 'x', '1'))
    out['discard-oom: DISCARD'] = show(r.ask('DISCARD'))
    rd.ask('CONFIG', 'SET', 'maxmemory', '0')
    out['discard-oom: PING'] = show(r.ask('PING'))
    # "EXEC fails if there are errors while queueing commands #2"
    r.ask('DEL', 'foo1{t}', 'foo2{t}', 'mylist{t}')
    out['queue-error: MULTI'] = show(r.ask('MULTI'))
    out['queue-error: SET foo1{t}'] = show(r.ask('SET', 'foo1{t}', 'bar1'))
    rd.ask('CONFIG', 'SET', 'maxmemory', '1')
    out['queue-error: LPUSH under maxmemory'] = show(r.ask('LPUSH', 'mylist{t}', 'myvalue'))
    rd.ask('CONFIG', 'SET', 'maxmemory', '0')
    out['queue-error: SET foo2{t}'] = show(r.ask('SET', 'foo2{t}', 'bar2'))
    out['queue-error: EXEC'] = show(r.ask('EXEC'))
    out['queue-error: EXISTS foo1{t} foo2{t}'] = [r.ask('EXISTS', 'foo1{t}'), r.ask('EXISTS', 'foo2{t}')]
    # "EXEC with only read commands should not be rejected when OOM"
    r.ask('SET', 'x', 'value')
    r.ask('MULTI'); r.ask('GET', 'x'); r.ask('PING')
    rd.ask('CONFIG', 'SET', 'maxmemory', '1')
    out['read-only EXEC under maxmemory'] = show(r.ask('EXEC'))
    rd.ask('CONFIG', 'SET', 'maxmemory', '0')
    # "EXEC with at least one use-memory command should fail"
    r.ask('MULTI'); r.ask('SET', 'x', '1'); r.ask('GET', 'x')
    rd.ask('CONFIG', 'SET', 'maxmemory', '1')
    out['use-memory EXEC under maxmemory'] = show(r.ask('EXEC'))
    rd.ask('CONFIG', 'SET', 'maxmemory', '0')
    out['use-memory EXEC: GET x (nothing executed)'] = show(r.ask('GET', 'x'))
    out['use-memory EXEC: left MULTI'] = show(r.ask('PING', 'asdf'))
    # A watched transaction refused at EXEC is discarded and unwatched.
    r.ask('SET', 'w', '0')
    r.ask('WATCH', 'w'); r.ask('MULTI'); r.ask('INCR', 'w')
    rd.ask('CONFIG', 'SET', 'maxmemory', '1')
    out['watched EXEC under maxmemory'] = show(r.ask('EXEC'))
    rd.ask('CONFIG', 'SET', 'maxmemory', '0')
    r.ask('MULTI'); r.ask('INCR', 'w')
    rd.ask('SET', 'w', '5')
    out['after it: EXEC ignores the old WATCH'] = show(r.ask('EXEC'))
    # Redis's deny-oom set: command flags, shebang flags and function flags.
    rd.ask('CONFIG', 'SET', 'maxmemory', '1')
    r = srv.conn(10)
    r.ask('MULTI')
    for label, cmd in (('MSET', ('MSET', 'm1', '1', 'm2', '2')), ('DEL', ('DEL', 'seed:1')),
                       ('EVAL without shebang', ('EVAL', 'return 1', '0')),
                       ('EVAL #!lua', ('EVAL', '#!lua\nreturn 1', '0')),
                       ('EVAL #!lua allow-oom', ('EVAL', '#!lua flags=allow-oom\nreturn 1', '0')),
                       ('EVAL #!lua no-writes', ('EVAL', '#!lua flags=no-writes\nreturn 1', '0')),
                       ('FCALL plain function', ('FCALL', 'f_plain', '0')),
                       ('FCALL no-writes function', ('FCALL', 'f_nw', '0')),
                       ('FCALL allow-oom function', ('FCALL', 'f_oom', '0')),
                       ('FCALL unknown function', ('FCALL', 'nosuch', '0')),
                       ('XGROUP CREATE', ('XGROUP', 'CREATE', 'st', 'g', '$', 'MKSTREAM')),
                       ('FUNCTION LOAD (keyless)', ('FUNCTION', 'LOAD', '#!lua name=x2\nredis.register_function("x2", function() return 1 end)'))):
        out['deny-oom set: ' + label] = show(r.ask(*cmd))
    out['deny-oom set: EXEC'] = show(r.ask('EXEC'))
    rd.ask('CONFIG', 'SET', 'maxmemory', '0')
    # rejectCommand accounting: a refused queued command is a rejected call, not a call.
    admin.ask('CONFIG', 'RESETSTAT')
    rd.ask('CONFIG', 'SET', 'maxmemory', '1')
    r = srv.conn(10)
    r.ask('MULTI'); r.ask('SET', 'x', '2'); r.ask('DISCARD')
    r.ask('MULTI'); r.ask('GET', 'x')
    out['refused EXEC'] = show(r.ask('EXEC'))
    r.ask('MULTI'); r.ask('INCR', 'x')
    out['refused EXEC with a deny-oom command'] = show(r.ask('EXEC'))
    rd.ask('CONFIG', 'SET', 'maxmemory', '0')
    s = commandstat(admin, 'set')
    out['commandstats SET calls/rejected'] = (s.get('calls'), s.get('rejected_calls'))
    e = commandstat(admin, 'exec')
    out['commandstats EXEC calls/rejected'] = (e.get('calls'), e.get('rejected_calls'))
    out['errorstats'] = sorted(l for l in str(admin.ask('INFO', 'errorstats')).splitlines()
                               if l.startswith('errorstat_'))
    return out


def per_shard(srv, args):
    """TomoKV-only: the queue-time and EXEC decisions agree with the owner's standalone admission
    for the command's own shard (Redis has one budget; its oracle cannot answer these rows)."""
    c, admin = srv.conn(10), srv.conn(10)
    names = ['ps:%d' % i for i in range(512)]
    sid = {k: row[0] for k, row in zip(names, c.cmd('DEBUG', 'SHARDS', *names))}
    shards = max(sid.values()) + 1
    big = names[0]
    same = [k for k in names[1:] if sid[k] == sid[big]]
    other = [k for k in names[1:] if sid[k] != sid[big]]
    # The big key's shard ends over its share. Enabling maxmemory also charges each shard that
    # holds keys about 18 KB (the OBJECT IDLETIME clock); 100 KB keeps every other shard under.
    c.cmd('SET', big, 'x' * 300000)
    low, high = str(shards * 100000), str(shards * 10 ** 7)
    admin.cmd('CONFIG', 'SET', 'maxmemory-policy', 'noeviction')
    admin.cmd('CONFIG', 'SET', 'maxmemory', low)
    check('standalone: a SET into the full shard is refused', c.ask('SET', same[0], '1') == OOM)
    check('standalone: a SET into another shard is admitted', c.ask('SET', other[0], '1') == 'OK')
    r = srv.conn(10)
    r.cmd('MULTI')
    check('MULTI: SET into the full shard is refused at queue time', r.ask('SET', same[1], '1') == OOM)
    check('MULTI: SET into another shard is QUEUED', r.ask('SET', other[1], '1') == 'QUEUED')
    check('MULTI: EXEC after the refusal aborts', r.ask('EXEC') == EXECABORT_PREVIOUS)
    check('MULTI: nothing of it was written', c.ask('EXISTS', other[1]) == 0)
    r.cmd('MULTI')
    r.ask('SET', other[2], '1')
    check('MULTI: a transaction on other shards executes', r.ask('EXEC') == ['OK'])
    # EXEC decides on the same per-shard state at EXEC time.
    admin.cmd('CONFIG', 'SET', 'maxmemory', high)
    r.cmd('MULTI')
    check('EXEC: SET into the big shard is QUEUED while its share is large', r.ask('SET', same[2], '1') == 'QUEUED')
    admin.cmd('CONFIG', 'SET', 'maxmemory', low)
    check('EXEC: refused with the OOM reason once that shard is full', r.ask('EXEC') == EXECABORT_OOM)
    admin.cmd('CONFIG', 'SET', 'maxmemory', high)
    r.cmd('MULTI')
    r.ask('SET', other[3], '1')
    admin.cmd('CONFIG', 'SET', 'maxmemory', low)
    check('EXEC: a transaction on non-full shards executes', r.ask('EXEC') == ['OK'])
    # SELECT inside MULTI moves the following commands to that database's shards.
    if args.databases > 1:
        s3 = srv.conn(10)
        s3.cmd('SELECT', '3')
        sid3 = {k: row[0] for k, row in zip(names, s3.cmd('DEBUG', 'SHARDS', *names))}
        moved = next((k for k in same[3:] if sid3[k] != sid[big]), None)
        if check('a key of the full shard lives on another shard in db 3', moved is not None):
            r.cmd('MULTI')
            r.ask('SELECT', '3')
            check('MULTI: after SELECT 3, SET goes by db 3 shards (QUEUED)', r.ask('SET', moved, '1') == 'QUEUED')
            check('MULTI: and executes', r.ask('EXEC') == ['OK', 'OK'], None)
            r.cmd('SELECT', '0')
            r.cmd('MULTI')
            check('MULTI: the same key in db 0 is refused', r.ask('SET', moved, '1') == OOM)
            r.ask('DISCARD')
            admin.cmd('CONFIG', 'SET', 'maxmemory', high)
            r.cmd('MULTI')
            r.ask('SELECT', '3')
            r.ask('SET', moved, '2')
            admin.cmd('CONFIG', 'SET', 'maxmemory', low)
            check('EXEC replays SELECT: db 3 shard not full, executes', r.ask('EXEC') == ['OK', 'OK'])
            r.cmd('SELECT', '0')
    # An evicting policy is assumed to make room at queue time; the owner decides when the command
    # runs (it evicts a bounded number of sampled victims per command, so that outcome is not
    # asserted here).
    admin.cmd('CONFIG', 'SET', 'maxmemory-policy', 'allkeys-lru')
    r.cmd('MULTI')
    check('allkeys-lru: SET into the full shard is QUEUED', r.ask('SET', same[4], '1') == 'QUEUED')
    r.ask('DISCARD')
    admin.cmd('CONFIG', 'SET', 'maxmemory', '1')
    r.cmd('MULTI')
    check('allkeys-lru, budget below one key per shard: refused', r.ask('SET', same[5], '1') == OOM)
    r.ask('DISCARD')
    admin.cmd('CONFIG', 'SET', 'maxmemory', '0')
    admin.cmd('CONFIG', 'SET', 'maxmemory-policy', 'noeviction')


def case_oommulti(args):
    oracle = hb.Server(args, args.oracle, args.port + 1, args.oracle_cores, oracle=True)
    try:
        ref = oom_sequence(oracle)
    finally:
        oracle.stop()
    check('oracle refuses SET inside MULTI under maxmemory', ref['discard-oom: SET x 1'] == '-' + OOM, ref)
    srv = hb.Server(args, args.binary, args.port, args.cores, args.mode)
    try:
        got = oom_sequence(srv)
        for key in ref:
            check('%s: answers like Redis' % key, got.get(key) == ref[key], (got.get(key), ref[key]))
        per_shard(srv, args)
        check('server alive', srv.alive())
    finally:
        srv.stop()


# ------------------------------------------------------------------------------------------------
# G3
# ------------------------------------------------------------------------------------------------

SCRIPT = "return {redis.call('INCRBY',KEYS[1],1),redis.call('INCRBY',KEYS[2],1)}"
HINTED = ("if ARGV[1] == 'read' then return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])} end "
          + SCRIPT)
FLIB = "#!lua name=g3lib\nredis.register_function('f', function(keys, args) return redis.call('incr', keys[1]) end)"
SERIAL = ({}, {'eval': 1, 'incrby': 2})


def histogram(c, *names):
    r = c.ask('LATENCY', 'HISTOGRAM', *names)
    if not isinstance(r, list):
        return {'?': show(r)}
    out = {}
    for i in range(0, len(r), 2):
        body = r[i + 1]
        out[r[i]] = dict(zip(body[0::2], body[1::2])).get('calls')
    return out


def info_stats(c):
    return {k: int(v) for line in str(c.ask('INFO', 'stats')).splitlines() if ':' in line
            for k, v in [line.split(':', 1)] if v.strip().lstrip('-').isdigit()}


def cross_pair(c, tag):
    names = ['g3:%s:%d' % (tag, i) for i in range(256)]
    rows = c.cmd('DEBUG', 'SHARDS', *names)
    return [names[0], next(k for k, r in zip(names, rows) if r[1] != rows[0][1])]


def error_rows(srv, keys):
    """Scripts that end with an error, tracking on throughout (Redis records each call)."""
    c = srv.conn(10)
    c.ask('FUNCTION', 'LOAD', 'REPLACE', FLIB)
    c.ask('CONFIG', 'SET', 'latency-tracking', 'yes')
    out = {}
    for label, cmd, names in (
            ('FCALL of an unknown function', ('FCALL', 'nosuch', 2) + tuple(keys), ('fcall',)),
            ('EVAL_RO of a script with the write flag', ('EVAL_RO', '#!lua\nreturn 1', 2) + tuple(keys), ('eval_ro',)),
            ('EVAL ending with a Lua error', ('EVAL', "redis.call('incr', KEYS[1]) return redis.error_reply('x')", 2) + tuple(keys), ('eval', 'incr')),
            ('FCALL of a function', ('FCALL', 'f', 2) + tuple(keys), ('fcall', 'incr')),
            ('EVAL with tracking on', ('EVAL', SCRIPT, 2) + tuple(keys), ('eval', 'incrby'))):
        c.ask('CONFIG', 'RESETSTAT')
        reply = c.ask(*cmd)
        out[label] = (show(reply), histogram(c, *names))
    c.ask('CONFIG', 'SET', 'latency-tracking', 'no')
    c.ask('CONFIG', 'RESETSTAT')
    c.ask('EVAL', SCRIPT, 2, *keys)
    c.ask('CONFIG', 'SET', 'latency-tracking', 'yes')
    out['EVAL with tracking off'] = histogram(c, 'eval', 'incrby')
    return out


def parked(srv, case):
    """One script parked by SCRIPT-APPLY-DEFER after its Lua run across the CONFIG transition(s)."""
    adm, cl = srv.conn(10), srv.conn(10)
    for attempt in range(3):
        keys = cross_pair(adm, '%s%d' % (case, attempt))
        adm.ask('MSET', keys[0], 0, keys[1], 0)
        if case == 'hint':
            # The read-only hint is learned per IO thread: seed on the same connection.
            check('hint seed answers', cl.ask('EVAL', HINTED, 2, keys[0], keys[1], 'read') == ['0', '0'])
        adm.ask('CONFIG', 'SET', 'latency-tracking', 'no' if case == 'mirror' else 'yes')
        adm.ask('CONFIG', 'RESETSTAT')
        before = info_stats(adm)
        adm.ask('DEBUG', 'SCRIPT-APPLY-DEFER', 400000)
        try:
            if case == 'hint':
                cl.send('EVAL', HINTED, 2, keys[0], keys[1], 'write')
            else:
                cl.send('EVAL', SCRIPT, 2, keys[0], keys[1])
            armed = None
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                cur = info_stats(adm)
                if cur.get('script_apply_owner_tasks', 0) > before.get('script_apply_owner_tasks', 0):
                    armed = cur
                    break
                time.sleep(0.002)
            if case != 'control':
                if case != 'mirror':
                    adm.ask('CONFIG', 'SET', 'latency-tracking', 'no')
                adm.ask('CONFIG', 'SET', 'latency-tracking', 'yes')
            # The window opened only if the script was still pending after the transition(s).
            pending = True
            try:
                cl.s.settimeout(0.001)
                pending = not cl.s.recv(1, hb.socket.MSG_PEEK)
            except (BlockingIOError, hb.socket.timeout):
                pending = True
            reply = cl.read(10)
        finally:
            adm.ask('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
        path = None
        if armed:
            path = (armed.get('script_readonly_hint_uses', 0) - before.get('script_readonly_hint_uses', 0),
                    armed.get('script_claim_first_starts', 0) - before.get('script_claim_first_starts', 0))
        if armed and pending:
            return reply, path, histogram(adm, 'eval', 'incrby')
    return None, None, None


def case_latency(args):
    oracle = hb.Server(args, args.oracle, args.port + 1, args.oracle_cores, oracle=True)
    try:
        ref = error_rows(oracle, ['a{x}', 'b{x}'])
    finally:
        oracle.stop()
    check('oracle: an uninterrupted script records with its nested commands',
          ref['EVAL with tracking on'][1] == {'eval': 1, 'incrby': 2}, ref)
    srv = hb.Server(args, args.binary, args.port, args.cores, args.mode,
                    extra=('--key-lb', '0', '--client-lb', '0', '--flip-auto', '0'))
    try:
        got = error_rows(srv, cross_pair(srv.conn(10), 'err'))
        for key in ref:
            check('%s (two owners): records like Redis' % key, got[key] == ref[key], (got[key], ref[key]))
        for case, want_path in (('control', (0, 1)), ('straddle', (0, 1)), ('mirror', (0, 1)), ('hint', (1, 0))):
            reply, path, samples = parked(srv, case)
            if not check('%s: the APPLY park held across the transition' % case, reply is not None):
                continue
            check('%s: reply' % case, reply == [1, 1], reply)
            check('%s: protocol (hint uses, claim-first starts)' % case, path == want_path, path)
            if case == 'control':
                check('control: the script records with both nested commands',
                      samples == {'eval': 1, 'incrby': 2}, samples)
            else:
                check('%s: samples are those of a serial order (all or nothing)' % case,
                      samples in SERIAL, samples)
        check('server alive', srv.alive())
    finally:
        srv.stop()


CASES = dict(oommulti=case_oommulti, latency=case_latency)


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
    p.add_argument('--databases', type=int, default=16)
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
