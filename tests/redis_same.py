#!/usr/bin/env python3
"""The same commands on Redis 7.4 and on this server: every reply must be the same, byte for byte.

One table of steps per --group; a gate row runs one group. A step is (connection, word, word...).
A step whose first word is a callable is given the raw reply of the command behind it and returns
what is compared (an id, an address or an age can never be equal). Every group runs on each boot of
LEGS, because replies come from different code on them."""
import argparse
from pathlib import Path
import re
import socket
import sys
import time

from authfix import Resp, Run, Server, clean

PCALL = "local ok, e = pcall(%s) return {tostring(ok), type(e), tostring(type(e) == 'table' and (e.err or 'no err') or e)}"
RESP3 = "redis.setresp(3) local r = redis.call(%s) return {type(r), tostring(r == nil), tostring(r == false)}"


def ev(script, *keys):
    return ('EVAL', script, len(keys)) + keys


def seq(connection, *steps):
    return [(connection,) + tuple(s) for s in steps]


GROUPS, LEGS = {}, {
    'uring': [], 'epoll': ['--net-io', 'epoll'], 'strict': ['--strict-order', '1'],
    'db1': ['--databases', '1'], 'readlocal': ['--read-local', '1']}

GROUPS['script-values'] = (
    seq('a', ('SET', 's', 'v'), ('HSET', 'h', 'f', 'v'), ('ZADD', 'z', '1.5', 'm'))
    # An error that pcall catches is the text of a Redis error, not its table.
    + [('a',) + ev(PCALL % body, 's') for body in (
        "redis.call, 'lpush', KEYS[1], 'x'", "redis.call, 'incr', KEYS[1]",
        "error, 'plain'", "error, {err='tbl'}", "error, {err=5}", "error, {x=1}", "error, nil", "error",
        "function() return redis.call('lpush', KEYS[1], 'x') end", "redis.sha1hex", "redis.log, 1",
        "redis.setresp, 4", "redis.setresp", "string.rep", "7", "nil", "function() error() end",
        "function() local ok, e = pcall(redis.call, 'incr', KEYS[1]) error(e) end")]
    + [('a',) + ev(body, 's') for body in (
        "local ok, e = pcall(redis.call, 'lpush', KEYS[1], 'x') return string.find(e, 'WRONGTYPE')",
        "return {pcall(function() return 1, 2, 3 end)}", "return {pcall(function() end)}", "return select('#', pcall(function() end))",
        "return {pcall(function(...) return select('#', ...) end, 1, nil, nil)}",
        "local ok, e = xpcall(function() error({err='E x'}) end, function(e) return e end) return type(e)",
        "local co = coroutine.create(function() return pcall(error, {err='E y'}) end) local a, b, c = coroutine.resume(co) return {tostring(a), tostring(b), type(c)}",
        "local e = redis.pcall('lpush', KEYS[1], 'x') return {type(e), e.err}",
        "redis.setresp(4)", "redis.setresp('x')", "redis.setresp()", "redis.setresp(2, 3)", "redis.setresp(3.7) return 1",
        "return redis.pcall('lpush', KEYS[1], 'x')", "return redis.call('lpush', KEYS[1], 'x')")]
    # A null of RESP3 is nil; false is what the null of RESP2 becomes.
    + [('a',) + ev(RESP3 % body, key) for key, body in (
        ('none', "'get', KEYS[1]"), ('none', "'lpop', KEYS[1]"), ('none', "'hget', KEYS[1], 'f'"),
        ('none', "'zscore', KEYS[1], 'f'"), ('none', "'zrank', KEYS[1], 'f'"), ('none', "'lindex', KEYS[1], 0"),
        ('none', "'spop', KEYS[1]"), ('none', "'getdel', KEYS[1]"), ('none', "'set', KEYS[1], 'v', 'XX'"),
        ('none', "'lpos', KEYS[1], 'q'"), ('none', "'srandmember', KEYS[1]"), ('z', "'zscore', KEYS[1], 'm'"),
        ('none', "'zscore', KEYS[1], 'm'"), ('none', "'geodist', KEYS[1], 'a', 'b'"), ('none', "'getex', KEYS[1]"),
        ('none', "'zrandmember', KEYS[1]"), ('none', "'hrandfield', KEYS[1]"), ('none', "'rpop', KEYS[1], 2"))]
    + [('a',) + ev("redis.setresp(3) local r = redis.call(%s) return {type(r), #r, type(r[1]), type(r[2]), type(r[3])}" % body, key)
       for key, body in (('h', "'hmget', KEYS[1], 'f', 'g', 'f'"), ('none', "'geopos', KEYS[1], 'm'"), ('none', "'zmscore', KEYS[1], 'm'"),
                         ('z', "'zmscore', KEYS[1], 'q', 'm'"))]
    + [('a',) + ev("redis.setresp(2) local r = redis.call('get', KEYS[1]) return {type(r), tostring(r == false)}", 'none'),
       ('a',) + ev("redis.setresp(3) return redis.call('get', KEYS[1])", 'none'),
       ('a',) + ev("redis.setresp(3) return redis.call('hmget', KEYS[1], 'f', 'g', 'f')", 'h')]
    # Numbers a 64-bit integer does not hold.
    + [('a',) + ev('return ' + n) for n in ('1e30', '-1e30', '1/0', '-1/0', '0/0', '3.99', '-3.99', '2^63', '-2^63', '2^62',
                                           '{1e30, 1, 2^64}', '{double=1e30}')]
    + [('a',) + ev(body) for body in (
        "return redis.acl_check_cmd('set', 'k', 'v')", "return redis.acl_check_cmd('nosuch')", "return redis.acl_check_cmd()",
        "return redis.acl_check_cmd({})", "return redis.acl_check_cmd('config', 'nosuch')", "return redis.acl_check_cmd('config', 'get', 'x')",
        "return {err=5}", "return {ok=5}", "return {err='E x', 1}")]
    + [('a',) + ev("local e = redis.pcall(%s) return e.err or 'none'" % body, 's') for body in (
        "'object', 'nosuch'", "'object', 'nosuch', KEYS[1]", "'object'", "'object', 'encoding'", "'xinfo', 'nosuch', KEYS[1]",
        "'nosuch'", "'get'", "'get', KEYS[1], 'x'", "'multi'", "'config', 'nosuch'", "'config', 'get', 'x'", "'config'",
        "'subscribe', 'c'", "'script', 'nosuch'", "'set', KEYS[1]", "'client', 'id'", "'client', 'nosuch'")])


