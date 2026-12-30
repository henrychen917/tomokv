#!/usr/bin/env python3
"""`tomokv --check-aof <directory or manifest> [--fix [--yes] [--from-damage]]`: says what a boot would
say about an append-only log, and cuts a damaged one where whole groups end.

  damaged   One client writes a sequence of commands (plain, MSET over shards and on one shard, MULTI, a
            value of many frames), each answered before the next: the size of the log after
            each reply says what was confirmed up to which byte. Copies of the log are damaged in 16 ways at
            random places. The checker names the damage and changes nothing. --fix repairs an end and refuses
            a middle; --from-damage cuts there. What was cut lies beside the file, byte for byte. The
            repaired log boots under `aof-load-truncated no`, its data are the first n commands, none of
            them in part, with every command that was confirmed before the damage. A write to it survives
            another boot.
  bytes     Every length to which the end of a small log can be torn, and every byte of it flipped, without
            a boot: found, repaired, found clean, and no more lost than the frames from there on.
  several   Two increments behind a base: damage in the first, a missing file, a base that is damaged.
  refusals  A running server, a directory that cannot be read, no log, a wrong option, an answer of no."""
import argparse
import os
from pathlib import Path
import random
import shutil
import subprocess
import sys
import time
import traceback

import _lib
import aof_frames
from persist13_lib import LEGS, Run, Server

HEADER = 80
WAYS = ('cut', 'cut-last', 'flip-last', 'flip-last-header', 'zeros-behind', 'zero-end', 'garbage-behind', 'flip',
        'zero-block', 'hole', 'frame-twice', 'frames-swapped', 'frame-gone', 'cut-header', 'flip-header',
        'garbage-between')
# Of these the end alone is damaged, whatever the place.
ENDS = ('cut', 'cut-last', 'flip-last', 'flip-last-header', 'zeros-behind', 'zero-end', 'garbage-behind')


def tool(run, *args, answer=''):
    done = subprocess.run(['taskset', '-c', run.args.cores, str(run.binary), '--check-aof'] + [str(a) for a in args],
                          input=answer, capture_output=True, text=True, timeout=120)
    return done.returncode, done.stdout + done.stderr


def boot(run, label, directory, extra, binary=None):
    return Server(run, label, ['--appendonly', 'yes', '--appendfsync', 'always', '--aof-load-truncated', 'no',
                               '--auto-aof-rewrite-percentage', '0'] + extra,
                  directory=directory, refusal=True, binary=binary)


def keys_of(i):
    """The keys and values of command i; the kinds take turns."""
    v = 'v%d' % i
    kind = i % 6
    if kind == 1: return [('m%d:%s' % (i, s), v) for s in 'abcde']            # MSET over shards
    if kind == 2: return [('{t%d}%s' % (i, s), v) for s in 'abc']             # MSET on one shard
    if kind == 3: return [('x%d:%s' % (i, s), v) for s in 'abc']              # MULTI
    if kind == 4 and i % 5 == 4: return [('big%d' % i, v.ljust(200000, 'b'))]  # many frames
    if kind == 5 and i % 5 == 0: return [('{u%d}%s' % (i, s), v.ljust(30000, 'u')) for s in 'abc']
    return [('k%d' % i, v)]


def do(c, i):
    pairs = keys_of(i)
    flat = [x for pair in pairs for x in pair]
    if i % 6 == 3:
        assert c.cmd('MULTI') == b'OK'
        for pair in pairs: assert c.cmd('SET', *pair) == b'QUEUED'
        assert c.cmd('EXEC') == [b'OK'] * len(pairs)
    elif len(pairs) > 1:
        assert c.cmd('MSET', *flat) == b'OK'
    else:
        assert c.cmd('SET', *flat) == b'OK'


def rewrite(c):
    before = int(_lib.info(c, 'persistence')['aof_rewrites'])
    c.cmd('BGREWRITEAOF')
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        p = _lib.info(c, 'persistence')
        if int(p['aof_rewrites']) > before and p['aof_rewrite_in_progress'] == '0': return
        time.sleep(.02)
    raise AssertionError('no rewrite')


def write_log(run, label, extra, commands, based):
    """The directory, its last increment, and the size of that after each reply."""
    directory = run.path / label / 'data'
    sizes = []
    with boot(run, label, directory, extra, run.args.writer) as server:
        c = server.conn()
        if based:
            for i in range(20): assert c.cmd('SET', 'base:%d' % i, i) == b'OK'
            rewrite(c)
        log = sorted((directory / 'appendonlydir').glob('*.incr.tomo'))[-1]
        for i in range(commands):
            do(c, i)
            sizes.append(log.stat().st_size)
        c.close()
        assert server.stop() == 0
    return directory, log.name, sizes


