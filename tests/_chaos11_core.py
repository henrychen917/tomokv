"""Server-independent RESP2 transport, bounded witnesses and exact chaos models."""
import base64
import collections
import hashlib
import json
import select
import socket
import time


class Error:
    def __init__(self, message):
        self.message = message if isinstance(message, bytes) else message.encode()

    def __eq__(self, other):
        return isinstance(other, Error) and self.message == other.message

    def __repr__(self):
        return "Error(%r)" % self.message


class ProtocolError(Exception):
    pass


class ToolLimit(RuntimeError):
    """A client resource limit, not evidence of invalid server RESP."""
    pass


class Incomplete(Exception):
    pass


def parse(data, pos=0, depth=0):
    """Parse one frame without consuming partial data. Returns (value, end)."""
    if depth > 64:
        raise ToolLimit("RESP nesting exceeds the tool limit of 64")
    if pos >= len(data):
        raise Incomplete()
    kind = data[pos:pos + 1]
    if kind not in (b'+', b'-', b':', b'$', b'*'):
        raise ProtocolError("not RESP2: %r" % kind)
    end = data.find(b'\r\n', pos + 1)
    if end < 0:
        if len(data) - pos > 65536:
            raise ToolLimit("RESP header exceeds the tool limit of 64 KiB")
        raise Incomplete()
    line, pos = bytes(data[pos + 1:end]), end + 2
    if len(line) > 65536:
        raise ToolLimit("RESP header exceeds the tool limit of 64 KiB")
    if kind == b'+':
        return line, pos
    if kind == b'-':
        return Error(line), pos
    if kind == b':':
        digits = line[1:] if line.startswith((b'+', b'-')) else line
        if not digits or not digits.isdigit():
            raise ProtocolError("invalid RESP integer")
        significant = digits.lstrip(b'0') or b'0'
        if len(significant) > 19:
            raise ProtocolError("RESP integer overflow")
        n = int(significant) * (-1 if line.startswith(b'-') else 1)
        if not -(1 << 63) <= n < (1 << 63):
            raise ProtocolError("RESP integer overflow")
        return n, pos
    if line == b'-1':
        return None, pos
    if not line or not line.isdigit():
        raise ProtocolError("invalid RESP length")
    significant = line.lstrip(b'0') or b'0'
    if len(significant) > 8:
        raise ToolLimit("RESP length exceeds the tool limit of 64 MiB")
    n = int(significant)
    if n > (64 << 20):
        raise ToolLimit("RESP length exceeds the tool limit of 64 MiB")
    if kind == b'$':
        if pos + n + 2 > len(data):
            raise Incomplete()
        if data[pos + n:pos + n + 2] != b'\r\n':
            raise ProtocolError("bad bulk terminator")
        return bytes(data[pos:pos + n]), pos + n + 2
    if n > 1000000:
        raise ToolLimit("RESP array exceeds the tool limit of one million elements")
    items = []
    for _ in range(n):
        item, pos = parse(data, pos, depth + 1)
        items.append(item)
    return items, pos


def encode(command):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in command]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n%s\r\n' % (len(a), a) for a in args)


def session_db(options, worker, slot):
    """Same slot on different workers shares a DB; spread slots to the highest DB."""
    return slot * (options.databases - 1) // max(1, options.conns_per_worker - 1)