def fields(*names):
    '''The named fields of each row of ACL LOG; of its client-info, the words that can be equal.'''
    def view(reply):
        if not isinstance(reply, list): return reply
        rows = []
        for row in reply:
            pairs = {clean(row[i]): clean(row[i + 1]) for i in range(0, len(row), 2)}
            info = dict(w.split('=', 1) for w in str(pairs.get('client-info', '')).split() if '=' in w)
            rows.append([str(pairs.get(n, info.get(n))) for n in names])
        return rows
    return view


# A user whose rules are not `allcommands` may run scripts; each command answers to those rules.
S1 = "return redis.call('set', KEYS[1], 'v')"
GROUPS['acl-scripts'] = (
    seq('a', ('ACL', 'SETUSER', 'sc', 'on', '>p', '~k*', '&c*', '-@all', '+eval', '+eval_ro', '+evalsha', '+script|load', '+fcall', '+function', '+get', '+multi',
              '+exec', '+object|encoding', '+publish', '+sort', '+incr'),
        ('SET', 'k1', 'x'), ('SET', 'other', 'y'), ('RPUSH', 'kl', '2', '1'),
        ('FUNCTION', 'LOAD', "#!lua name=l\nredis.register_function('f', function(k, a) return redis.call(a[1], k[1], a[2]) end)"),
        ('ACL', 'LOG', 'RESET'))
    + seq('u', ('AUTH', 'sc', 'p'), ev(S1, 'k1'), ev("return redis.call('get', KEYS[1])", 'k1'),
          ev("return redis.pcall('set', KEYS[1], 'v')", 'k1'), ev("local ok, e = pcall(redis.call, 'set', KEYS[1], 'v') return e", 'k1'),
          ev("return redis.call('get', KEYS[1])", 'other'), ('EVAL_RO', "return redis.call('get', KEYS[1])", 1, 'k1'),
          ('EVAL_RO', S1, 1, 'k1'), ev("return redis.call('object', 'encoding', KEYS[1])", 'k1'),
          ev("return redis.call('object', 'nosuch', KEYS[1])", 'k1'),
          ev("return redis.call('nosuch')"), ev("return redis.call('get')"), ev("return redis.call('multi')"),
          ev("return {redis.acl_check_cmd('get', 'k1'), redis.acl_check_cmd('get', 'z'), redis.acl_check_cmd('set', 'k1', 'v'), redis.acl_check_cmd('object', 'encoding', 'k1'), redis.acl_check_cmd('publish', 'd', 'x')}"),
          ev("return {redis.call('get', KEYS[1]), redis.call('get', KEYS[2])}", 'k1', 'k2'), ev("redis.call('get', KEYS[1]) return redis.call('set', KEYS[2], 'v')", 'k1', 'k2'),
          ('FCALL', 'f', 1, 'k1', 'getrange', '0'), ('FCALL', 'f', 1, 'k1', 'append', 'v'),
          ('MULTI',), ev(S1, 'k1'), ev("return redis.call('get', KEYS[1])", 'k1'), ('FCALL', 'f', 1, 'k1', 'append', 'v'), ('EXEC',),
          ('SET', 'k1', 'v'), ('GET', 'k1'))
    + [('a', fields('count', 'reason', 'context', 'object', 'username'), 'ACL', 'LOG'),
       ('a', 'ACL', 'SETUSER', 'sc', '+set'), ('u',) + ev(S1, 'k1'), ('a', 'ACL', 'SETUSER', 'sc', '-incr', '+append'),
       ('u',) + ev("return redis.call('incr', KEYS[1])", 'k9'), ('u', 'FCALL', 'f', 1, 'k1', 'append', 'v'),
       ('a', 'ACL', 'SETUSER', 'default', '-set'), ('a',) + ev(S1, 'k1'), ('a', 'ACL', 'SETUSER', 'default', '+@all'), ('a',) + ev(S1, 'k1')])

INFO = ('count', 'reason', 'context', 'object', 'username', 'name', 'db', 'user', 'resp', 'multi', 'sub', 'flags', 'lib-name')
GROUPS['acl-log'] = (
    seq('a', ('ACL', 'SETUSER', 'lu', 'on', '>p', '~k*', '&c*', '+@all', '-client|kill', '-lpush', '-config'), ('ACL', 'LOG', 'RESET'))
    + seq('u', ('AUTH', 'lu', 'p'), ('CLIENT', 'SETNAME', 'worker-7'), ('CLIENT', 'SETINFO', 'lib-name', 'mylib'),
          ('CLIENT', 'KILL', 'ID', '1'), ('LPUSH', 'k', 'v'), ('GET', 'zz'), ('PUBLISH', 'dd', 'm'), ('CONFIG', 'GET', 'x'),
          ('MULTI',), ('LPUSH', 'k', 'v'), ('GET', 'zz'), ('EXEC',), ('AUTH', 'lu', 'wrong'), ('AUTH', 'nosuch', 'wrong'),
          ('HELLO', '3', 'AUTH', 'lu', 'bad'))
    + [('a', fields(*INFO), 'ACL', 'LOG'), ('a', 'ACL', 'LOG', 'RESET'), ('u', 'MULTI'), ('u', 'GET', 'k'), ('u', 'CLIENT', 'NO-TOUCH', 'on'),
       ('a', 'ACL', 'SETUSER', 'lu', '-get', '-client|no-touch'), ('u', 'EXEC'), ('a', fields(*INFO), 'ACL', 'LOG'),
       ('a', 'ACL', 'LOG', '0'), ('a', 'ACL', 'LOG', 'x')])

