#!/usr/bin/env python3
"""Emit one-source-reversion overlays; compile/run only under lk-build."""
import source_tokens as cpp
import pathlib
import re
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
source = str(cpp.original(path))
# Where the source breaks its lines does not matter.
found = list(re.finditer(r'\s*'.join(map(re.escape, re.findall(r'\w+|\W', old.replace(' ', '')))), source))
assert len(found) == 1, (arm, len(found))
path.write_text(source[:found[0].start()] + new + source[found[0].end():])
