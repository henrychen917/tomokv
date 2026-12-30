"""Read the two release links and compare all loaded functions with R0's verifier."""
import argparse
import ast
from bisect import bisect_left
from collections import Counter
import csv
import gzip
from pathlib import Path
import shlex
import subprocess

from v13_r0_native import compare, extract
from v13_r0_identity import file_sha, require
from v13_k0_native import Data, hot


def read_arm(log, path):
    # A separate, nonexecutable, relocation-preserving link. extract verifies
    # its loaded code and constants against the corresponding real image.
    (line,) = [s for s in log.read_text().splitlines()
               if s.startswith('g++ ') and f' -o {path} ' in s]
    cmd = shlex.split(line)
    side = path.with_name('audit-relocs')
    cmd[cmd.index('-o') + 1] = str(side)
    subprocess.run(cmd + ['-Wl,--strip-debug,--emit-relocs'], check=True)
    side.chmod(0o644)
    print('Image', path, file_sha(path), 'sidecar', file_sha(side), flush=True)
    return extract(path)


def resolve(pre, post, report):
    data = Data(pre), Data(post)
    destinations = set(), set()
    kinds = Counter()
    for line in report.with_suffix('.targets').read_text().splitlines():
        if not line.startswith(' '):
            symbol = line.split('\t')[-1]
            continue
        x, y = map(ast.literal_eval, line.split(' -> '))
        require(x[:2] == y[:2], line)
        a, b = x[2], y[2]
        if a[0] == b[0] == 'label':
            pc, left = data[0].load(a[1])
            dest, right = data[1].load(b[1])
            n = next((i for i in range(len(left)) if left[i] != right[i]), len(left))
            print('literal', symbol, x[0], hex(pc), hex(dest), 'equal bytes', n)
            destinations[0].add(pc)
            destinations[1].add(dest)
            kinds['literal', n] += 1
        elif a[0] == b[0] == 'function':
            names = [tuple(k[-1] for k in v[1]) for v in (a, b)]
            kinds['function', 'same names' if names[0] == names[1] else 'changed names',
                  'same offset' if a[2] == b[2] else 'changed offset'] += 1
        else:
            kinds[a[0], b[0]] += 1
    print('target differences', kinds)
    return destinations


def instructions(pre, post, report):
    # Full opcodes including raw offsets, targets and constants for every
    # changed, added, missing or re-emitted body. Keep aliases in the index.
    with report.with_suffix('.tsv').open() as f:
        changed = [r for r in csv.DictReader(f, delimiter='\t')
                   if r['status'] not in ('identical', 'displacements')]
    with gzip.open(report.with_suffix('.instructions.gz'), 'wt') as out:
        for side, path in [('pre', pre), ('post', post)]:
            ranges = sorted({(int(r[side+'_pc'], 16), int(r[side+'_size']))
                             for r in changed if r[side+'_pc'] != '-'})
            print(side, file_sha(path), file=out)
            i = 0
            with subprocess.Popen(['objdump', '-dw', path], stdout=subprocess.PIPE) as obj:
                for line in obj.stdout:
                    if b':\t' not in line or i == len(ranges):
                        continue
                    pc = int(line.split(b':', 1)[0], 16)
                    while i < len(ranges) and pc >= sum(ranges[i]):
                        i += 1
                    if i != len(ranges) and pc >= ranges[i][0]:
                        out.write(line.decode())
                require(not obj.wait(), 'objdump failed')


def review_index(report):
    """Pair shifted emitters by name and show where altered code can execute."""
    with gzip.open(report.with_suffix('.changes.tsv.gz'), 'rt') as f:
        changes = list(csv.DictReader(f, delimiter='\t'))
    names = subprocess.check_output(['c++filt', *(r['symbol'] for r in changes)], text=True).splitlines()
    pcs = {'pre': [], 'post': []}
    with gzip.open(report.with_suffix('.instructions.gz'), 'rt') as f:
        for line in f:
            if line.startswith(('pre ', 'post ')):
                side = line.split()[0]
            elif len(line.split('\t')) >= 3 and line.split('\t')[2].strip():
                pcs[side].append(int(line.split(':')[0], 16))
    with report.with_suffix('.review.tsv').open('w') as f:
        fields = [s + '_' + k for s in pcs for k in ('pc', 'line', 'page', 'bytes', 'insns')]
        print('status', 'source', 'unit', 'effect', *fields, 'name', sep='\t', file=f)
        for r, name in zip(changes, names, strict=True):
            if r['status'] == 'target':
                cause = 'Lua literal' if name == 'str_format' else 'linked target'
            elif 'uring_boot.cc' in r['source']:
                cause = 'boot, allocation or static storage'
            elif 'run_fused_server' in name or 'Ring::init(' in name:
                cause = 'worker setup or planner init'
            elif 'cmd_info(' in name:
                cause = 'INFO'
            elif r['status'] in ('added', 'removed'):
                cause = 'emitter, clone or folded template'
            else:
                cause = 'same source, recompiled caller or neighbour'
            values = []
            for side, addresses in pcs.items():
                if r[side+'_pc'] == '-':
                    values.extend(['-'] * 5)
                    continue
                pc, size = int(r[side+'_pc'], 16), int(r[side+'_size'])
                count = bisect_left(addresses, pc + size) - bisect_left(addresses, pc)
                require(count > 0 or not size, name)
                values.extend([hex(pc), pc % 64, pc % 4096, size, count])
            print(r['status'], r['source'], r['unit'], cause, *values, name, sep='\t', file=f)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('out', type=Path)
    args = cli.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    root = Path('build')
    pre, post = root / 'pre/tomokv', root / 'tomokv'
    report = args.out / 'specialization'
    a = read_arm(root / 't0/pre.log', pre)
    b = read_arm(root / 't0/all.log', post)
    require(a[1] == b[1], 'unexpected translation unit change')
    compare(report, a, b)
    targets = resolve(pre, post, report)
    instructions(pre, post, report)
    review_index(report)
    hot(pre, post, report, targets)


if __name__ == '__main__':
    main()