GROUPS['small-texts'] = (
    seq('a', ('SELECT', 'abc'), ('SELECT', ''), ('SELECT', '-1'), ('SELECT', '99999999999'), ('SELECT', '99999'), ('SELECT', '0x1'),
        ('ACL', 'GENPASS', 'abc'), ('ACL', 'GENPASS', '-1'), ('ACL', 'GENPASS', '0'), ('ACL', 'GENPASS', '4097'), ('ACL', 'GENPASS', '007'),
        ('ACL', 'GENPASS', '1', '2'), ('ACL', 'GENPASS', '99999999999999999999'),
        ('CONFIG', 'SET', 'latency-monitor-threshold', '-1'), ('CONFIG', 'SET', 'latency-monitor-threshold', 'x'), ('CONFIG', 'SET', 'latency-monitor-threshold', '5'),
        ('DEBUG', 'NOSUCH'), ('DEBUG', 'nosuch', 'a', 'b'), ('nosuch',), ('nosuch', 'a' * 100, 'b' * 100, 'c'), ('n' * 200, 'a'), ('nosuch', 'a\0b', 'c'),
        ('CLIENT', 'REPLY', 'x'),
        ('MULTI',), ('CLIENT', 'REPLY', 'ON'), ('CLIENT', 'REPLY', 'nosuch'), ('SELECT', 'abc'), ('ACL', 'GENPASS', 'abc'), ('EXEC',))
    # A RESP2 subscriber may open no transaction.
    + seq('s', ('SUBSCRIBE', 'a'), ('MULTI',), ('EXEC',), ('DISCARD',), ('WATCH', 'k'), ('UNWATCH',), ('PING',), ('UNSUBSCRIBE', 'a'),
          ('MULTI',), ('SUBSCRIBE', 'q'), ('EXEC',), ('MULTI',), ('PING',))
    + seq('3', ('HELLO', '3', 'AUTH', 'nosuch', 'x'), ('MULTI',), ('PING',), ('EXEC',)))

GROUPS['pubsub-multi'] = (
    seq('s', ('SUBSCRIBE', 'ch1', ), ('PSUBSCRIBE', 'p*'), ('SSUBSCRIBE', 'sh1'))
    + seq('a', ('MULTI',), ('PUBSUB', 'NUMSUB', 'ch1', 'none'), ('PUBSUB', 'CHANNELS'), ('PUBSUB', 'CHANNELS', 'x*'), ('PUBSUB', 'NUMPAT'),
          ('PUBSUB', 'SHARDCHANNELS'), ('PUBSUB', 'SHARDNUMSUB', 'sh1'), ('PUBSUB', 'NUMSUB'), ('PUBSUB', 'HELP'), ('SET', 'k', 'v'),
          ('PUBLISH', 'ch1', 'm'), ('PUBSUB', 'NUMSUB', 'ch1'), ('EXEC',), ('GET', 'k'),
          ('MULTI',), ('PUBSUB', 'NUMPAT', 'x'), ('EXEC',), ('MULTI',), ('PUBSUB', 'nosuch'), ('EXEC',), ('MULTI',), ('PUBSUB',), ('EXEC',),
          ('MULTI',), ('PUBSUB', 'CHANNELS', 'a', 'b'), ('EXEC',), ('PUBSUB', 'NUMPAT'))
    + seq('s', ('read',)))


EVENT_STEPS = (
    ('SET', 'a', '1'), ('RENAME', 'a', 'b'), ('SET', 'a', '2'), ('RENAME', 'a', 'b'), ('RENAME', 'b', 'b'),
    ('RENAMENX', 'b', 'c'), ('COPY', 'c', 'd'), ('COPY', 'c', 'd'), ('COPY', 'c', 'd', 'REPLACE'),
    ('SET', '{t}a', '1'), ('RENAME', '{t}a', '{t}b'), ('SET', '{t}a', '2'), ('RENAME', '{t}a', '{t}b'), ('COPY', '{t}b', '{t}c'),
    ('COPY', '{t}b', '{t}c', 'REPLACE'), ('RENAMENX', '{t}b', '{t}d'),
    ('RPUSH', 'l', '1', '2', '3'), ('LMOVE', 'l', 'm', 'LEFT', 'RIGHT'), ('RPOPLPUSH', 'l', 'm'), ('RPOPLPUSH', 'l', 'm'),
    ('LMOVE', 'm', 'm', 'LEFT', 'RIGHT'), ('RPOPLPUSH', 'none', 'm'), ('BLMOVE', 'm', 'o', 'LEFT', 'RIGHT', '0'),
    ('SORT', 'none'), ('SORT', 'none', 'STORE', 'x'), ('SORT', 'm', 'STORE', 'x'), ('SORT', 'none', 'STORE', 'x'),
    ('PFADD', 'p', 'a'), ('PFMERGE', 'q', 'p', 'none'), ('PFMERGE', 'q', 'p'), ('PFMERGE', 'q2'),
    ('SADD', 's', 'a', 'b'), ('SMOVE', 's', 't', 'a'), ('SMOVE', 's', 't', 'b'), ('SUNIONSTORE', 'v', 't', 'none'),
    ('MULTI',), ('RPUSH', 'l', '1', '2'), ('LMOVE', 'l', 'm2', 'LEFT', 'RIGHT'), ('LMOVE', 'l', 'm2', 'LEFT', 'RIGHT'), ('SET', 'a', '1'),
    ('RENAME', 'a', 'c'), ('COPY', 'c', 'd', 'REPLACE'), ('EXEC',))