def prefix(c, commands, based):
    """The number of commands of which the server has everything, or what is wrong."""
    names = [pair for i in range(commands) for pair in keys_of(i)]
    c.raw(b''.join(_lib.encode('GET', key) for key, _ in names))
    got = {key: c.read() for key, _ in names}
    whole = []
    for i in range(commands):
        have = [got[key] == value.encode() for key, value in keys_of(i)]
        if any(have) and not all(have): return 'command %d in part' % i
        if not any(have) and any(got[key] is not None for key, _ in keys_of(i)): return 'command %d wrong' % i
        whole.append(all(have))
    n = sum(whole)
    if whole != [True] * n + [False] * (commands - n): return 'a gap: %r' % whole
    size = c.cmd('DBSIZE')
    want = sum(len(keys_of(i)) for i in range(n)) + (20 if based else 0)
    return n if size == want else 'DBSIZE %d, not %d' % (size, want)


def damage(way, data, frames, rng):
    """(the damaged bytes, the first byte that differs)"""
    data = bytearray(data)
    last = frames[-1].offset
    size = len(data)
    inside = lambda: rng.randrange(HEADER, size)
    if way == 'cut': at = inside(); return data[:at], at
    if way == 'cut-last': at = rng.randrange(last + 1, size); return data[:at], at
    if way == 'zeros-behind': return data + bytes(rng.randrange(1, 9000)), size
    if way == 'garbage-behind': return data + rng.randbytes(rng.randrange(1, 9000)), size
    if way == 'zero-end': at = rng.randrange(last, size - 1); return data[:at] + bytes(size - at), at
    if way == 'cut-header': at = rng.randrange(0, HEADER); return data[:at], at
    if way in ('flip', 'flip-last', 'flip-last-header', 'flip-header'):
        at = {'flip': inside, 'flip-last': lambda: rng.randrange(last + 40, size),
              'flip-last-header': lambda: rng.randrange(last, last + 40),
              'flip-header': lambda: rng.randrange(0, 64)}[way]()
        data[at] ^= 1 << rng.randrange(8)
        return data, at
    if way == 'zero-block':
        at = inside()
        return data[:at] + bytes(len(data[at:at + 4096])) + data[at + 4096:], at
    if way == 'hole': at = inside(); return data[:at] + data[at + rng.randrange(1, 5000):], at
    if way == 'garbage-between': at = inside(); return data[:at] + rng.randbytes(rng.randrange(1, 5000)) + data[at:], at
    k = rng.randrange(len(frames) - 1)
    a, b = frames[k].offset, frames[k + 1].offset
    end = frames[k + 2].offset if k + 2 < len(frames) else size
    if way == 'frame-twice': return data[:b] + data[a:b] + data[b:], b
    if way == 'frame-gone': return data[:a] + data[b:], a
    return data[:a] + data[b:end] + data[a:b] + data[end:], a