def compact(value, limit=24):
    """JSON-safe lossless small values; length/hash/prefix for large values."""
    if isinstance(value, Error):
        return {"error": value.message.decode('utf8', 'replace')}
    if isinstance(value, bytes):
        if len(value) <= 256:
            try:
                return {"bytes": value.decode('utf8')}
            except UnicodeDecodeError:
                return {"base64": base64.b64encode(value).decode()}
        return {"length": len(value), "sha256": hashlib.sha256(value).hexdigest(),
                "prefix_base64": base64.b64encode(value[:96]).decode()}
    if isinstance(value, dict):
        return {str(k): compact(v, limit) for k, v in value.items()}
    if isinstance(value, (list, tuple)):
        if len(value) <= limit:
            return [compact(v, limit) for v in value]
        return {"length": len(value), "first": [compact(v, limit) for v in value[:limit // 2]],
                "last": [compact(v, limit) for v in value[-limit // 2:]],
                "sha256": hashlib.sha256(repr(value).encode()).hexdigest()}
    return value


class Violation(Exception):
    def __init__(self, witness):
        self.witness = witness
        super().__init__(witness['class'])


class Broken(Exception):
    """An actual closed socket, including an intentional drop, never a timeout."""
    pass


def errors(value):
    if isinstance(value, Error):
        yield value
    elif isinstance(value, list):
        for child in value:
            yield from errors(child)


class Wire:
    def __init__(self, host, port, timeout, name, db=0):
        self.host, self.port, self.timeout, self.name, self.db = host, port, timeout, name, db
        self.sock = None
        self.buf = bytearray()
        self.ring = collections.deque(maxlen=8)
        self.commands, self.observed, self.expected = [], [], None
        self.scenario = 'setup'
        self.deadline = 0
        self.sent = 0
        self.client_id = None
        self.connect()

    def connect(self):
        self.close()
        try:
            self.sock = socket.create_connection((self.host, self.port), self.timeout)
        except OSError as exc:
            if self.client_id is not None:
                self.fail('connection-loss', 'server accepts reconnection', str(exc))
            raise
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf.clear()
        reply = self.call([('CLIENT', 'ID'), ('SELECT', self.db)])
        self.check(reply[1], b'OK')
        if type(reply[0]) is not int:
            self.fail('reply', 'integer CLIENT ID', reply)
        self.client_id = reply[0]

    def close(self):
        if self.sock is not None:
            self.sock.close()
            self.sock = None

    def fail(self, kind, expected=None, observed=None, **extra):
        raise Violation(dict({'class': kind, 'scenario': self.scenario,
                              'connection': self.name, 'database': self.db, 'client_id': self.client_id,
                              'commands_in_flight': compact(self.commands),
                              'replies_observed': compact(self.observed if observed is None else observed),
                              'replies_expected': compact(expected), 'wall_time': time.time(),
                              'last_operations': list(self.ring), 'bytes_sent': self.sent}, **compact(extra)))

    def check(self, got, want, kind='reply', **extra):
        if isinstance(got, Error) and got != want:
            self.fail('error-reply', want, got, **extra)
        if got != want or type(got) is not type(want):
            self.fail(kind, want, got, **extra)

    def remaining(self):
        left = self.deadline - time.monotonic()
        if left <= 0:
            raise socket.timeout('absolute request deadline')
        self.sock.settimeout(left)
        return left

    def send(self, data):
        view = memoryview(data)
        while view:
            self.remaining()
            n = self.sock.send(view)
            if not n:
                raise Broken('send returned zero')
            self.sent += n
            view = view[n:]

    def read(self):
        while True:
            try:
                value, end = parse(self.buf)
                del self.buf[:end]
                return value
            except Incomplete:
                self.remaining()
                data = self.sock.recv(65536)
                if not data:
                    raise Broken('EOF')
                self.buf.extend(data)
                if len(self.buf) > 64 << 20:
                    raise ToolLimit('reply buffer exceeds the tool limit of 64 MiB')

    def call(self, commands, *, allowed=(), mode=None, rng=None, expected=None,
             transform=None, delay=0.03):
        self.commands, self.observed, self.expected = commands, [], expected
        self.sent = 0
        self.deadline = time.monotonic() + self.timeout
        payload = b''.join(encode(c) for c in commands)
        try:
            if mode == 'drop':
                # Both a complete send and an incomplete command occur deterministically by seed.
                n = len(payload) if rng.randrange(2) else rng.randrange(1, len(payload))
                self.send(payload[:n])
                self.close()
                raise Broken('intentional drop')
            if mode == 'partial':
                cuts = sorted(set([0, len(payload)] + [rng.randrange(1, len(payload)) for _ in range(3)]))
                for lo, hi in zip(cuts, cuts[1:]):
                    self.send(payload[lo:hi])
                    if hi < len(payload):
                        time.sleep(rng.uniform(.001, .05))
            else:
                self.send(payload)
            if mode == 'bigpipe':
                time.sleep(delay)
            if mode == 'hang':
                time.sleep(max(0, self.deadline - time.monotonic()))
                raise socket.timeout('injected withholding of reply')
            for _ in commands:
                reply = self.read()
                self.observed.append(reply)
                for error in errors(reply):
                    if not any(error.message.startswith(prefix) for prefix in allowed):
                        self.fail('error-reply', 'no error reply', error)
            if transform:
                self.observed = transform(self.observed)
            if expected is not None:
                for i, (got, want) in enumerate(zip(self.observed, expected)):
                    if isinstance(got, Error) and got != want:
                        self.fail('error-reply', want, got, index=i, command=compact(commands[i]))
                    self.check(got, want, 'order', index=i, command=compact(commands[i]))
            # PING makes a duplicate reply visible even if it arrives in a later TCP packet.
            # Ordinary next requests also catch duplicates; partial/bigpipe explicitly fence them.
            if mode in ('partial', 'bigpipe'):
                marker = ('ECHO', ('fence:' + self.name).encode())
                self.send(encode(marker))
                fence = self.read()
                if isinstance(fence, Error):
                    self.fail('error-reply', marker[1], fence)
                self.check(fence, marker[1], 'reply-count')
            if self.buf:
                self.fail('reply-count', 'no unsolicited bytes', bytes(self.buf))
            self.ring.append({'time': time.time(), 'commands': compact(commands, 8),
                              'replies': compact(self.observed, 8)})
            return self.observed
        except (socket.timeout, TimeoutError):
            self.fail('hang', expected or 'all replies before deadline')
        except ProtocolError as exc:
            self.fail('protocol', 'valid RESP2', str(exc))
        except (ConnectionError, OSError) as exc:
            raise Broken(str(exc)) from exc


def transaction(commands):
    return [('MULTI',)] + commands + [('EXEC',)]


def exec_reply(wire, replies, count, allow_abort=False):
    wire.check(replies[:-1], [b'OK'] + [b'QUEUED'] * count)
    result = replies[-1]
    if result is None and allow_abort:
        return None
    if not isinstance(result, list) or len(result) != count:
        wire.fail('reply', 'EXEC array of length %d' % count, result)
    return result


def bank_judge(values, count, balance):
    if not isinstance(values, list) or len(values) != count:
        return False
    try:
        return all(isinstance(v, bytes) for v in values) and sum(int(v) for v in values) == count * balance
    except (ValueError, TypeError):
        return False


def counter_judge(value, acknowledged, unknown):
    return type(value) is int and 0 <= acknowledged <= value <= acknowledged + unknown


def token_judge(observed, expected):
    return collections.Counter(observed) == collections.Counter(expected)


class Expiry:
    """TTL execution is bracketed by SET send/ack; GET execution by send/reply."""
    def __init__(self, value, sent, acknowledged, ttl_ms):
        self.value, self.ttl = value, ttl_ms / 1000
        # Redis's expiry clock is in integer milliseconds. Bracket its quantization
        # independently of the user-selected tolerance (which may legitimately be zero).
        self.earliest = sent + self.ttl - .001
        self.latest = None if acknowledged is None else acknowledged + self.ttl + .001
        self.missing = False
        self.present = False

    def judge(self, reply, sent, received, tolerance):
        if reply is None:
            if self.latest is not None and received < self.earliest - tolerance:
                return 'expire-early'
            # An unacknowledged SET may not have executed yet. Absence cannot fence it.
            if self.latest is not None or self.present:
                self.missing = True
            return None
        if reply != self.value:
            return 'expire-value'
        if self.missing:
            return 'expire-resurrect'
        if self.latest is not None and sent > self.latest + tolerance:
            return 'expire-late'
        if self.latest is None:
            self.latest = received + self.ttl + .001
        self.present = True
        return None


def signature(model):
    digest = hashlib.sha256()
    for k, v in sorted(model.items()):
        digest.update(encode((k, b'absent' if v is None else b'present', v or b'')))
    return digest.hexdigest()


class StringModel:
    def __init__(self, keys):
        self.values = dict.fromkeys(keys)

    def apply(self, cmd):
        op = cmd[0].upper()
        args = [a if isinstance(a, bytes) else str(a).encode() for a in cmd[1:]]
        k = args[0]
        old = self.values.get(k)
        if op in ('SET', 'GETSET'):
            self.values[k] = args[1]
            return b'OK' if op == 'SET' else old
        if op == 'MSET':
            for key, val in zip(args[::2], args[1::2]):
                self.values[key] = val
            return b'OK'
        if op == 'MGET':
            return [self.values.get(key) for key in args]
        if op == 'GET':
            return old
        if op == 'GETDEL':
            self.values[k] = None
            return old
        if op == 'DEL':
            total = 0
            for key in args:
                total += self.values.get(key) is not None
                self.values[key] = None
            return total
        if op == 'EXISTS':
            return sum(self.values.get(key) is not None for key in args)
        if op == 'STRLEN':
            return len(old or b'')
        if op == 'APPEND':
            self.values[k] = (old or b'') + args[1]
            return len(self.values[k])
        if op == 'INCR':
            try:
                value = 0 if old is None else int(old)
                if old is not None and str(value).encode() != old:
                    raise ValueError()
                if not -(1 << 63) <= value < (1 << 63):
                    raise ValueError()
            except ValueError:
                return Error(b'ERR value is not an integer or out of range')
            if value == (1 << 63) - 1:
                return Error(b'ERR increment or decrement would overflow')
            self.values[k] = str(value + 1).encode()
            return value + 1
        if op == 'SETRANGE':
            offset, val = int(args[1]), args[2]
            if not val:
                return len(old or b'')
            current = (old or b'').ljust(offset, b'\0')
            self.values[k] = current[:offset] + val + current[offset + len(val):]
            return len(self.values[k])
        if op == 'GETRANGE':
            current = old or b''
            start, end = int(args[1]), int(args[2])
            if start < 0 and end < 0 and start > end:
                return b''
            start = max(0, start + len(current)) if start < 0 else start
            end = max(0, end + len(current)) if end < 0 else end
            return current[start:min(end + 1, len(current))] if start <= end else b''
        raise ValueError('unknown modeled command: ' + op)


SIZES = (0, 1, 44, 64, 192, 193, 512, 1024, 1025, 4096, 8191, 8192, 16384, 100000)
STRING_OPS = ('SET', 'GET', 'APPEND', 'INCR', 'DEL', 'EXISTS', 'STRLEN',
              'GETRANGE', 'SETRANGE', 'GETSET', 'GETDEL', 'MSET', 'MGET')


def tagged_value(connection, sequence, size):
    tag = ('c=%s;s=%s;' % (connection, sequence)).encode()
    return (tag * (size // len(tag) + 1))[:size]


def string_command(rng, keys, connection, seq, small=False):
    op, key = rng.choice(STRING_OPS), rng.choice(keys)
    value = tagged_value(connection, seq, rng.choice(SIZES[:7] if small else SIZES))
    if op in ('SET', 'GETSET'):
        return (op, key, value)
    if op == 'APPEND':
        return (op, key, value[:44])
    if op == 'MSET':
        return (op, key, value, rng.choice(keys), value)
    if op in ('MGET', 'DEL', 'EXISTS'):
        return (op, key, rng.choice(keys))
    if op == 'GETRANGE':
        return (op, key, rng.randrange(-200, 201), rng.choice((-200, -1, 0, 100, 8192)))
    if op == 'SETRANGE':
        return (op, key, rng.randrange(0, 80), value[:64])
    return (op, key)