GROUPS['event-order'] = (
    seq('a', ('CONFIG', 'SET', 'notify-keyspace-events', 'KEAnm')) + seq('s', ('PSUBSCRIBE', '__keyevent@*'))
    + [step for words in EVENT_STEPS for step in (('a',) + words, ('s', 'events'))])
MOVE_STEPS = (('SET', 'a', '1'), ('MOVE', 'a', '1'), ('SET', 'a', '1'), ('MOVE', 'a', '1'), ('MULTI',), ('MOVE', 'a', '2'), ('EXEC',),
              ('SET', 'e', '1'), ('COPY', 'e', 'e', 'DB', '1'), ('COPY', 'e', 'e', 'DB', '1', 'REPLACE'))
GROUPS['event-order-dbs'] = (
    seq('a', ('CONFIG', 'SET', 'notify-keyspace-events', 'KEAnm')) + seq('s', ('PSUBSCRIBE', '__keyevent@*'))
    + [step for words in MOVE_STEPS for step in (('a',) + words, ('s', 'events'))])

GROUPS['pfcount-watch'] = (
    seq('w', ('PFADD', 'k', 'a', 'b'), ('WATCH', 'k')) + seq('b', ('PFCOUNT', 'k'), ('PFCOUNT', 'k'))
    + seq('w', ('MULTI',), ('PING',), ('EXEC',), ('WATCH', 'k'))
    + seq('b', ('PFCOUNT', 'k'), ('PFCOUNT', 'k', 'k2'), ('MULTI',), ('PFCOUNT', 'k'), ('EXEC',))
    + seq('w', ('MULTI',), ('PING',), ('EXEC',), ('PFADD', 'k', 'c', 'd'), ('EXPIRE', 'k', '1000'), ('WATCH', 'k'))
    + seq('b', ('MULTI',), ('PFCOUNT', 'k'), ('GET', 'other'), ('EXEC',))
    + seq('w', ('MULTI',), ('PING',), ('EXEC',), ('TTL', 'k'), ('WATCH', 'k'))
    + seq('b', ('MULTI',), ('PFCOUNT', 'k'), ('GET', 'other'), ('EXEC',))
    + seq('w', ('MULTI',), ('PING',), ('EXEC',), ('PFADD', 'k', 'e'), ('WATCH', 'k'), ('PFCOUNT', 'k'), ('MULTI',), ('PFCOUNT', 'k'), ('EXEC',),
          ('PFADD', 'k', 'f'), ('WATCH', 'k'), ('MULTI',), ('PFCOUNT', 'k'), ('PFCOUNT', 'k'), ('EXEC',), ('GETRANGE', 'k', '0', '15'),
          ('PFADD', 'k', 'g'), ('WATCH', 'k'))
    + [('b',) + ev("return redis.call('pfcount', KEYS[1])", 'k')] + seq('w', ('MULTI',), ('PING',), ('EXEC',)))

class Own:
    """Here Redis does something else on purpose; this is what this server documents."""
    def __init__(self, text, view=None): self.text, self.view = text, view


def without_id(reply):
    # HELLO's connection id
    return [[x for i, x in enumerate(r) if i != 7] if isinstance(r, list) else r for r in reply]


GROUPS['auth-multi'] = (
    seq('a', ('ACL', 'SETUSER', 'low', 'on', '>p', '~k*', '+@all', '-get'), ('ACL', 'SETUSER', 'top', 'on', '>p', '~*', '&*', '+@all'), ('SET', 'k', 'v'),
        ('MULTI',), ('GET', 'k'), ('AUTH', 'low', 'p'), ('GET', 'k'), ('SET', 'z', '1'), ('SET', 'k', '2'), ('ACL', 'WHOAMI'), ('EXEC',),
        ('ACL', 'WHOAMI'), ('GET', 'k'), ('AUTH', 'top', 'p'),
        ('MULTI',), ('HELLO', '2', 'AUTH', 'low', 'p'), ('GET', 'k'), ('AUTH', 'top', 'p'), ('GET', 'k')) + [('a', without_id, 'EXEC')]
    + seq('a', ('MULTI',), ('HELLO', '2', 'SETNAME', 'auth', 'AUTH', 'low', 'p'), ('GET', 'k')) + [('a', without_id, 'EXEC')]
    + seq('a', ('AUTH', 'top', 'p'), ('ACL', 'WHOAMI'))
    # Redis sends nothing for a refused AUTH inside EXEC, and its client then waits for ever.
    + seq('w', ('MULTI',), ('AUTH', 'low', 'wrong'), ('GET', 'k'))
    + [('w', Own("[{'error': 'WRONGPASS invalid username-password pair or user is disabled.'}, '2']"), 'EXEC')])


# Every command of an EXEC is checked with the permissions that its user has when it runs, also if the transaction itself has made,
# changed or deleted that user. One connection for each case, because most of them end as another user.
READER, ALL = ('on', '>p', '~*', '+@read', '+acl|whoami'), ('on', '>p', '~*', '&*', '+@all')
GET, SET = "return redis.call('GET', KEYS[1])", "return redis.call('SET', KEYS[1], 'v')"


