#!/usr/bin/env python3
"""A first increment that ends inside its header loads as an empty one (PERSIST.9).

The first boot with the log on creates `<name>.1.incr.tomo` and writes its 80-byte header. No
manifest names that file yet: a restart reads it by its name alone. A kill between the two system
calls leaves the name with no byte behind it, and a power loss could leave it with any part of the
header, because neither the file nor its directory entry was synced. Every later boot then
refused with `invalid AOF header`, also under `aof-load-truncated yes`, whose promise is exactly
that an incomplete tail of the last increment is cut.

Such a file holds no frame. With `aof-load-truncated yes` it is now an empty increment that the
writer begins anew, and a new first increment is synced with its directory before the first
record. `aof-load-truncated no` still refuses it, and bytes that are no beginning of a header are
damage under either setting.

  cut N     the first increment is cut to N bytes (0, 1, 8, 79): yes boots empty, takes writes
            and has them after another restart; no refuses.
  garbage   40 bytes that are no header: refused.
  rewritten after a rewrite the manifest's last increment is cut inside its header: yes boots
            with what the base holds, and takes writes."""
import argparse
from pathlib import Path
import sys
import time
import traceback

import _lib
from persist13_lib import LEGS, Run, Server


def boot(run, label, directory, extra, truncated='yes', refusal=False):
    return Server(run, label, ['--appendonly', 'yes', '--appendfsync', 'always',
                               '--aof-load-truncated', truncated] + extra,
                  directory=directory, refusal=refusal)


def first_increment(run, leg, extra):
    for cut in (0, 1, 8, 79, 'garbage'):
        label = '%s-cut-%s' % (leg, cut)
        directory = run.path / label / 'data'
        with boot(run, label, directory, extra) as server:
            c = server.conn()
            assert c.cmd('SET', 'first', 'boot') == b'OK'
            c.close()
        increment = directory / 'appendonlydir' / 'appendonly.aof.1.incr.tomo'
        run.check(label + ': the first boot leaves an increment and no manifest',
                  (increment.stat().st_size > 80,
                   (directory / 'appendonlydir' / 'appendonly.aof.manifest').exists()), (True, False))
        header = increment.read_bytes()[:80]
        increment.write_bytes(b'x' * 40 if cut == 'garbage' else header[:cut])
        with boot(run, label, directory, extra, 'no', refusal=True) as server:
            run.check(label + ': aof-load-truncated no refuses the boot',
                      (server.booted, 'invalid AOF header' in server.text()), (False, True))
        if cut == 'garbage':
            with boot(run, label, directory, extra, 'yes', refusal=True) as server:
                run.check(label + ': bytes that begin no header are refused under yes too',
                          (server.booted, 'invalid AOF header' in server.text()), (False, True))
            continue
        with boot(run, label, directory, extra, 'yes', refusal=True) as server:
            if not run.check(label + ': aof-load-truncated yes boots', server.booted, True):
                continue
            c = server.conn()
            run.check(label + ': the increment is empty', c.cmd('DBSIZE'), 0)
            run.check(label + ': the server says what it did', 'ends inside its header' in server.text(), True)
            run.check(label + ': a write is logged', c.cmd('SET', 'after', 'repair'), b'OK')
            run.check(label + ': the log is healthy',
                      _lib.info(c, 'persistence').get('aof_last_write_status'), 'ok')
            c.close()
            run.check(label + ': clean stop', server.stop(), 0)
        run.check(label + ': the increment has its header again', increment.read_bytes()[:8], header[:8])
        with boot(run, label, directory, extra, 'no', refusal=True) as server:
            c = server.conn() if server.booted else None
            run.check(label + ': the next boot has the write', c and c.cmd('GET', 'after'), b'repair')
            if c: c.close()


def rewritten(run, leg, extra):
    label = '%s-rewritten' % leg
    directory = run.path / label / 'data'
    with boot(run, label, directory, extra) as server:
        c = server.conn()
        for i in range(50):
            assert c.cmd('SET', 'base:%d' % i, i) == b'OK'
        before = int(_lib.info(c, 'persistence')['aof_rewrites'])
        c.cmd('BGREWRITEAOF')
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            p = _lib.info(c, 'persistence')
            if int(p['aof_rewrites']) > before and p['aof_rewrite_in_progress'] == '0':
                break
            time.sleep(.05)
        for i in range(10):
            assert c.cmd('SET', 'later:%d' % i, i) == b'OK'
        c.close()
    names = sorted(p.name for p in (directory / 'appendonlydir').iterdir())
    increments = [n for n in names if n.endswith('.incr.tomo')]
    run.check(label + ': one base, one increment and a manifest',
              (len(increments), any(n.endswith('.base.tomo') for n in names),
               'appendonly.aof.manifest' in names), (1, True, True))
    increment = directory / 'appendonlydir' / increments[-1]
    increment.write_bytes(increment.read_bytes()[:40])
    with boot(run, label, directory, extra, 'no', refusal=True) as server:
        run.check(label + ': aof-load-truncated no refuses the boot', server.booted, False)
    with boot(run, label, directory, extra, 'yes', refusal=True) as server:
        if not run.check(label + ': aof-load-truncated yes boots', server.booted, True):
            return
        c = server.conn()
        run.check(label + ': the base is loaded, the cut increment is empty',
                  (c.cmd('DBSIZE'), c.cmd('GET', 'base:49'), c.cmd('GET', 'later:0')), (50, b'49', None))
        run.check(label + ': a write is logged', c.cmd('SET', 'after', 'repair'), b'OK')
        c.close()
        run.check(label + ': clean stop', server.stop(), 0)
    with boot(run, label, directory, extra, 'no', refusal=True) as server:
        c = server.conn() if server.booted else None
        run.check(label + ': the next boot has base and write',
                  c and (c.cmd('DBSIZE'), c.cmd('GET', 'after')), (51, b'repair'))
        if c: c.close()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default=','.join(LEGS))
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    for leg in args.legs.split(','):
        for arm in (first_increment, rewritten):
            try:
                arm(run, leg, LEGS[leg])
            except Exception:
                traceback.print_exc()
                run.check('%s-%s: completed' % (leg, arm.__name__), False, True)
    return bool(run.finish('persist13_header'))


if __name__ == '__main__':
    sys.exit(main())
