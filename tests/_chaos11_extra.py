"""Token conservation and expiry models/scenarios; no server implementation knowledge."""
import collections
import time

from _chaos11_core import Broken, Expiry, compact, exec_reply, session_db, tagged_value, token_judge, transaction


def move_keys(o, kind):
    return [(o.prefix + 'move:' + kind + ':' + str(i)).encode() for i in range(o.keys)]


def rename_keys(o, name):
    # A fresh destination means an absent name: never overwrite another token.
    return [(o.prefix + 'move:rename:' + name + ':' + str(i)).encode() for i in range(4)]


def move_initialize(o, w):
    for db in range(o.databases):
        w.call([('SELECT', db)])
        commands = []
        for i, (lk, sk) in enumerate(zip(move_keys(o, 'list'), move_keys(o, 'set'))):
            commands += [('RPUSH', lk, 'L:%d' % i), ('SADD', sk, 'S:%d' % i)]
        for worker in range(o.workers):
            for slot in range(o.conns_per_worker):
                if session_db(o, worker, slot) == db:
                    name = '%d.%d' % (worker, slot)
                    commands.append(('SET', rename_keys(o, name)[0], 'R:' + name))
        for i in range(0, len(commands), 64):
            w.call(commands[i:i + 64])


def move_audit(o, w, stats):
    for db in range(o.databases):
        w.db = db
        w.call([('SELECT', db)])
        w.scenario = 'move'
        commands = [('LRANGE', k, 0, -1) for k in move_keys(o, 'list')]
        commands += [('SMEMBERS', k) for k in move_keys(o, 'set')]
        expected = [('L:%d' % i).encode() for i in range(o.keys)]
        expected += [('S:%d' % i).encode() for i in range(o.keys)]
        for worker in range(o.workers):
            for slot in range(o.conns_per_worker):
                if session_db(o, worker, slot) == db:
                    name = '%d.%d' % (worker, slot)
                    commands += [('GET', k) for k in rename_keys(o, name)]
                    expected.append(('R:' + name).encode())
        replies = exec_reply(w, w.call(transaction(commands)), len(commands))
        observed = []
        for i, value in enumerate(replies):
            if i < o.keys * 2:
                if not isinstance(value, list) or any(not isinstance(v, bytes) for v in value):
                    w.fail('move-token', 'array of tokens', value, command=commands[i])
                observed.extend(value)
            elif value is not None:
                observed.append(value)
        stats['audits']['move'] += 1
        if not token_judge(observed, expected):
            w.fail('move-token', collections.Counter(expected).__repr__(), collections.Counter(observed).__repr__(),
                   missing=collections.Counter(expected) - collections.Counter(observed),
                   extra=collections.Counter(observed) - collections.Counter(expected))


def move_operation(o, s, rng, mode):
    w = s.wire
    kind = rng.randrange(4)
    if kind < 2:
        a, b = rng.sample(move_keys(o, 'list'), 2)
        command = ('LMOVE', a, b, rng.choice(('LEFT', 'RIGHT')), rng.choice(('LEFT', 'RIGHT'))) if kind == 0 else ('RPOPLPUSH', a, b)
    elif kind == 2:
        i = rng.randrange(o.keys)
        a, b = move_keys(o, 'set')[i], move_keys(o, 'set')[(i + 1) % o.keys]
        if rng.randrange(2):
            a, b = b, a
        command = ('SMOVE', a, b, 'S:%d' % i)
    else:
        keys = rename_keys(o, s.name)
        current = getattr(s, 'rename_current', 0)
        target = rng.choice([i for i in range(4) if i != current])
        command = ('RENAME', keys[current], keys[target])
        s.rename_pending = True
    # Explicit transaction wrapper keeps the invariant in the atomic=0 smoke cell.
    reply = exec_reply(w, w.call(transaction([command]), mode=mode, rng=rng), 1)[0]
    if kind == 3:
        w.check(reply, b'OK')
        s.rename_current, s.rename_pending = target, False
    elif kind == 2:
        if type(reply) is not int or reply not in (0, 1):
            w.fail('reply', 'SMOVE 0 or 1', reply)
    elif reply is not None and (not isinstance(reply, bytes) or not reply.startswith(b'L:')):
        w.fail('reply', 'list token or nil', reply)