def own(who, before, *steps):
    return seq('a', ('SET', 'x', '0'), *before) + seq(who, ('MULTI',), *steps, ('SET', 'x', who), ('GET', 'x')) + [
        (who, without_id, 'EXEC')] + seq('a', ('GET', 'x'))


GROUPS['exec-users'] = (
    # made there, in every way to log in; the same user twice, with other rules each time
    own('b', (), ('ACL', 'SETUSER', 'b1', *READER), ('AUTH', 'b1', 'p'), ('ACL', 'WHOAMI'))
    + own('c', (), ('ACL', 'SETUSER', 'c1', *READER), ('HELLO', '2', 'AUTH', 'c1', 'p'))
    + own('d', (), ('ACL', 'SETUSER', 'd1', *READER), ('AUTH', 'd1', 'p'), ('SET', 'y', '1'), ('AUTH', 'default', 'any'), ('SET', 'y', '2'),
          ('ACL', 'SETUSER', 'd1', '+set'), ('SET', 'y', '3'), ('AUTH', 'd1', 'p'), ('SET', 'y', '4'), ('DEL', 'y'))
    # there before, and changed: rules, password, one's own rules, back again; a change that is an error changes nothing
    + own('e', [('ACL', 'SETUSER', 'e1', *ALL)], ('ACL', 'SETUSER', 'e1', '-set'), ('AUTH', 'e1', 'p'))
    + own('f', [('ACL', 'SETUSER', 'f1', *ALL)], ('ACL', 'SETUSER', 'f1', 'resetpass', '>new', '-set'), ('AUTH', 'f1', 'new'))
    + own('g', [('ACL', 'SETUSER', 'default', '+@all')], ('ACL', 'SETUSER', 'default', '-set'), ('SET', 'y', '1'), ('ACL', 'SETUSER', 'default', '+set', '+nosuch'),
          ('SET', 'y', '2'), ('ACL', 'SETUSER', 'default', '+set'), ('SET', 'y', '3'), ('ACL', 'SETUSER', 'default', '-set'))
    + seq('g', ('ACL', 'SETUSER', 'default', '+@all'))
    # deleted and made again
    + own('h', [('ACL', 'SETUSER', 'h1', *ALL)], ('ACL', 'DELUSER', 'h1'), ('ACL', 'SETUSER', 'h1', *READER), ('AUTH', 'h1', 'p'))
    # from the file: with a user that the server had forgotten, without one that it knows; and what SAVE wrote a moment before
    + own('i', [('ACL', 'SETUSER', 'i1', *READER), ('ACL', 'SAVE'), ('ACL', 'DELUSER', 'i1')], ('ACL', 'LOAD'), ('AUTH', 'i1', 'p'))
    + own('j', [('ACL', 'SETUSER', 'j1', *ALL), ('ACL', 'SAVE')], ('ACL', 'SETUSER', 'j1', '-set'), ('ACL', 'SAVE'), ('ACL', 'SETUSER', 'j1', '+set'), ('ACL', 'LOAD'),
          ('AUTH', 'j1', 'p'))
    # keys and channels, in commands with several of them
    + own('k', (), ('ACL', 'SETUSER', 'k1', 'on', 'nopass', '~a*', '&a*', '+@all'), ('AUTH', 'k1', 'x'), ('MSET', 'a1', '1', 'a2', '2'), ('MSET', 'a1', '3', 'b2', '3'),
          ('COPY', 'a1', 'b1'), ('COPY', 'a1', 'a3'), ('MGET', 'a1', 'a2', 'a3'), ('PUBLISH', 'a', 'm'), ('PUBLISH', 'b', 'm'), ('SUBSCRIBE', 'a'), ('SUBSCRIBE', 'b'))
    # scripts ask again for each command that they run; there also behind a plain AUTH
    + own('l', [('SET', 'k', 'v'), ('ACL', 'SETUSER', 'l1', *ALL, '-get')], ev(GET, 'k'), ('AUTH', 'l1', 'p'), ev(GET, 'k'), ev(SET, 'k'), ('AUTH', 'default', 'x'),
          ev(GET, 'k'), ('AUTH', 'l1', 'p'))
    + own('m', (), ('ACL', 'SETUSER', 'm1', *ALL, '-get'), ('AUTH', 'm1', 'p'), ev(GET, 'k'), ev(SET, 'k'), ('ACL', 'SETUSER', 'm1', '+get', '-set'), ev(GET, 'k'),
          ev(SET, 'k'), ev("return {redis.call('GET', KEYS[1]), redis.call('GET', KEYS[2])}", 'k', 'k'))
    # HELLO that answers with an error logs nobody in, whatever stands behind AUTH; the last AUTH counts
    + own('n', [('ACL', 'SETUSER', 'n1', *ALL, '-set')], ('HELLO', '9', 'AUTH', 'n1', 'p'), ('SET', 'y', '1'), ('HELLO', '2', 'AUTH', 'n1', 'p', 'NONSENSE'),
          ('SET', 'y', '2'), ('HELLO', '2', 'AUTH', 'n1', 'p', 'SETNAME', 'a b'), ('SET', 'y', '3'), ('HELLO', '2', 'AUTH', 'n1', 'no', 'AUTH', 'n1', 'p'))
    # AUTH with a password alone is an error as long as the default user needs none
    + own('o', [('ACL', 'SETUSER', 'o1', *ALL)], ('AUTH', 'o1', 'p'), ('ACL', 'SETUSER', 'o1', '-set'), ('AUTH', 'x'))
    # The password of the default user and the channels of new users come from CONFIG, in its turn among the others.
    + own('p', [('ACL', 'SETUSER', 'p1', *ALL)], ('AUTH', 'p1', 'p'), ('ACL', 'SETUSER', 'p1', '-set'), ('CONFIG', 'SET', 'requirepass', 'one'), ('AUTH', 'one'),
          ('CONFIG', 'SET', 'requirepass', 'two'), ('SET', 'y', '1'), ('AUTH', 'p1', 'p'), ('SET', 'y', '2'), ('AUTH', 'two'), ('CONFIG', 'SET', 'requirepass', ''))
    + own('q', (), ('CONFIG', 'SET', 'acl-pubsub-default', 'allchannels'), ('ACL', 'SETUSER', 'q1', 'on', 'nopass', '~*', '+@all'),
          ('CONFIG', 'SET', 'acl-pubsub-default', 'resetchannels'), ('ACL', 'SETUSER', 'q2', 'on', 'nopass', '~*', '+@all'), ('AUTH', 'q1', 'x'), ('PUBLISH', 'c', 'm'),
          ('AUTH', 'q2', 'x'), ('PUBLISH', 'c', 'm'))
    # Its own user deleted: the rest runs as the default user. Redis then closes the connection without a reply, this server after it.
    + seq('a', ('SET', 'x', '0'), ('ACL', 'SETUSER', 'r1', *ALL)) + seq('r', ('AUTH', 'r1', 'p'), ('MULTI',), ('ACL', 'SETUSER', 'default', '-set'), ('ACL', 'DELUSER', 'r1'),
          ('SET', 'x', '1'), ('GET', 'x'), ('ACL', 'SETUSER', 'default', '+set'), ('SET', 'z', '1'), ('GET', 'z'))
    + [('r', Own("['OK', 1, 'NOPERM', '0', 'OK', 'OK', '1']", lambda r: [x if not isinstance(x, dict) else x['error'].split()[0] for x in r]), 'EXEC')]
    + seq('a', ('GET', 'x'), ('GET', 'z'))
    # who was refused, in the log
    + [('a', lambda rows: sorted({(row[9], row[3], row[5], row[7]) for row in rows}), 'ACL', 'LOG', '100')])