def damaged(run, leg, extra, logs, commands, seed):
    counts = dict(logs=0, clean=0, end=0, middle=0, hopeless=0)
    wrong = []
    for based in (False, True):
        source, name, sizes = write_log(run, '%s-source-%d' % (leg, based), extra, commands, based)
        folder = source / 'appendonlydir'
        original = (folder / name).read_bytes()
        frames, size, torn = aof_frames.read_frames(folder / name)
        assert torn is None and size == sizes[-1] and len(frames) > commands, (torn, size, sizes[-1])
        code, text = tool(run, folder)
        run.check('%s: the log is clean%s' % (leg, ' behind a base' if based else ''),
                  (code, 'last good offset %d of %d, whole' % (size, size) in text), (0, True))
        for number in range(based, logs, 2):
            way = WAYS[number // 2 % len(WAYS)]
            rng = random.Random('%s-%s-%d' % (seed, leg, number))
            bad, at = damage(way, original, frames, rng)
            bad = bytes(bad)
            # Bytes that go from the middle of a run of equal ones are missed at its end.
            at = next((i for i in range(at, min(len(bad), len(original))) if bad[i] != original[i]),
                      min(len(bad), len(original)))
            work = run.path / ('%s-work' % leg) / 'data'
            shutil.rmtree(work, ignore_errors=True)
            shutil.copytree(source, work)
            path = work / 'appendonlydir' / name
            path.write_bytes(bad)
            counts['logs'] += 1

            def fault(what, detail=''):
                keep = run.path / ('%s-bad-%d' % (leg, number))
                shutil.copytree(source, keep, dirs_exist_ok=True)
                (keep / 'appendonlydir' / name).write_bytes(bad)
                wrong.append((number, way, at, what, str(detail)[-1500:]))

            code, text = tool(run, work if number % 3 else work / 'appendonlydir' / (path.name.split('.aof')[0] + '.aof.manifest'))
            if path.read_bytes() != bad: fault('the check changed the file')
            hopeless, first = False, code
            if code == 0:
                # Whole frames are gone from the end, or nothing has changed: no reader can see it.
                # So have frames of two shards that change places: nothing says which came first. And a
                # frame that is gone from the middle, when no later one of its shard follows.
                if way not in ('frame-gone', 'frames-swapped') and (
                        way not in ('cut', 'zero-block', 'hole', 'zero-end') or bad != original[:len(bad)]):
                    fault('called clean', text)
                    continue
                counts['clean'] += 1
            elif code != 1 or 'DAMAGED' not in text:
                fault('exit %d' % code, text)
                continue
            else:
                code, text = tool(run, work, '--fix', '--yes')
                if code == 0:
                    counts['end'] += 1
                else:
                    if way in ENDS and way != 'cut-header': fault('an end is not repaired', text)
                    if path.read_bytes() != bad: fault('refused, and changed the file', text)
                    code, text = tool(run, work, '--fix', '--from-damage', '--yes')
                    hopeless = code != 0 and way == 'flip-header' and not based and 'no cut repairs it' in text
                    if code and not hopeless:
                        fault('not repaired', text)
                        continue
                    counts['hopeless' if hopeless else 'middle'] += 1
                if hopeless:
                    if path.read_bytes() != bad: fault('hopeless, and changed the file', text)
                    continue
                copies = list(path.parent.glob(name + '.cut-*'))
                if len(copies) > 1 or (bad and not copies):
                    fault('copies: %r' % copies, text)
                    continue
                if copies:
                    good = int(copies[0].name.rsplit('-', 1)[1])
                    if bad[:good] + copies[0].read_bytes() != bad: fault('the copy is not what was cut', text)
                    if good and path.read_bytes() != bad[:good]: fault('the file is not what is left', text)
                    if good > at: fault('good offset %d behind the damage' % good, text)
            with boot(run, '%s-work' % leg, work, extra) as server:
                if not server.booted:
                    fault('no boot', server.text())
                    continue
                c = server.conn()
                n = prefix(c, commands, based)
                # A whole frame that is missing is noticed at the next one of its shard: the cut goes
                # back to the shard's last frame.
                confirmed = 0 if way in ('frame-gone', 'frames-swapped') else sum(s <= at for s in sizes)
                unseen = first == 0 and way == 'frame-gone' and leg != 'strict'
                if not unseen and (not isinstance(n, int) or n < confirmed):
                    fault('data: %s, confirmed %d' % (n, confirmed), text)
                c.cmd('MSET', '{t2}a', 'v2', '{t2}b', 'v2', 'after', 1)
                want = c.cmd('DBSIZE')
                c.close()
                if server.stop() != 0: fault('unclean stop', server.text())
            if number % 4 < 2:
                with boot(run, '%s-work' % leg, work, extra) as server:
                    c = server.booted and server.conn()
                    if not c or (c.cmd('DBSIZE'), c.cmd('GET', 'after')) != (want, b'1'):
                        fault('the second boot', server.text())
                    if c: c.close()
    print('%s: %r' % (leg, counts), flush=True)
    for one in wrong[:5]: print('WRONG', leg, *one, sep='\n  ', flush=True)
    run.check('%s: %d damaged logs, each found, repaired, booted with a prefix' % (leg, counts['logs']),
              [one[:4] for one in wrong[:20]], [])
    run.check('%s: ends and middles were among them' % leg, min(counts['end'], counts['middle']), lambda n: n > 0)


def every_byte(run, leg, extra):
    directory, name, _ = write_log(run, leg + '-bytes', extra, 4, False)
    path = directory / 'appendonlydir' / name
    data = path.read_bytes()
    frames, size, _ = aof_frames.read_frames(path)
    ends = [HEADER] + [f.offset + 40 + f.length for f in frames]
    wrong = []
    tried = 0
    for flip in (False, True):
        for at in range(0, size):
            bad = bytearray(data)
            if flip: bad[at] ^= 0x10
            else: del bad[at:]
            path.write_bytes(bad)
            for copy in path.parent.glob('*.cut-*'): copy.unlink()
            tried += 1
            if not flip and at in ends:
                good = at if tool(run, path.parent)[0] == 0 else None
            else:
                good = max((e for e in ends if e <= at), default=0)
                first = tool(run, path.parent)[0]
                code = tool(run, path.parent, '--fix', '--yes', '--from-damage')[0]
                if flip and at < HEADER:
                    # 24 to 31 is the time of creation; all of the first 72 bytes are under the checksum.
                    if (first, code, path.read_bytes() == bad) not in ((1, 1, True), (0, 0, True)):
                        wrong.append((flip, at, first, code))
                    continue
                if (first, code) != (1, 0): good = None
            left = path.read_bytes() if path.exists() else b''
            if good is None or left != data[:good]: wrong.append((flip, at, good, len(left)))
    run.check('%s: %d tears and flips of a log of %d bytes and %d frames' % (leg, tried, size, len(frames)),
              wrong[:5], [])


def several(run, leg, extra):
    source, name, sizes = write_log(run, leg + '-several', extra, 12, True)
    folder = source / 'appendonlydir'
    manifest = folder / 'appendonly.aof.manifest'
    data = (folder / name).read_bytes()
    frames, size, _ = aof_frames.read_frames(folder / name)
    # The same log in two increments, as a rewrite that failed leaves it.
    starts = [int(n) for n in manifest.read_text().split(' type i start ')[1].split('\n')[0].split(',')]
    half = next(s for s in sizes[5:])
    for f in frames:
        if f.offset < half and f.sid != 0xffffffff: starts[f.sid] += 1
    sequence = int(name.split('.')[2])
    second = 'appendonly.aof.%d.incr.tomo' % (sequence + 1)
    (folder / name).write_bytes(data[:half])
    (folder / second).write_bytes(data[:HEADER] + data[half:])
    text = manifest.read_text()
    line = 'file %s seq %d type i start %s\n' % (second, sequence + 1, ','.join(map(str, starts)))
    manifest.write_text(text.replace('rewrite-base-size', line + 'rewrite-base-size'))
    base = next(folder.glob('*.base.tomo')).name

    def arm(what, change, commands, flags=('--from-damage',), code=0):
        work = run.path / (leg + '-several-work') / 'data'
        shutil.rmtree(work, ignore_errors=True)
        shutil.copytree(source, work)
        change(work / 'appendonlydir')
        state = lambda: {p.name: p.read_bytes() for p in (work / 'appendonlydir').iterdir()}
        before = state()
        plain = tool(run, work)[0]
        refused = tool(run, work, '--fix', '--yes')[0]
        run.check('%s: %s: damaged, and --fix alone changes nothing' % (leg, what),
                  (plain, refused, state() == before), (1, 1, True))
        got, text = tool(run, work, '--fix', '--yes', *flags)
        if not run.check('%s: %s: exit' % (leg, what), got, code): print(text)
        if code:
            run.check('%s: %s: nothing is changed' % (leg, what), state() == before, True)
            return text
        with boot(run, leg + '-several-work', work, extra) as server:
            if run.check('%s: %s: boots' % (leg, what), server.booted, True):
                c = server.conn()
                run.check('%s: %s: commands' % (leg, what), prefix(c, 12, True), commands)
                c.close()
        return text

    run.check(leg + ': two increments are clean', tool(run, source)[0], 0)
    def flip(name, at):
        def change(folder):
            bad = bytearray((folder / name).read_bytes())
            bad[at] ^= 1
            (folder / name).write_bytes(bad)
        return change
    text = arm('damage in the first increment', flip(name, sizes[3] - 1), 3)
    run.check(leg + ': the increment behind it is kept', second + '.cut-0, all of ' in text, True)
    arm('the first increment ends early at a frame',
        lambda d: (d / name).write_bytes(data[:sizes[4]]), 5)
    arm('the first increment is torn', lambda d: (d / name).write_bytes(data[:half - 1]), 5)
    arm('the second increment is missing', lambda d: (d / second).unlink(), 6)
    arm('the header of the second is damaged', flip(second, 9), 6)
    whole = (folder / base).read_bytes()
    text = arm('the base is damaged', lambda d: (d / base).write_bytes(whole[:600] + bytes(100) + whole[700:]),
               0, code=1)
    run.check(leg + ': it says that a base is not touched', 'never touches it' in text, True)
    arm('the first increment is missing', lambda d: (d / name).unlink(), 0, code=1)
    arm('the manifest is damaged', lambda d: (d / manifest.name).write_text('x'), 0, code=1)
    arm('the manifest is gone', lambda d: (d / manifest.name).unlink(), 0, code=1)


def refusals(run, leg, extra):
    directory, name, sizes = write_log(run, leg + '-refusals', extra, 4, False)
    folder = directory / 'appendonlydir'
    path = folder / name
    with path.open('ab') as f: f.write(b'torn')
    bad = path.read_bytes()
    run.check(leg + ': an answer of no', (tool(run, folder, '--fix', answer='no\n')[0], path.read_bytes() == bad), (1, True))
    run.check(leg + ': no answer', (tool(run, folder, '--fix')[0], path.read_bytes() == bad), (1, True))
    run.check(leg + ': an answer of yes',
              (tool(run, folder, '--fix', answer='yes\n')[0], len(path.read_bytes())), (0, sizes[-1]))
    path.write_bytes(bad)
    run.check(leg + ': the same cut again', tool(run, folder, '--fix', '--yes')[0], 0)
    run.check(leg + ': keeps both copies', sorted(p.name for p in folder.glob('*.cut-*')),
              ['%s.cut-%d' % (name, sizes[-1]), '%s.cut-%d.2' % (name, sizes[-1])])
    with boot(run, leg + '-refusals', directory, extra) as server:
        run.check(leg + ': boots beside the copies', server.booted, True)
        c = server.conn()
        c.cmd('SET', 'more', 1)
        before = path.read_bytes()
        for flags in ((), ('--fix', '--yes', '--from-damage')):
            code, text = tool(run, folder, *flags)
            run.check('%s: a running server is seen %s' % (leg, ' '.join(flags)),
                      (code, 'in use by process %d' % server.process.pid in text), (2, True))
        run.check(leg + ': its log is as it was', path.read_bytes() == before, True)
        run.check(leg + ': and goes on', (c.cmd('SET', 'more', 2), c.cmd('PING')), (b'OK', b'PONG'))
        c.close()
        server.stop()
    run.check(leg + ': clean after its end', tool(run, folder)[0], 0)
    if os.geteuid():
        for victim, mode in ((folder, 0o700), (path, 0o600)):
            victim.chmod(0)
            code, text = tool(run, folder, '--fix', '--yes', '--from-damage')
            victim.chmod(mode)
            run.check('%s: %s cannot be read' % (leg, victim.name), (code != 0, 'could not' in text, 'cut:' in text),
                      (True, True, False))
    empty = run.path / (leg + '-empty')
    empty.mkdir()
    run.check(leg + ': a missing directory', tool(run, empty / 'none')[0], 2)
    run.check(leg + ': no log', tool(run, empty)[0], 2)
    run.check(leg + ': no directory given', tool(run)[0], 2)
    run.check(leg + ': an unknown option', tool(run, folder, '--fx')[0], 2)
    run.check(leg + ': --yes without --fix', tool(run, folder, '--yes')[0], 2)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default=','.join(LEGS))
    p.add_argument('--logs', type=int, default=32, help='damaged logs of each leg')
    p.add_argument('--commands', type=int, default=40)
    p.add_argument('--writer', help='another server that writes the logs, for the files of a release')
    p.add_argument('--seed', default='aoftool')
    p.add_argument('--parts', default='damaged,bytes,several,refusals')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    parts = args.parts.split(',')
    for leg in args.legs.split(','):
        extra = ['--shards', '8'] + LEGS[leg]
        try:
            if 'damaged' in parts: damaged(run, leg, extra, args.logs, args.commands, args.seed)
            # The file is the same whatever the loop and the reads: once for each order.
            if 'bytes' in parts and leg in ('uring', 'strict'): every_byte(run, leg, extra)
            if 'several' in parts: several(run, leg, extra)
            if 'refusals' in parts: refusals(run, leg, extra)
        except Exception:
            traceback.print_exc()
            run.check(leg + ': completed', False, True)
    return bool(run.finish('persist13_checkaof'))


if __name__ == '__main__':
    sys.exit(main())
