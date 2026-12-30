#!/usr/bin/env python3
"""Data files of the append-only log without their manifest: the server does not start (PERSIST.7).

The manifest says which base and which increments make up the log. When it is gone (deleted, a
directory copied in part), the server used to start empty, or with an older dump, with exit
status 0 and one line on stderr, and accepted writes. Redis 7.4 starts empty as well. The owner
decided against that: refuse, name the directory and the files.

One log needs no manifest: the first boot creates `<name>.1.incr.tomo`, and until the first
rewrite that file stands alone. And a crash inside the first rewrite, before its manifest is in
place, leaves a second increment without a single record. Both must go on booting.

  lost       base and increment, no manifest: refused, exit status not 0, both files named, nothing
             in the directory touched. With an old dump beside it: refused too. With the manifest
             back in place everything is there. appendonly no is not concerned.
  halfway    first increment and a second one with records (the manifest was lost during the first
             rewrite): refused.
  crash      first increment and a second one without a record: boots with all data.
  empty      no file of this log (none at all, temporary files, files of another log): boots empty.
  loadaof    DEBUG LOADAOF on a live server whose manifest was deleted: an error, the data stays."""
import argparse
import hashlib
from pathlib import Path
import shutil
import sys
import time
import traceback

import _lib
from _lib import RespError
from persist13_lib import LEGS, Run, Server

NAME = 'appendonly.aof'


def digest(directory):
    return {str(p.relative_to(directory)): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in directory.rglob('*') if p.is_file()}


def boot(run, label, directory, extra, log='yes', refusal=True):
    return Server(run, label, ['--appendonly', log, '--appendfsync', 'always'] + extra,
                  directory=directory, refusal=refusal)


def rewrite(c):
    before = int(_lib.info(c, 'persistence')['aof_rewrites'])
    c.cmd('BGREWRITEAOF')
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        p = _lib.info(c, 'persistence')
        if int(p['aof_rewrites']) > before and p['aof_rewrite_in_progress'] == '0' \
                and p['aof_rewrite_scheduled'] == '0':
            return
        time.sleep(.05)
    raise AssertionError('rewrite did not end')


def refused(run, label, directory, extra, names):
    logs = directory / 'appendonlydir'
    before = digest(directory)
    with boot(run, label, directory, extra) as server:
        text = server.text()
        run.check(label + ': the boot is refused', (server.booted, server.exit not in (0, None)), (False, True))
        run.check(label + ': the message names the directory, the manifest and every file',
                  [n for n in [str(logs), NAME + '.manifest'] + names if n not in text], [])
    run.check(label + ': nothing in the directory was touched', digest(directory), before)


def arms(run, leg, extra):
    label = leg + '-lost'
    directory = run.path / label / 'data'
    logs = directory / 'appendonlydir'
    keep = run.path / label / 'keep'
    keep.mkdir(parents=True)
    with boot(run, label, directory, extra, refusal=False) as server:
        c = server.conn()
        for i in range(40):
            assert c.cmd('SET', 'old:%d' % i, i) == b'OK'
        c.close()
    shutil.copy(logs / (NAME + '.1.incr.tomo'), keep)          # the log before its first rewrite
    with boot(run, label, directory, extra, refusal=False) as server:
        c = server.conn()
        assert c.cmd('DBSIZE') == 40
        rewrite(c)
        for i in range(10):
            assert c.cmd('SET', 'new:%d' % i, i) == b'OK'
        c.close()
    names = sorted(p.name for p in logs.iterdir())
    data = [n for n in names if n.endswith('.tomo')]
    run.check(label + ': a rewritten log is a base, an increment and a manifest', (len(data), len(names)), (2, 3))
    increment = next(n for n in data if '.incr.' in n)
    manifest = keep / (NAME + '.manifest')
    shutil.move(logs / (NAME + '.manifest'), manifest)
    refused(run, label, directory, extra, data)
    shutil.copy(logs / next(n for n in data if '.base.' in n), directory / 'dump.tomo')  # an older image
    refused(run, label, directory, extra, data)
    with boot(run, label, directory, extra, log='no') as server:
        c = server.conn() if server.booted else None
        run.check(label + ': appendonly no is not concerned, the dump is loaded', c and c.cmd('DBSIZE'), 40)
        if c: c.close()
    (directory / 'dump.tomo').unlink()
    shutil.copy(manifest, logs)
    with boot(run, label, directory, extra) as server:
        c = server.conn() if server.booted else None
        run.check(label + ': with the manifest back everything is there',
                  c and (c.cmd('DBSIZE'), c.cmd('GET', 'new:9')), (50, b'9'))
        if c:
            # The planner is the same one on a live server: what it cannot read replaces nothing.
            (logs / (NAME + '.manifest')).unlink()
            reply = c.cmd('DEBUG', 'LOADAOF')
            run.check(label + ': DEBUG LOADAOF without the manifest is an error and keeps the data',
                      (isinstance(reply, RespError), c.cmd('DBSIZE')), (True, 50))
            c.close()

    # The increment of the rewrite beside the first one, no base yet.
    for name, content, boots in (('halfway', None, False), ('crash', 80, True), ('crash-torn', 30, True)):
        label = '%s-%s' % (leg, name)
        directory = run.path / label / 'data'
        logs2 = directory / 'appendonlydir'
        logs2.mkdir(parents=True)
        shutil.copy(keep / (NAME + '.1.incr.tomo'), logs2)
        second = (logs / increment).read_bytes()
        if content == 80 and '--strict-order' in extra:
            content = 160  # the strict engine opens its order domain with the file
        (logs2 / increment).write_bytes(second[:content])
        if not boots:
            refused(run, label, directory, extra, [NAME + '.1.incr.tomo', increment])
            continue
        with boot(run, label, directory, extra) as server:
            c = server.conn() if server.booted else None
            run.check(label + ': a first rewrite cut before its manifest loses nothing',
                      c and (c.cmd('DBSIZE'), c.cmd('SET', 'on', 'go')), (40, b'OK'))
            if c: c.close()

    label = leg + '-empty'
    directory = run.path / label / 'data'
    logs3 = directory / 'appendonlydir'
    for step, files in (('no directory', None), ('empty directory', []),
                        ('temporary files and another log', [NAME + '.3.base.tomo.tmp.123.4', 'notes.txt',
                                                              'other.aof.3.base.tomo', NAME + 'x.2.incr.tomo'])):
        shutil.rmtree(logs3, ignore_errors=True)
        if files is not None:
            logs3.mkdir(parents=True)
            for name in files:
                (logs3 / name).write_bytes(second)
        with boot(run, label, directory, extra) as server:
            c = server.conn() if server.booted else None
            run.check('%s: %s: starts empty' % (label, step), c and c.cmd('DBSIZE'), 0)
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
        try:
            arms(run, leg, LEGS[leg])
        except Exception:
            traceback.print_exc()
            run.check(leg + ': completed', False, True)
    return bool(run.finish('persist13_manifest'))


if __name__ == '__main__':
    sys.exit(main())