GROUPS['output-limit'] = (
    seq('a', ('SET', 'big', 'x' * 200000), ('SET', 'small', 'y' * 500), ('CONFIG', 'SET', 'client-output-buffer-limit', 'normal 1 2 3'))
    + seq('b', ('PING',), ('GET', 'small'), ('CONFIG', 'GET', 'client-output-buffer-limit'), ('MULTI',), ('GET', 'small'), ('EXEC',),
          ('GET', 'big'), ('PING',), ('CONFIG', 'SET', 'client-output-buffer-limit', 'normal 0 0 0'), ('STRLEN', 'big'))
    + [('b', lambda r: len(r), 'GET', 'big')])


def script_memory(reply):
    """Which of Redis's fields say that the sources of ten large scripts are there."""
    info = dict(line.split(b':', 1) for line in reply.split(b'\r\n') if b':' in line)
    return [(name, int(info[name.encode()]) > 9000000) if name.encode() in info else 'no ' + name
            for name in ('used_memory_scripts_eval', 'used_memory_scripts', 'used_memory_functions')] + [
        name for name in ('used_memory_scripts_human', 'used_memory_rss_human', 'used_memory_peak_perc', 'used_memory_dataset_perc',
                          'mem_fragmentation_bytes', 'total_system_memory_human') if name.encode() not in info]


LIBRARY = "#!lua name=l%d\nredis.register_function('f%d', function() return 1 end)"
GROUPS['script-memory'] = (
    [('a', script_memory, 'INFO', 'memory'), ('a', 'CONFIG', 'SET', 'maxmemory', '9mb')]
    + [('a', 'SCRIPT', 'LOAD', 'return %d --' % i + 'x' * 1000000) for i in range(10)]
    + [('a', script_memory, 'INFO', 'memory')]
    + seq('a', ('FUNCTION', 'LOAD', LIBRARY % (1, 1)), ('GET', 'none'), ('SCRIPT', 'FLUSH', 'SYNC'), ('FUNCTION', 'LOAD', LIBRARY % (2, 2)))
    + [('a', script_memory, 'INFO', 'memory')])


# An EXEC is asked for room once, when it begins, and then runs to its end, whichever shards its keys
# are on. OVER writes 10 MB with two commands that bring one byte each, so its queue is small.
OVER = ('MULTI',), ('SETRANGE', 'big', '5000000', 'x'), ('SETRANGE', 'big2', '5000000', 'x')
GROUPS['exec-oom'] = (
    seq('a', ('SET', 'k', 'old'), ('CONFIG', 'SET', 'maxmemory-policy', 'noeviction'), ('CONFIG', 'SET', 'maxmemory', '8mb'),
        # an eighth of the limit has room, wherever it lies
        ('MULTI',), ('SET', 'small', 'v'), ('MSET', 'k', 'z' * 1000000, 'k2', 'v'), ('EXEC',),
        ('STRLEN', 'k'), ('GET', 'k2'), ('GET', 'small'),
        # it passes the limit itself and goes on: one key, several shards, a script, a copy
        *OVER, ('SET', 'one', 'v'), ('MSET', *(x for i in range(20) for x in ('m%d' % i, 'v'))), ('COPY', 'k', 'k3'),
        ('EVAL', "return redis.call('SET', KEYS[1], 'v')", '1', 'scripted'), ('RPUSH', 'list', 'a', 'b'), ('EXEC',),
        ('MGET', 'one', 'm0', 'm19', 'scripted'), ('STRLEN', 'k3'), ('LLEN', 'list'))
    + [step for policy in ('noeviction', 'volatile-lru') for step in  # volatile-lru finds no key that it may evict
       # above the limit a write is not even queued, and what frees memory runs
       seq('a', ('CONFIG', 'SET', 'maxmemory-policy', policy), ('SET', 'two', 'v'), ('MULTI',), ('SET', 'two', 'v'), ('EXEC',),
           ('MULTI',), ('DEL', 'big'), ('DEL', 'big2'), ('EXEC',),
           # below it when it was queued, above it when EXEC comes
           ('MULTI',), ('SET', 'two', 'v'), ('MSET', 'm0', 'new', 'm1', 'new'))
       + seq('b', *OVER, ('EXEC',)) + seq('a', ('EXEC',), ('MGET', 'two', 'm0', 'm1'))]
    # more than the whole limit is refused when it is queued
    + seq('a', ('DEL', 'big', 'big2'), ('MULTI',), ('SET', 'small', 'w'), ('MSET', 'k', 'z' * 9000000, 'k2', 'w'), ('DISCARD',), ('GET', 'small')))

