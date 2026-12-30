#!/usr/bin/env python3
"""Compare raw COMMAND handler output. No sockets, startup, ACL transport or live INFO."""
import argparse
import gzip
import hashlib
from io import BytesIO
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

from _lib import Conn
from v13_r0_surface import C1, DOC, SUFFIXES, require


class Reader:
    read = Conn.read
    _line = Conn._line

    def __init__(self, raw):
        self.file = BytesIO(raw)


def project(name, raw):
    """Keep every byte except the removed row and the outer count."""
    if name.endswith('COUNT'):
        require(raw == b':245\r\n', name)
        return b':244\r\n'
    docs = name.endswith('DOCS')
    names_only = name.endswith('LIST')
    count = 341 if names_only else 245
    reader = Reader(raw)
    header = reader._line()
    multiplier = 2 if docs and name.startswith('resp2') else 1
    typ = b'%' if docs and multiplier == 1 else b'*'
    require(header == typ + str(count * multiplier).encode(), (name, header))
    kept = bytearray(typ + str((count - 1) * multiplier).encode() + b'\r\n')
    seen = set()
    for _ in range(count):
        start = reader.file.tell()
        item = reader.read()
        if docs:
            reader.read()
        verb = item if docs or names_only else item[0]
        require(verb not in seen, (name, verb))
        seen.add(verb)
        if verb != b'flip':
            kept.extend(raw[start:reader.file.tell()])
    require(b'flip' in seen and not reader.file.read(), name)
    return bytes(kept)


def capture(build):
    with TemporaryDirectory(dir=build) as tmp:
        root = Path(tmp)
        for suffix in SUFFIXES:
            for armed in '01':
                directory = root / (f'rl{armed}' + suffix)
                directory.mkdir()
                subprocess.run([build / ('r0-registry' + suffix), armed, directory / 'acl',
                                directory], stdout=subprocess.DEVNULL, check=True, timeout=15)
                files = {f.name: f.read_bytes() for f in sorted(directory.glob('resp*'))}
                require(len(files) == 10, directory)
                yield directory.name, files


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--tree', type=Path, default=C1)
    choice = cli.add_mutually_exclusive_group()
    choice.add_argument('--freeze', type=Path)
    choice.add_argument('--check', action='store_true', help='expect the 244-command projection')
    args = cli.parse_args()
    actual = dict(capture(args.tree.resolve() / 'build'))
    require(len(actual) == 8, 'image coverage')
    if args.freeze:
        require(args.tree.resolve() == C1 and not args.freeze.exists(), 'use a new c1 output')
        ref = {k: v.decode() for k, v in actual['rl0'].items()}
        args.freeze.write_bytes(gzip.compress(json.dumps(ref).encode(), mtime=0))
    frozen = args.freeze or DOC / 'command.json.gz'
    ref = {k: v.encode() for k, v in json.loads(gzip.decompress(frozen.read_bytes())).items()}
    projected = {k: project(k, v) for k, v in ref.items()}
    for name in ref:
        print(name, 'parent', hashlib.sha256(ref[name]).hexdigest(),
              'projected', hashlib.sha256(projected[name]).hexdigest())
    expected = projected if args.check else ref
    failures = 0
    for key, files in actual.items():
        changed = [name for name in expected.keys() | files.keys()
                   if expected.get(name) != files.get(name)]
        failures += len(changed)
        print(key, 'mismatches', len(changed))
    print('projected' if args.check else 'parent', 'matches', 80 - failures, '/ 80')
    return int(bool(failures))


if __name__ == '__main__':
    raise SystemExit(main())
