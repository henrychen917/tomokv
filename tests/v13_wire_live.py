"""Wire correctness suite. Run one private arm and save exact frames including queue replies."""
import argparse
from collections import Counter
from contextlib import closing
from pathlib import Path
import select
import sys
import time

import _netfix
from _lib import Conn

OK = b'+OK\r\n'
SYNTAX = b'-ERR syntax error\r\n'
INTEGER = b'-ERR value is not an integer or out of range\r\n'
BAD_ID = b'-ERR Invalid stream ID specified as stream command argument\r\n'
WRONGTYPE = b'-WRONGTYPE Operation against a key holding the wrong kind of value\r\n'
MAX = 2**63 - 1
UMAX = 2**64 - 1


def bulk(b):
    return b'$%d\r\n%s\r\n' % (len(b), b)


class Peer(Conn):
    def frame(self):
        line = self.file.readline()
        assert line.endswith(b'\r\n'), line
        kind = line[:1]
        if kind in (b'$', b'=') and not line.startswith(b'$-'):
            body = self.file.read(int(line[1:]) + 2)
            assert body.endswith(b'\r\n')
            return line + body
        if kind in (b'*', b'%', b'~', b'>'):
            n = int(line[1:]) * (2 if kind == b'%' else 1)
            return line + b''.join(self.frame() for _ in range(n))
        return line

    def raw_cmd(self, *args):
        self.send(*args)
        return self.frame()


def fields(line):
    return dict(word.split(b'=', 1) for word in line.strip().split() if b'=' in word)