def move_recover(o, s):
    if not getattr(s, 'rename_pending', False):
        return
    w = s.wire
    keys = rename_keys(o, s.name)
    values = exec_reply(w, w.call(transaction([('GET', k) for k in keys])), len(keys))
    expected = ('R:' + s.name).encode()
    if values.count(expected) != 1 or any(v not in (None, expected) for v in values):
        w.fail('move-token', 'exactly one private rename token after uncertain RENAME', values)
    s.rename_current, s.rename_pending = values.index(expected), False


def expire_operation(o, s, rng, stats, mode):
    w = s.wire
    if not hasattr(s, 'expiry'):
        s.expiry, s.expiry_unknown, s.expiry_generation = {}, [], 0
    slot = rng.randrange(max(4, (o.keys + o.workers * o.conns_per_worker - 1) //
                             (o.workers * o.conns_per_worker)))
    key, record = s.expiry.get(slot, ((o.prefix + 'expire:%s:%d:0' % (s.name, slot)).encode(), None))
    if record is None or rng.randrange(4) == 0:
        s.sequence += 1
        value = tagged_value(s.name, s.sequence, 44)
        ttl = rng.randint(50, 2000)
        sent = time.monotonic()
        pending = Expiry(value, sent, None, ttl)
        try:
            reply = w.call([('SET', key, value, 'PX', ttl)], mode=mode, rng=rng)[0]
            w.check(reply, b'OK')
        except Broken:
            # Keep BOTH outcomes, including the previous value/TTL; no rebasing to GET.
            s.expiry_unknown.append((key, record, pending))
            s.expiry_generation += 1
            fresh = (o.prefix + 'expire:%s:%d:g%d' % (s.name, slot, s.expiry_generation)).encode()
            s.expiry[slot] = fresh, None
            raise
        pending.latest = time.monotonic() + ttl / 1000 + .001
        s.expiry[slot] = key, pending
    else:
        sent = time.monotonic()
        reply = w.call([('GET', key)], mode=mode, rng=rng)[0]
        received = time.monotonic()
        failure = record.judge(reply, sent, received, o.expire_tolerance_ms / 1000)
        stats['audits']['expire-mix'] += 1
        if failure:
            w.fail(failure, vars(record), reply, read_interval=[sent, received], tolerance_ms=o.expire_tolerance_ms)


def expire_finish(o, s, stats):
    if not hasattr(s, 'expiry'):
        return
    w = s.wire
    w.scenario = 'expire-mix'
    for key, record in s.expiry.values():
        if record is None:
            continue
        sent = time.monotonic()
        reply = w.call([('GET', key)])[0]
        received = time.monotonic()
        failure = record.judge(reply, sent, received, o.expire_tolerance_ms / 1000)
        stats['audits']['expire-mix'] += 1
        if failure:
            w.fail(failure, vars(record), reply, read_interval=[sent, received])
    for key, old, pending in s.expiry_unknown:
        sent = time.monotonic()
        reply = w.call([('GET', key)])[0]
        received = time.monotonic()
        possible_old = reply is None if old is None else old.judge(reply, sent, received, o.expire_tolerance_ms / 1000) is None
        possible_new = pending.judge(reply, sent, received, o.expire_tolerance_ms / 1000) is None
        stats['audits']['expire-mix'] += 1
        if not (possible_old or possible_new):
            w.fail('expire-unknown', {'old': vars(old) if old else None, 'pending': vars(pending)}, reply)


def expire_inject(o, w, name, stats):
    # Fresh state per bounded arming attempt. No skip if the timing window never opens.
    for attempt in range(10):
        key = (o.prefix + 'expire:injection:%d' % attempt).encode()
        value, ttl = b'injected-expiry', 2000
        sent = time.monotonic()
        w.check(w.call([('SET', key, value, 'PX', ttl)])[0], b'OK')
        record = Expiry(value, sent, time.monotonic(), ttl)
        if name == 'expire-early':
            w.call([('DEL', key)])
        before = time.monotonic()
        reply = w.call([('GET', key)])[0]
        after = time.monotonic()
        if name == 'expire-late':
            if reply is None:
                continue
            before = after = record.latest + o.expire_tolerance_ms / 1000 + 1
        elif after >= record.earliest - o.expire_tolerance_ms / 1000:
            continue
        failure = record.judge(reply, before, after, o.expire_tolerance_ms / 1000)
        stats['audits']['expire-mix'] += 1
        if failure:
            w.fail(failure, vars(record), reply, read_interval=[before, after])
        raise RuntimeError('expiry injection was armed but checker did not detect it')
    raise RuntimeError('expiry injection could not arm in ten fresh attempts')
