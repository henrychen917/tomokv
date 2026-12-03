#!/usr/bin/env python3
"""Emit one-source-reversion overlays; compile/run only under lk-build."""
import pathlib
import shutil
import sys

arm, destination = sys.argv[1:]
root = pathlib.Path(destination)
shutil.copytree('src', root / 'src', dirs_exist_ok=True)
(root / 'tests').mkdir(parents=True, exist_ok=True)
shutil.copyfile('tests/tornread_unit.cc', root / 'tests/tornread_unit.cc')
if arm == 'xread':
    path = root / 'src/core/io_loop.h'
    old = '(__builtin_expect(!(spec->flags & CmdFlags::Blocking) || immediate_stream, true))'
    new = '!(spec->flags & CmdFlags::Blocking)'
else:
    raise SystemExit('unknown control ' + arm)
source = path.read_text()
assert source.count(old) == 1, (arm, source.count(old))
path.write_text(source.replace(old, new))
