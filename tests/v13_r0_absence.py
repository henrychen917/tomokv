#!/usr/bin/env python3
"""Nothing of split mode is left in the sources, the linked image or an installation."""
import argparse
from pathlib import Path
import re
import subprocess

from v13_r0_identity import ROOT, file_sha, require

LEGACY = ('ERR FLIP cannot bound retained descriptors',
          'ERR FLIP could not reserve listener and descriptor state')
RETIRED = re.compile(r'tomokv-split|(?:a|t)san-split|TOMO_SPLIT|ThreadMode::Split|ExLoopT<false>|'
                     r'flipctl|flip[-_]auto|fliplisten|\bFLIP\b|cmd_flip\b|split_drains_bounded|'
                     r'script_front_runs|--ratio\b|Role::Ex\b')


def source(text, file, transitional=False):
    if transitional and file == 'src/core/listener.cc':
        for msg in LEGACY:
            require(text.count(msg) == 1, msg)
            text = text.replace(msg, '')
        for item in ('getrlimit(RLIMIT_NOFILE', 'new ListenerState::Pending[limit.rlim_cur]'):
            require(item in text, item)
    if file == 'Makefile':
        text = '\n'.join(line.split('#', 1)[0] for line in text.splitlines())
    if str(file) == 'src/core/config.h':
        require(text.count('"flip-auto"') == 1, 'the parser names the options that ended')
        text = text.replace('"flip-auto"', '')
    if str(file).endswith(('.cc', '.h', '.inc')):
        text = re.sub(r'^\s*//.*', '', text, flags=re.M)
    hit = RETIRED.search(text)
    require(not hit, (file, hit and hit.group()))


def reject(fn, *args):
    try:
        fn(*args)
    except ValueError:
        return
    raise AssertionError('negative control survived')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('release', type=Path)
    p.add_argument('--tree', type=Path, default=ROOT)
    p.add_argument('--transitional', action='store_true')
    p.add_argument('--installed', type=Path)
    p.add_argument('--sanitizers', nargs='*', type=Path, default=[])
    args = p.parse_args()
    tree = args.tree.resolve()
    files = [tree / 'Makefile', *sorted((tree / 'src').rglob('*')),
             *sorted((tree / 'tools').glob('gen_*.py'))]
    for file in files:
        if file.is_file() and file.suffix in ('', '.cc', '.inc', '.h', '.py', '.S', '.in'):
            source(file.read_text(), str(file.relative_to(tree)), args.transitional)
    reject(source, 'tomokv-split: all', 'Makefile')
    reject(source, 'return cfg.flip_auto;', 'src/core/server.h')
    if args.transitional:
        name = 'src/core/listener.cc'
        reject(source, (tree / name).read_text().replace('new ListenerState::Pending', ''), name, True)
    print('source, target and reader controls passed')
    for path in [args.release, *args.sanitizers]:
        names = subprocess.check_output(['nm', '-C', '--defined-only', path], text=True)
        source(names, path)
        strings = subprocess.check_output(['strings', '-d', path], text=True, errors='replace')
        if args.transitional:
            for msg in LEGACY:
                require(msg in strings, (path, msg))
                strings = strings.replace(msg, '')
        source(re.sub(r'^flip-auto$', '', strings, flags=re.M), path)  # the parser names what ended
        print(file_sha(path), path.name, 'allocated strings and defined symbols passed')
    if args.installed:
        files = [f for f in args.installed.rglob('*') if f.is_file()]
        require(len(files) == 1 and files[0].name == 'tomokv'
                and file_sha(files[0]) == file_sha(args.release), 'package inventory')
        print('install contains exactly the expected release')


if __name__ == '__main__':
    main()