GROUPS['busy-caching'] = (
    seq('a', ('CONFIG', 'SET', 'busy-reply-threshold', '50'))
    + [step for words in (('PING',), ('DISCARD',), ('EXEC',), ('MULTI',), ('CLIENT', 'NO-EVICT', 'off')) for step in
       [('t', len, 'HELLO', '3')] + seq('t', ('CLIENT', 'TRACKING', 'ON', 'OPTIN'), ('CLIENT', 'CACHING', 'YES'), ('CLIENT', 'TRACKINGINFO'))
       + [('b', 'send') + ev('while true do end'), ('b', 'sleep', 0.5), ('t',) + words, ('a', 'SCRIPT', 'KILL'),
          ('b', lambda r: 'killed', 'read'), ('t', 'CLIENT', 'TRACKINGINFO'), ('t', 'RESET')]])


USER = ('ACL', 'SETUSER', 'u', 'reset', 'on', 'nopass', '~*', '&*', '+@all')
LOGIN = (('HELLO', '3', 'AUTH', 'u', 'x', 'SETNAME', 'n'),)
# A client that ends itself with an ACL command still gets the reply, and nothing after it runs.
GROUPS['acl-self-kill'] = (
    [('a',) + USER] + [('u', len) + LOGIN[0]] + seq('u', ('SUBSCRIBE', 'c'), ('ACL', 'SETUSER', 'u', 'resetchannels'), ('read',))
    + [('a',) + USER] + [('u', len) + LOGIN[0]]
    + seq('u', ('raw', b'ACL DELUSER u\r\nSET after 1\r\n'), ('read',)) + seq('a', ('GET', 'after'), ('ACL', 'USERS'))
    + [('a',) + USER] + [('w', len) + LOGIN[0]]
    + seq('w', ('MULTI',), ('SET', 'in', '1'), ('ACL', 'DELUSER', 'u'), ('SET', 'in2', '2'))
    # Redis breaks its reply off after the ACL command; here EXEC answers in full.
    + [('w', Own("['OK', 1, 'OK']"), 'EXEC')]
    + seq('a', ('MGET', 'in', 'in2'), ('ACL', 'USERS'))
    # Another client of the same user ends too, and one that keeps its rights stays.
    + [('a',) + USER] + [('u', len) + LOGIN[0], ('v', len) + LOGIN[0]] + seq('u', ('ACL', 'SETUSER', 'u', '+get'), ('PING',))
    + seq('v', ('ACL', 'DELUSER', 'u'), ('read',)) + seq('u', ('read',)) + seq('a', ('PING',)))


def slow_commands(reply):
    """The words of the rows of SLOWLOG that are of CONFIG, whichever worker ran them."""
    return sorted([w.decode() for w in row[3]] for row in reply if row[3][0].lower() == b'config')


SECRET = ('masterauth', 'masteruser', 'tls-key-file-pass', 'tls-client-key-file-pass', 'requirepass')
# The value of a sensitive setting is in no log, also where this server does not use the setting.
GROUPS['sensitive-settings'] = (
    seq('a', ('CONFIG', 'SET', 'slowlog-log-slower-than', '0'), ('SLOWLOG', 'RESET'))
    + [('a', 'CONFIG', 'SET', 'timeout', '0', name, '') for name in SECRET]
    + [('a', slow_commands, 'SLOWLOG', 'GET', '-1')])


# An image is loaded in full, also over maxmemory; only the writes after it are refused.
GROUPS['reload-oom'] = (
    seq('a', *[('SET', 'k%d' % i, 'v' * 100) for i in range(20)])
    + seq('a', ('CONFIG', 'SET', 'maxmemory-policy', 'noeviction', 'maxmemory', '1'), ('DEBUG', 'RELOAD'), ('DBSIZE',),
          ('STRLEN', 'k7'), ('SET', 'more', 'v'), ('DEBUG', 'RELOAD'), ('DBSIZE',), ('CONFIG', 'SET', 'maxmemory', '0'),
          ('SET', 'more', 'v'), ('DBSIZE',)))

# A limit that holds no key at all refuses the writes of a script on an empty server, too.
OOM_LIBRARY = "#!lua name=oom\nredis.register_function('w', function(k) return redis.call('SET', k[1], 1) end)"
GROUPS['script-oom'] = (
    seq('a', ('FUNCTION', 'LOAD', OOM_LIBRARY), ('CONFIG', 'SET', 'maxmemory-policy', 'noeviction', 'maxmemory', '1'), ('SET', 'x', '1'))
    + [('a', 'EVAL', text, '1', 'x') for text in (
        "return redis.call('SET', KEYS[1], 1)", "return redis.pcall('SET', KEYS[1], 1)", "return redis.call('GET', KEYS[1])",
        "#!lua\nreturn 1", "#!lua flags=no-writes\nreturn 1")]
    + seq('a', ('FCALL', 'w', '1', 'x'), ('EXISTS', 'x'), ('EVAL', "#!lua flags=allow-oom\nreturn redis.call('SET', KEYS[1], 1)", '1', 'x'),
          ('EXISTS', 'x'), ('CONFIG', 'SET', 'maxmemory', '0'), ('FCALL', 'w', '1', 'x')))