class Suite:
    def __init__(self, args):
        self.a = args
        self.ran, self.failed = Counter(), Counter()
        self.receipt = []

    def peer(self):
        c = Peer('127.0.0.1', self.a.port, timeout=5)
        assert isinstance(c.must('HELLO', self.proto), list)
        return closing(c)

    def check(self, row, name, got, want):
        self.ran[row] += 1
        line = f'{row} RESP{self.proto} {name} {got!r}'
        self.receipt.append(line)
        if got != want:
            self.failed[row] += 1
            print('FAIL', line, 'expected', repr(want), flush=True)

    def both(self, c, row, args, want):
        self.check(row, args, c.raw_cmd(*args), want)
        assert c.raw_cmd('MULTI') == OK
        pair = c.raw_cmd(*args), c.raw_cmd('EXEC')
        self.check(row, f'EXEC {args}', pair, (b'+QUEUED\r\n', b'*1\r\n' + want))

    def names(self):
        err = b' cannot contain spaces, newlines or special characters.\r\n'
        with self.peer() as c:
            c.must('CLIENT', 'SETNAME', 'keep')
            self.check('R.C03', 'HELLO', c.raw_cmd('HELLO', 5-self.proto, 'SETNAME', b'\xc3\xa9'),
                       b'-ERR Client names' + err)
            self.check('R.C03', 'retained', (c.cmd('CLIENT', 'GETNAME'), fields(c.must('CLIENT', 'INFO'))[b'resp']),
                       (b'keep', str(self.proto).encode()))
        with self.peer() as c:
            for args, label in [(('SETNAME',), b'Client names'), (('SETINFO', 'LIB-NAME'), b'LIB-NAME'),
                                (('SETINFO', 'LIB-VER'), b'LIB-VER')]:
                for text in (b' ', b'\x1f', b'\x7f', b'\x80', b'\xc3\xa9'):
                    self.both(c, 'R.C03', ('CLIENT', *args, text), b'-ERR ' + label + err)
                self.both(c, 'R.C03', ('CLIENT', *args, b'!~\x00 \xff'), OK)
            self.check('R.C03', 'GETNAME', c.raw_cmd('CLIENT', 'GETNAME'), bulk(b'!~\x00 \xff'))
            c.must('CLIENT', 'SETNAME', '')
            self.check('R.C03', 'cleared', c.raw_cmd('CLIENT', 'GETNAME'), self.nil)

    def reset(self, admin):
        def count():
            return int(dict(x.split(b':', 1) for x in admin.must('INFO', 'STATS').splitlines()
                            if b':' in x)[b'client_no_touch_ops'])

        saved = admin.must('CONFIG', 'GET', 'maxmemory')[1]
        admin.must('CONFIG', 'SET', 'maxmemory', '256mb')
        try:
            for tracked in (False, True):
                with self.peer() as c:
                    if tracked:
                        c.must('CLIENT', 'TRACKING', 'ON')
                    c.must('CLIENT', 'NO-TOUCH', 'ON')
                    first = count()
                    c.must('GET', 'probe')
                    armed = count()
                    assert armed > first, 'owner did not observe NO-TOUCH'
                    assert c.raw_cmd('RESET') == b'+RESET\r\n'
                    before = count()
                    c.must('GET', 'probe')
                    self.check('R.C04', f'tracked={tracked}', count() - before, 0)
        finally:
            admin.must('CONFIG', 'SET', 'maxmemory', saved)

    def flags(self, admin):
        with self.peer() as c:
            cid = c.must('CLIENT', 'ID')

            def view(label, expected, redir=-1, monitor=False):
                for name, peer, args in [('LIST', admin, ('LIST', 'ID', cid)),
                                         ('INFO', c, ('INFO',))]:
                    if monitor and name == 'INFO':
                        continue
                    values = fields(peer.must('CLIENT', *args))
                    self.check('R.C05', label + ' ' + name,
                               (values[b'flags'], int(values[b'redir'])), (expected, redir))

            c.must('CLIENT', 'TRACKING', 'ON', 'BCAST')
            view('bcast', b'tB', 0)
            c.must('CLIENT', 'TRACKING', 'OFF')
            view('off', b'N')
            c.must('MULTI')
            c.must('CLIENT', 'TRACKING', 'ON', 'BCAST')
            self.check('R.C05', 'tracking child', c.raw_cmd('EXEC'), b'*1\r\n' + OK)
            view('queued bcast', b'tB', 0)
            c.must('CLIENT', 'TRACKING', 'OFF')
            c.must('WATCH', 'watched')
            admin.must('INCR', 'watched')
            view('dirty', b'd')
            c.must('UNWATCH')
            view('clean', b'N')
            with self.peer() as dest:
                target = dest.must('CLIENT', 'ID')
                c.must('CLIENT', 'TRACKING', 'ON', 'REDIRECT', target)
                c.must('GET', 'lost')
                view('redirect', b't', target)
            deadline = time.monotonic() + c.sock.gettimeout()
            while fields(admin.must('CLIENT', 'LIST', 'ID', target)):
                assert time.monotonic() < deadline, 'redirect still connected'
            admin.must('INCR', 'lost')
            if self.proto == 3:
                self.check('R.C05', 'broken push', c.read(), [b'tracking-redir-broken', target])
            else:
                # The redirect notification is asynchronous. Require TRACKINGINFO to
                # confirm actual loss before checking the two independent renderers.
                while b'broken_redirect' not in c.must('CLIENT', 'TRACKINGINFO')[1]:
                    assert time.monotonic() < deadline, 'redirect error not observed'
            view('broken', b'tR', target)
            c.must('CLIENT', 'TRACKING', 'OFF')
            view('off after loss', b'N')
            c.must('MONITOR')
            view('monitor', b'O', monitor=True)

    def strings(self, c):
        c.must('SET', 'bits', b'\0')
        self.both(c, 'R.C08', ('BITFIELD', 'bits', 'OVERFLOW', 'FAIL', 'INCRBY', 'u1', 0, 2,
                               'INCRBY', 'i1', 0, 1), b'*2\r\n' + self.nil * 2)
        self.check('R.C08', 'unchanged', c.raw_cmd('GET', 'bits'), bulk(b'\0'))
        c.must('ZADD', 'z', 1, 'm')
        for args in [('GEODIST', 'z', 'a', 'b', 'm', 'extra'), ('ZPOPMIN', 'z', 1, 'extra'),
                     ('ZPOPMAX', 'z', 'bad', 'extra'), ('BITPOS', 'bits', 1, 0, 1, 'BIT', 'extra'),
                     ('FLUSHDB', 'SYNC', 'ASYNC'), ('FLUSHALL', 'ASYNC', 'extra'),
                     ('FLUSHDB', 'invalid'), ('FLUSHALL', 'invalid')]:
            self.both(c, 'R.C16', args, SYNTAX)
        self.both(c, 'R.C16', ('BITPOS', 'bits', 'bad', 0, 1, 'BIT', 'extra'), INTEGER)
        self.check('R.C16', 'unchanged', (c.must('ZCARD', 'z'), c.must('GET', 'bits')), (1, b'\0'))
        for cmd in ('ZRANK', 'ZREVRANK', 'LPOP', 'RPOP'):
            args = (cmd, 'z', 'x', 'y', 'z')
            err = b"-ERR wrong number of arguments for '%s' command\r\n" % cmd.lower().encode()
            self.both(c, 'R.C16', args, err)
            args = (cmd,)
            c.must('MULTI')
            self.check('R.C16', 'queue ' + cmd, (c.raw_cmd(*args), c.raw_cmd('EXEC')),
                       (err, b'-EXECABORT Transaction discarded because of previous errors.\r\n'))
        c.must('MULTI')
        c.must('SET', 'sibling', 'kept')
        queued = c.raw_cmd('FLUSHALL', 'ASYNC', 'SYNC')
        c.must('GET', 'sibling')
        self.check('R.C16', 'siblings', (queued, c.raw_cmd('EXEC'), c.raw_cmd('GET', 'sibling')),
                   (b'+QUEUED\r\n', b'*3\r\n' + OK + SYNTAX + bulk(b'kept'), bulk(b'kept')))
        if not self.a.reference:
            for cmd in ('FLUSHALL', 'FLUSHDB'):
                c.must('MULTI')
                self.check('R.C16', 'policy ' + cmd, c.raw_cmd(cmd, 'SYNC'),
                           b'-ERR Command not allowed inside a transaction\r\n')
                c.must('DISCARD')

        for key in ('bits', 'absent'):
            base = ('MEMORY', 'USAGE', key)
            size = c.raw_cmd(*base)
            assert (int(size[1:]) > 0 if key == 'bits' else size == self.nil)
            for value, expected in [(0, size), (MAX, size), (-1, SYNTAX), (-MAX-1, SYNTAX),
                                    ('01', INTEGER), ('-0', INTEGER), ('+1', INTEGER), (MAX+1, INTEGER),
                                    ('x', INTEGER), (b'1\0', INTEGER)]:
                self.both(c, 'R.C27', (*base, 'SAMPLES', value), expected)
            for tail, expected in [(('samples', 2, 'Samples', 0), size), (('samples', 1, 'x'), SYNTAX),
                                   (('samples', 'bad', 'x'), INTEGER), (('x', 1, 'samples', 'bad'), SYNTAX),
                                   (('samples',), SYNTAX), (('samples', 1, 'samples', 'bad'), INTEGER)]:
                self.both(c, 'R.C27', (*base, *tail), expected)

        c.must('ZADD', 'scores', '0.1', 'x')
        for encoding, text in [(b'listpack', b'0.1'), (b'skiplist', b'0.10000000000000001')]:
            if encoding == b'skiplist':
                c.must('ZADD', 'scores', 1, b'y' * 65)
            self.check('R.C33', 'encoding', c.must('OBJECT', 'ENCODING', 'scores'), encoding)
            self.both(c, 'R.C33', ('ZSCAN', 'scores', 0, 'MATCH', 'x', 'COUNT', 100),
                      b'*2\r\n' + bulk(b'0') + b'*2\r\n' + bulk(b'x') + bulk(text))
            self.both(c, 'R.C33', ('ZSCORE', 'scores', 'x'),
                      b',0.1\r\n' if self.proto == 3 else bulk(b'0.1'))

    def streams(self, c):
        for i in (1, 2):
            c.must('XADD', 's', f'{i}-0', 'f', 'v')
        entry = b'*2\r\n$3\r\n1-0\r\n*2\r\n$1\r\nf\r\n$1\r\nv\r\n'
        one = b'*1\r\n' + entry
        two = b'*2\r\n' + entry + entry.replace(b'1-0', b'2-0')
        header = (b'%1\r\n' if self.proto == 3 else b'*1\r\n*2\r\n') + bulk(b's')
        for cmd, lo, hi in [('XRANGE', '-', '+'), ('XREVRANGE', '+', '-')]:
            for n in (0, -1):
                for key, value in [('absent', b'*0\r\n'), ('bits', WRONGTYPE), ('s', self.null_array)]:
                    self.both(c, 'R.C17', (cmd, key, lo, hi, 'COUNT', n), value)
                self.both(c, 'R.C17', (cmd, 's', 'bad', hi, 'COUNT', n), BAD_ID)
            self.both(c, 'R.C17', (cmd, 's', lo, 'bad', 'COUNT', 'x'), BAD_ID)
            self.both(c, 'R.C17', (cmd, 's', lo, hi, 'COUNT', 1, 'COUNT', 0), self.null_array)

        c.must('XGROUP', 'CREATE', 's', 'g', 0)
        for prefix, tail in [(('XREAD',), ('STREAMS', 's', '0')),
                             (('XREADGROUP', 'GROUP', 'g', 'c'), ('STREAMS', 's', '>'))]:
            for option, value, error in [
                    ('BLOCK', -1, b'-ERR timeout is negative\r\n'),
                    ('BLOCK', -MAX-1, b'-ERR timeout is negative\r\n'),
                    ('BLOCK', MAX, b'-ERR timeout is out of range\r\n'),
                    ('BLOCK', MAX+1, b'-ERR timeout is not an integer or out of range\r\n'),
                    ('BLOCK', '01', b'-ERR timeout is not an integer or out of range\r\n'),
                    ('COUNT', MAX+1, INTEGER), ('COUNT', '-0', INTEGER),
                    ('COUNT', '01', INTEGER), ('COUNT', b'2\x00', INTEGER)]:
                self.both(c, 'E.B03', (*prefix, option, value, *tail), error)
        for options, reply in [(('COUNT', -1), two), (('COUNT', -MAX-1), two),
                               (('COUNT', MAX), two), (('COUNT', 2, 'COUNT', 1), one),
                               (('BLOCK', 2, 'BLOCK', 1), two)]:
            self.both(c, 'E.B03', ('XREAD', *options, 'STREAMS', 's', 0), header + reply)
        self.both(c, 'E.B03', ('XREAD', 'BLOCK', MAX, 'BLOCK', 1, 'STREAMS', 's', 0),
                  b'-ERR timeout is out of range\r\n')

        for option in [('NOACK',), ('GROUP', 'g', 'c')]:
            self.both(c, 'R.C19', ('XREAD', *option, 'STREAMS', 's', 0),
                      b'-ERR The %s option is only supported by XREADGROUP. You called XREAD instead.\r\n'
                      % option[0].encode())
        odd = b"ID or '$'" if self.a.reference == '7' else b"ID, '+', or '$'"
        self.both(c, 'R.C19', ('XREAD', 'STREAMS', 's', 'b', 0),
                  b"-ERR Unbalanced 'xread' list of streams: for each stream key an " + odd +
                  b" must be specified.\r\n")
        self.both(c, 'R.C19', ('XREADGROUP', 'BLOCK', 1, 'COUNT', 1, 'STREAMS', 's', '>'),
                  b'-ERR Missing GROUP option for XREADGROUP\r\n')
        self.both(c, 'R.C19', ('XREAD', 'STREAMS', 's', '>'),
                  b'-ERR The > ID can be specified only when calling XREADGROUP using the GROUP <group> <consumer> option.\r\n')
        for symbol in ('+', '$'):
            self.both(c, 'R.C19', ('XREADGROUP', 'GROUP', 'g', 'c', 'STREAMS', 's', symbol),
                      (f'-ERR The {symbol} ID is meaningless in the context of XREADGROUP: you want to read the '
                       f'history of this consumer by specifying a proper ID, or use the > ID to get new messages. '
                       f'The {symbol} ID would just return an empty result set.\r\n').encode())

        # Give each delivery a fresh cursor. An empty result must never mask a lost admission.
        for execute in (False, True):
            for i, options in enumerate([('COUNT', 1), ('BLOCK', 10, 'COUNT', 1),
                                         ('COUNT', 1, 'COUNT', -1), ('NOACK', 'NOACK')]):
                group = f'g-{execute}-{i}'
                c.must('XGROUP', 'CREATE', 's', group, 0)
                args = ('XREADGROUP', *options, 'GROUP', group, 'streams', 'STREAMS', 's', '>')
                if execute:
                    c.must('MULTI')
                    self.check('R.C19', 'queue', c.raw_cmd(*args), b'+QUEUED\r\n')
                    got = c.raw_cmd('EXEC')
                else:
                    got = c.raw_cmd(*args)
                self.check('R.C19', (execute, options), got,
                           (b'*1\r\n' if execute else b'') + header + (one if i < 2 else two))
                self.check('R.C19', ('PEL', execute, options), c.must('XPENDING', 's', group)[0],
                           (1, 1, 2, 0)[i])
        if not self.a.reference:
            self.both(c, 'R.C19', ('COMMAND', 'GETKEYS', 'XREADGROUP', 'COUNT', 1, 'GROUP',
                                   'streams', 'c', 'STREAMS', 's', '>'), b'*1\r\n' + bulk(b's'))

        self.check('E.B03', 'errors did not deliver', c.must('XPENDING', 's', 'g')[0], 0)
        c.must('XGROUP', 'CREATE', 's', 'pending', 0)
        c.must('XREADGROUP', 'GROUP', 'pending', 'c', 'STREAMS', 's', '>')
        original = c.must('XPENDING', 's', 'pending')
        assert original[0] == 2
        if self.a.reference != '8':
            self.both(c, 'R.C19', ('XREADGROUP', 'GROUP', 'pending', 'other', 'CLAIM', 0,
                                   'STREAMS', 's', '>'), SYNTAX)
        for start, expected in [(f'({UMAX}-{UMAX}', b'-ERR invalid start ID for the interval\r\n'),
                                ('(+', BAD_ID), ('(-', BAD_ID), ('(1-0x', BAD_ID)]:
            self.both(c, 'R.C20', ('XAUTOCLAIM', 's', 'pending', 'other', -1, start), expected)
        self.check('R.C20', 'PEL after errors', c.must('XPENDING', 's', 'pending'), original)
        base = ('XAUTOCLAIM', 's', 'pending', 'other')
        self.both(c, 'R.C20', (*base, '01', '0'), b'-ERR Invalid min-idle-time argument for XAUTOCLAIM\r\n')
        for cursor in ('(1-0', '(1', f'(1-{UMAX}'):
            self.both(c, 'R.C20', (*base, -1, cursor, 'JUSTID'),
                      b'*3\r\n$3\r\n0-0\r\n*1\r\n$3\r\n2-0\r\n*0\r\n')
        self.check('R.C20', 'first owner unchanged', c.must('XPENDING', 's', 'pending', '-', '+', 1)[0][:2],
                   [b'1-0', b'c'])

    def waiter(self, admin):
        # A ready stream can pass even if the option scan bypasses blocking
        # or registers the literal group name as a key. Observe the parked
        # reader before publishing the only entry, in DB 1 when available.
        with self.peer() as reader:
            if self.a.databases != '1':
                admin.must('SET', 'wait', 'wrong database')
                for c in (reader, admin):
                    c.must('SELECT', 1)
            admin.must('XGROUP', 'CREATE', 'wait', 'streams', '0', 'MKSTREAM')
            reader.send('XREADGROUP', 'BLOCK', 0, 'GROUP', 'streams', 'block', 'STREAMS', 'wait', '>')
            deadline = time.monotonic() + reader.sock.gettimeout()
            while b'blocked_clients:1\r\n' not in admin.must('INFO', 'CLIENTS'):
                if select.select([reader.sock], [], [], 0)[0]:
                    self.check('R.C19', 'parked before XADD', reader.frame(), 'blocked')
                    return
                assert time.monotonic() < deadline, 'reader did not block'
            admin.must('XADD', 'wait', '1-0', 'f', 'v')
            header = (b'%1\r\n' if self.proto == 3 else b'*1\r\n*2\r\n') + bulk(b'wait')
            self.check('R.C19', 'wake', reader.frame(), header +
                       b'*1\r\n*2\r\n$3\r\n1-0\r\n*2\r\n$1\r\nf\r\n$1\r\nv\r\n')
            self.check('R.C19', 'wake PEL',
                       admin.must('XPENDING', 'wait', 'streams', '-', '+', 1)[0][:2],
                       [b'1-0', b'block'])

    def run(self):
        for self.proto in (2, 3):
            self.nil = b'_\r\n' if self.proto == 3 else b'$-1\r\n'
            self.null_array = b'_\r\n' if self.proto == 3 else b'*-1\r\n'
            with self.peer() as c:
                c.must('FLUSHALL')
                if self.a.waiter:
                    self.waiter(c)
                    continue
                self.strings(c)
                self.streams(c)
                self.names()
                if not self.a.reference:
                    self.reset(c)
                self.flags(c)
        for row, n in sorted(self.ran.items()):
            print(f'{row} {n-self.failed[row]}/{n}')
        return bool(sum(self.failed.values()))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True, type=Path)
    p.add_argument('--reference', choices=('7', '8'))
    p.add_argument('--engine', choices=('uring', 'epoll'), default='uring')
    p.add_argument('--strict', action='store_true')
    p.add_argument('--waiter', action='store_true', help='run just the parked group reader')
    p.add_argument('--databases', choices=('1', '16'), default='16')
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.oracle = a.binary = str(a.binary.resolve())
    suite = Suite(a)
    extra = () if a.reference else ('--strict-order', str(int(a.strict)), '--databases', a.databases,
                                     '--read-local', '0')
    with _netfix.server(a, 'wire', mode='1s', oracle=bool(a.reference), engine=a.engine, extra=extra):
        try:
            return suite.run()
        finally:
            (a.output / 'frames.txt').write_text('\n'.join(suite.receipt) + '\n')


if __name__ == '__main__':
    sys.exit(main())
