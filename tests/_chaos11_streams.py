"""Healthy pub/sub streams and identity-based blocking-list conservation."""
import collections
import socket
import time

from _chaos11_core import Broken, Error, ProtocolError, Wire, compact, encode, exec_reply, session_db, transaction


def pubsub_judge(last, message):
    if not isinstance(message, list) or len(message) != 3 or message[0] != b'message':
        return 'not a message frame'
    channel, payload = message[1:]
    if channel not in last:
        return 'foreign channel'
    want = str(last[channel] + 1).encode()
    if payload != want:
        return {'channel': channel, 'next': want, 'observed': payload}
    last[channel] += 1
    return None


def push_read(w):
    try:
        value = w.read()
        w.observed.append(value)
        if isinstance(value, Error):
            w.fail('error-reply', 'pub/sub message', value)
        return value
    except (socket.timeout, TimeoutError):
        w.fail('hang', 'pub/sub messages before deadline')
    except ProtocolError as exc:
        w.fail('protocol', 'RESP2 push array', str(exc))
    except (Broken, OSError) as exc:
        w.fail('connection-loss', 'healthy pub/sub socket', str(exc))


def pubsub_setup(o, s):
    n = max(2, (o.keys + o.workers * o.conns_per_worker - 1) // (o.workers * o.conns_per_worker))
    s.channels = [(o.prefix + 'pubsub:' + s.name + ':' + str(i)).encode() for i in range(n)]
    s.publisher = Wire(o.host, o.port, o.reply_timeout, s.name + '.publisher', s.db)
    s.subscriber = Wire(o.host, o.port, o.reply_timeout, s.name + '.subscriber', s.db)
    s.publisher.scenario = s.subscriber.scenario = 'pubsub-order'
    replies = s.subscriber.call([('SUBSCRIBE', c) for c in s.channels])
    for i, reply in enumerate(replies):
        s.subscriber.check(reply, [b'subscribe', s.channels[i], i + 1], 'pubsub-order')
    s.published, s.received = dict.fromkeys(s.channels, 0), dict.fromkeys(s.channels, 0)


def pubsub_operation(o, s, rng, stats, mode):
    # Faults may break the ordinary worker socket. The explicitly healthy stream pair
    # is not in the kill registry; pause/persistence/slow commands still overlap it.
    s.wire.check(s.wire.call([('PING',)], mode=mode, rng=rng)[0], b'PONG')
    if not hasattr(s, 'subscriber'):
        pubsub_setup(o, s)
    commands = []
    for _ in range(rng.randint(1, 16)):
        channel = rng.choice(s.channels)
        s.published[channel] += 1
        commands.append(('PUBLISH', channel, s.published[channel]))
    sub = s.subscriber
    sub.commands, sub.observed, sub.sent = commands, [], 0
    sub.deadline = time.monotonic() + o.reply_timeout
    try:
        replies = s.publisher.call(commands)
    except Broken as exc:
        s.publisher.fail('connection-loss', 'healthy publisher socket', str(exc))
    for reply in replies:
        s.publisher.check(reply, 1, 'pubsub-order')
    for _ in commands:
        message = push_read(sub)
        failure = pubsub_judge(s.received, message)
        if failure:
            sub.fail('pubsub-order', failure, message)
        stats['audits']['pubsub-order'] += 1
    if s.received != s.published:
        sub.fail('pubsub-order', s.published, s.received)
    sub.ring.append(compact({'commands': commands[:16], 'messages': sub.observed[:16]}))
    return len(commands)


def pubsub_finish(s, stats):
    if not hasattr(s, 'subscriber'):
        return
    marker = b'chaos11-end'
    reply = s.subscriber.call([('PING', marker)])[0]
    s.subscriber.check(reply, [b'pong', marker], 'pubsub-order')
    stats['audits']['pubsub-order'] += 1


def block_keys(o, group):
    base = o.prefix + 'blocking:' + str(group)
    return (base + ':a').encode(), (base + ':b').encode()


def block_token(db, origin, sequence):
    return ('B:%d:%s:%d' % (db, origin, sequence)).encode()


def decode_token(o, value, db):
    try:
        tag, database, origin, seq = value.decode('ascii').split(':')
        worker, slot = map(int, origin.split('.'))
        sequence = int(seq)
        if (tag != 'B' or int(database) != db or sequence < 0 or
                not 0 <= worker < o.workers or not 0 <= slot < o.conns_per_worker or
                session_db(o, worker, slot) != db or
                block_token(db, origin, sequence) != value):
            raise ValueError()
        return origin, sequence
    except (AttributeError, UnicodeError, ValueError):
        return None


def mark_seen(seen, origin, sequence):
    values = seen.setdefault(origin, bytearray())
    # Refuse an arbitrary huge sequence from a broken server before allocating it.
    if sequence > 100000000:
        raise RuntimeError('tool token sequence limit (100 million) exceeded')
    if sequence >= len(values):
        values.extend(b'\0' * (sequence + 1 - len(values)))
    values[sequence] = min(2, values[sequence] + 1)
    return values[sequence] == 1


def blocking_judge(produced, seen, unknown, keys):
    """produced: origin -> (db, status bytes); 0=unsent, 1=unknown, 2=ack."""
    missing = collections.Counter()
    for origin, values in seen.items():
        if origin not in produced:
            if any(values):
                return {'reason': 'foreign-origin', 'origin': origin}
            continue
        statuses = produced[origin][1]
        if any(values[len(statuses):]):
            return {'reason': 'foreign-sequence', 'origin': origin}
    for origin, (db, statuses) in produced.items():
        values = seen.get(origin, b'')
        for sequence, state in enumerate(statuses):
            count = values[sequence] if sequence < len(values) else 0
            if count > 1 or (state == 0 and count):
                return {'reason': 'duplicate-or-unsent', 'origin': origin, 'sequence': sequence, 'count': count}
            if state == 2 and count == 0:
                missing[db * keys + sequence % keys] += 1
    for group, count in missing.items():
        if count > unknown.get(group, 0):
            return {'reason': 'lost', 'database_and_group': group, 'missing': count,
                    'unknown_pop_budget': unknown.get(group, 0)}
    return None


def blocking_setup(s):
    if not hasattr(s, 'produced'):
        s.produced, s.delivered, s.unknown_pops = bytearray(), {}, collections.Counter()


def blocking_operation(o, s, rng, stats, mode):
    blocking_setup(s)
    w = s.wire

    def exchange(command, phase, group, fault=None, sequence=None):
        def accept(reply):
            if phase == 'push':
                if type(reply) is not int or reply < 1:
                    w.fail('blocking-token', 'positive list length', reply)
                s.produced[sequence] = 2
            elif phase == 'pop' and reply is not None:
                if not isinstance(reply, list) or len(reply) != 2 or reply[0] not in block_keys(o, group):
                    w.fail('blocking-token', '[queue, unique token] or nil', reply)
                decoded = decode_token(o, reply[1], s.db)
                if decoded is None or decoded[1] % o.keys != group:
                    w.fail('blocking-token', 'token from this queue pair', reply)
                if not mark_seen(s.delivered, *decoded):
                    w.fail('blocking-token', 'delivered exactly once', reply)
                stats['audits']['blocking'] += 1
            elif phase == 'move' and reply is not None:
                decoded = decode_token(o, reply, s.db)
                if decoded is None or decoded[1] % o.keys != group:
                    w.fail('blocking-token', 'moved token from this queue pair', reply)
        try:
            reply = w.call([command], mode=fault, rng=rng)[0]
        except Broken:
            if w.observed:
                accept(w.observed[0])
            elif w.sent >= len(encode(command)):
                if phase == 'pop':
                    s.unknown_pops[s.db * o.keys + group] += 1
                elif phase == 'push':
                    s.produced[sequence] = 1
            elif phase == 'push':
                s.produced[sequence] = 0
            raise
        accept(reply)
        return reply

    role = rng.randrange(3)
    if role == 0:
        sequence = len(s.produced)
        s.produced.append(0)
        group = sequence % o.keys
        a, _ = block_keys(o, group)
        exchange(('RPUSH', a, block_token(s.db, s.name, sequence)), 'push', group, mode, sequence)
    else:
        group = rng.randrange(o.keys)
        a, b = block_keys(o, group)
        if role == 1:
            exchange(('BLPOP', a, b, .01), 'pop', group, mode)
        else:
            reply = exchange(('BLMOVE', a, b, 'RIGHT', 'LEFT', .01), 'move', group, mode)
            if reply is not None:
                exchange(('BLPOP', b, .01), 'pop', group)


def blocking_audit(o, w, ledgers, stats):
    produced, seen, unknown = {}, {}, collections.Counter()
    for ledger in ledgers:
        block = ledger.get('blocking')
        if not block:
            continue
        produced[block['origin']] = ledger['db'], block['produced']
        unknown.update(block['unknown'])
        for origin, counts in block['delivered'].items():
            for sequence, count in enumerate(counts):
                for _ in range(count):
                    mark_seen(seen, origin, sequence)
    for db in range(o.databases):
        w.db, w.scenario = db, 'blocking'
        w.call([('SELECT', db)])
        commands = [('LRANGE', k, 0, -1) for group in range(o.keys) for k in block_keys(o, group)]
        replies = exec_reply(w, w.call(transaction(commands)), len(commands))
        for index, values in enumerate(replies):
            if not isinstance(values, list):
                w.fail('blocking-token', 'array of remaining tokens', values)
            for token in values:
                decoded = decode_token(o, token, db)
                if decoded is None or decoded[1] % o.keys != index // 2:
                    w.fail('blocking-token', 'known token in its queue pair', token)
                if not mark_seen(seen, *decoded):
                    w.fail('blocking-token', 'one delivery or one list occurrence', token)
        stats['audits']['blocking'] += 1
    failure = blocking_judge(produced, seen, unknown, o.keys)
    if failure:
        w.fail('blocking-token', 'every acknowledged token delivered or present; missing <= same-pair unknown pops', failure)


def streams_inject(o, w, name, stats):
    if name.startswith('pubsub-'):
        class Pair:
            name, db = 'injection', 0
        s = Pair()
        try:
            pubsub_setup(o, s)
            channel = s.channels[0]
            s.publisher.call([('PUBLISH', channel, 1), ('PUBLISH', channel, 2)])
            sub = s.subscriber
            sub.commands, sub.observed, sub.sent = [('PUBLISH', channel, 1), ('PUBLISH', channel, 2)], [], 0
            sub.deadline = time.monotonic() + o.reply_timeout
            for index in range(2):
                value = push_read(sub)
                if name == 'pubsub-gap' and index == 0:
                    value = [b'message', channel, b'2']
                elif name == 'pubsub-dup' and index == 1:
                    value = [b'message', channel, b'1']
                failure = pubsub_judge(s.received, value)
                stats['audits']['pubsub-order'] += 1
                if failure:
                    sub.fail('pubsub-order', failure, value)
        finally:
            for attribute in ('publisher', 'subscriber'):
                if hasattr(s, attribute):
                    getattr(s, attribute).close()
    else:
        token = block_token(0, '0.0', 0)
        key = block_keys(o, 0)[0]
        w.call([('RPUSH', key, token)])
        if name == 'blocking-dup':
            w.call([('RPUSH', key, token)])
        else:
            w.call([('LPOP', key)])
        ledgers = [{'db': 0, 'blocking': {'origin': '0.0', 'produced': bytearray([2]),
                                        'delivered': {}, 'unknown': {}}}]
        blocking_audit(o, w, ledgers, stats)