# The command that turns the slow log off is not logged, on whichever worker its connection is.
GROUPS['slowlog-off'] = [step for i in range(32) for step in
                         seq('a', ('CONFIG', 'SET', 'slowlog-log-slower-than', '0'), ('SLOWLOG', 'RESET'))
                         + seq('c%d' % i, ('CONFIG', 'SET', 'slowlog-log-slower-than', '-1'), ('SLOWLOG', 'LEN'))]


def pubsub_memory(reply):
    """More than a megabyte of names: a figure of ours, Redis counts them in used_memory."""
    return [int(line.split(b':')[1]) > 1000000 for line in reply.split(b'\r\n') if line.startswith(b'used_memory_pubsub:')]


def second_length(reply):
    return len(reply[1]) if isinstance(reply, list) else reply


GROUPS['subscribe-oom'] = (
    [('b', second_length, 'SUBSCRIBE', 'm' * 1100000), ('a', Own('[True]', pubsub_memory), 'INFO', 'memory'),
     ('b', second_length, 'UNSUBSCRIBE', 'm' * 1100000), ('a', Own('[False]', pubsub_memory), 'INFO', 'memory')]
    + seq('a', ('CONFIG', 'SET', 'maxmemory', '20mb', 'maxmemory-policy', 'noeviction'))
    + [step for kind in ('', 'P', 'S') for step in seq('s' + kind, (kind + 'SUBSCRIBE', 'few'), (kind + 'UNSUBSCRIBE', 'few'))]
    + [('s' + kind, second_length, kind + 'SUBSCRIBE', 'n' * 25000000) for kind in ('', 'P', 'S')]
    + seq('a', ('CONFIG', 'SET', 'maxmemory', '0')) + [('b', second_length, 'SUBSCRIBE', 'n' * 25000000)])


def show(value):
    return repr(clean(value))


def run_group(server, name):
    """The replies in order, a closed connection as such."""
    conns, rows = {}, []
    try:
        for step in GROUPS[name]:
            who, words = step[0], list(step[1:])
            view = words.pop(0) if callable(words[0]) or isinstance(words[0], Own) else None
            if words[0] == 'sleep':
                time.sleep(words[1])
                continue
            if who not in conns: conns[who] = Resp(server.port)
            try:
                if words[0] == 'read': reply = conns[who].read()
                elif words[0] == 'events':
                    # Everything that came before a message of our own. Another worker may still
                    # be sending the events of the last command, so it comes a little later.
                    time.sleep(0.05)
                    marker = ('__keyevent@*', '__keyevent@end')
                    conns['a'].cmd('PUBLISH', marker[1], 'end')
                    reply = []
                    while not reply or reply[-1][0] != marker[1]:
                        reply.append([x.decode() for x in conns[who].read()[2:]])
                    reply.pop()
                elif words[0] == 'raw':
                    conns[who].sock.sendall(words[1])
                    reply = conns[who].read()
                elif words[0] == 'send':
                    conns[who].sock.sendall(b''.join([b'*%d\r\n' % (len(words) - 1)] + [
                        b'$%d\r\n%s\r\n' % (len(str(w).encode()), str(w).encode()) for w in words[1:]]))
                    continue
                else: reply = conns[who].cmd(*words)
            except (AssertionError, OSError) as exc:
                reply = 'closed' if 'missing RESP reply' in str(exc) else 'no reply: ' + type(exc).__name__
                conns.pop(who).__exit__()
            if isinstance(view, Own):
                rows.append(((who,) + tuple(words), view.text if server.run.oracle else show(view.view(reply) if view.view else reply)))
                continue
            if view: reply = view(reply)
            rows.append(((who,) + tuple(words), show(reply)))
    finally:
        for c in conns.values(): c.__exit__()
    return rows


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--group', action='append', choices=sorted(GROUPS))
    p.add_argument('--legs', default=','.join(LEGS))
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    args.databases = 16
    groups, bad, reference = args.group or sorted(GROUPS), 0, {}
    boots = [(args.oracle, True, 'redis', [])] + [
        (args.binary, False, leg, LEGS[leg]) for leg in args.legs.split(',')]
    runs = {}
    for binary, oracle, leg, extra in boots:
        if oracle not in runs: runs[oracle] = Run(args, binary, oracle)
        for name in groups:
            if leg == 'db1' and name == 'event-order-dbs': continue  # it needs a second database
            extra_here = list(extra) + ['--enable-debug-command', 'yes']
            if name == 'exec-users':
                (args.output / f'{leg}.acl').write_text('')
                extra_here += ['--aclfile', str(args.output / f'{leg}.acl')]
            with Server(runs[oracle], leg + '-' + name, '1s', extra=extra_here) as server:
                rows = run_group(server, name)
            if oracle:
                reference[name] = rows
                continue
            wrong = [(a, r, b) for (a, r), (_, b) in zip(reference[name], rows) if r != b]
            bad += len(wrong)
            print(f'{leg} {name}: {len(rows)} steps, {len(wrong)} differ', flush=True)
            for step, want, got in wrong:
                print(f'  {str(step)[:260]}\n    Redis: {want[:1500]}\n    here:  {got[:1500]}', flush=True)
    print(f'redis_same: {bad} differences', flush=True)
    return bool(bad)


if __name__ == '__main__':
    sys.exit(main())
