#!/usr/bin/env python3
"""RESTORE takes a declared length for a claim (PERSIST.24).

A string in a payload can be LZF compressed. The payload then says how long the string is, and the server made
room for that much, filled it with zeros, and only then began to unpack: 19 bytes that say 800 MB stopped a
shard for 0.3 s and took 800 MB. Now the bytes are asked first what they unpack to. No other length or
count of a payload is trusted beyond the bytes behind it either; this row tries them all.

  lies   a length that the bytes do not keep, for a string alone, and for a string inside a hash, a list,
         a set, a sorted set and a stream; more, less, 4 GiB, cut short; counts larger than the payload.
         Each gets the error that Redis gives, in no time, and without memory.
  truths strings that do unpack to what they say, up to 88 bytes from one, load."""
import argparse
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
import traceback

import _lib
from persist13_lib import LEGS, Run, Server


def crc64(data):
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8): crc = (crc >> 1) ^ (0x95ac9329ac4bc9b5 if crc & 1 else 0)
    return crc


def seal(body, version=12):
    body = bytes(body) + struct.pack('<H', version)
    return body + struct.pack('<Q', crc64(body))


def length(n):
    if n < 64: return bytes([n])
    if n < 1 << 14: return bytes([0x40 | n >> 8, n & 255])
    if n < 1 << 32: return b'\x80' + struct.pack('>I', n)
    return b'\x81' + struct.pack('>Q', n)


def lzf(stream, says):
    return b'\xc3' + length(len(stream)) + length(says) + stream


def run_of(byte, n):
    """LZF of `n` times one byte: a literal, and references to the byte before."""
    out, left = bytearray([0, byte]), n - 1
    while left >= 3:
        take = min(left, 264)
        if left - take in (1, 2): take -= 3
        out += bytes([(take - 2) << 5, 0]) if take < 9 else bytes([0xe0, take - 9, 0])
        left -= take
    assert not left
    return bytes(out)


MB = 1 << 20
HONEST = run_of(97, 1000)
PLAIN = lambda s: length(len(s)) + s


def lies():
    for says in (999, 1001, 0, 800 * MB, (1 << 32) - 1, 1 << 32, 1 << 40):
        yield 'string that says %d' % says, b'\x00' + lzf(HONEST, says)
    yield 'string cut inside a reference', b'\x00' + lzf(HONEST[:-1], 1000)
    yield 'string cut inside its literals', b'\x00' + lzf(b'\x1fabc', 32)
    yield 'string without bytes', b'\x00' + lzf(b'', 800 * MB)
    yield 'reference before the beginning', b'\x00' + lzf(b'\x00a\xe0\xff\x05', 265)
    big = lzf(HONEST, 800 * MB)
    yield 'hash, field', b'\x04' + length(1) + big + PLAIN(b'v')
    yield 'hash, value', b'\x04' + length(1) + PLAIN(b'f') + big
    yield 'set, member', b'\x02' + length(1) + big
    yield 'sorted set, member', b'\x05' + length(1) + big + struct.pack('<d', 1.0)
    yield 'list, plain node', b'\x12' + length(1) + length(1) + big
    yield 'list, packed node', b'\x12' + length(1) + length(2) + big
    yield 'hash as a listpack', b'\x10' + big
    yield 'set as a listpack', b'\x14' + big
    yield 'sorted set as a listpack', b'\x11' + big
    yield 'set as an intset', b'\x0b' + big
    yield 'stream, node key', b'\x15' + length(1) + big + PLAIN(b'x')
    yield 'stream, node', b'\x15' + length(1) + PLAIN(b'k' * 16) + big
    many = length((1 << 32) - 2)
    for name, type_ in (('hash', 4), ('set', 2), ('sorted set', 5), ('list', 18), ('stream', 21)):
        yield name + ' with 4 billion members', bytes([type_]) + many + PLAIN(b'x')


def truths():
    yield 'plain', b'\x00' + PLAIN(b'hello'), 5
    yield 'literals only', b'\x00' + lzf(b'\x04hello', 5), 5
    yield 'one thousand from a few bytes', b'\x00' + lzf(HONEST, 1000), 1000
    yield '16 MB', b'\x00' + lzf(run_of(98, 16 * MB), 16 * MB), 16 * MB


def high_water(pid):
    for line in open('/proc/%d/status' % pid):
        if line.startswith('VmHWM:'): return int(line.split()[1]) >> 10
    return -1


def arm(run, leg, extra, oracle):
    with Server(run, leg, ['--appendonly', 'no'] + extra) as server:
        c, other = server.conn(60), server.conn(60)
        c.cmd('SET', 'warm', '1')
        before = high_water(server.process.pid)
        slowest, wrong = 0, []
        for name, body in lies():
            payload = seal(body)
            at = time.monotonic()
            reply = c.cmd('RESTORE', 'k', '0', payload)
            slowest = max(slowest, time.monotonic() - at)
            if oracle:
                # Redis's unpacker says 0 for an error, so that a length of 0 passes there for a success.
                theirs = oracle.cmd('RESTORE', 'k', '0', payload)
                if oracle.cmd('DEL', 'k') and name == 'string that says 0': theirs = reply
                if repr(reply) != repr(theirs): wrong.append((name, repr(reply), repr(theirs)))
            elif not isinstance(reply, _lib.RespError) or 'Bad data format' not in str(reply):
                wrong.append((name, repr(reply)))
        grown = high_water(server.process.pid) - before
        run.check(leg + ': every lie gets an error, the one of Redis' if oracle else leg + ': every lie gets an error',
                  wrong[:4], [])
        run.check(leg + ': without memory (MB of peak)', grown, lambda mb: mb < 32)
        run.check(leg + ': at once (slowest, s)', round(slowest, 3), lambda s: s < .1)
        run.check(leg + ': nothing was made', (c.cmd('EXISTS', 'k'), other.cmd('GET', 'warm')), (0, b'1'))
        bad = []
        for name, body, size in truths():
            reply = c.cmd('RESTORE', 'k', '0', seal(body), 'REPLACE')
            value = c.cmd('GET', 'k')
            if reply != b'OK' or len(value) != size or (size > 5 and len(set(value)) != 1): bad.append((name, repr(reply)))
        run.check(leg + ': what keeps its word loads', bad, [])
        c.close()
        other.close()
        run.check(leg + ': clean stop', server.stop(), 0)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--oracle', type=Path, help='a Redis 7.4 server to compare the replies with')
    p.add_argument('--legs', default=','.join(LEGS))
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    redis = oracle = None
    if args.oracle:
        directory = tempfile.mkdtemp(dir=args.output)
        redis = subprocess.Popen(['taskset', '-c', args.cores, str(args.oracle), '--port', str(args.port + 1), '--save', '',
                                  '--bind', '127.0.0.1', '--dir', directory], stdout=subprocess.DEVNULL)
        for _ in range(100):
            try:
                oracle = _lib.Conn('127.0.0.1', args.port + 1, timeout=30)
                break
            except OSError:
                time.sleep(.05)
    for leg in args.legs.split(','):
        try:
            arm(run, leg, LEGS[leg], oracle)
        except Exception:
            traceback.print_exc()
            run.check(leg + ': completed', False, True)
    if redis:
        oracle.close()
        redis.terminate()
        redis.wait()
    return bool(run.finish('persist13_restore'))


if __name__ == '__main__':
    sys.exit(main())
