#!/usr/bin/env python3
"""strict6single extended identity: the one executable's default side against the two-executable
default build (strictv a6e0ed4802: tomokv + tomokv-strict, the last two-executable commit).

Build that commit's default executable with the candidate's cold INFO build metadata, then compare
every linked function with tests/strict_order_identity.py --whole-default (normalized addresses,
never operands; the strict side, .tomokv_strict.*, is inventoried apart). The only differences
allowed are the boot selection: main's wrapped call target (tomokv_strict_handoff before,
tomokv_engine_select after) and the removed hand-off itself. Every differing function is listed.
Also records each default function's address modulo 64 and modulo 4096 on both sides, and runs a
binary negative-control (one compare immediate in tomokv_multidb_boot) that must be detected.
No server is started.
"""
import argparse
import collections
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
from strict_default_identity import negative_control

BASE = 'a6e0ed4802'
ALLOWED = {'main', 'main.cold', 'tomokv_strict_handoff', 'tomokv_engine_select'}


def reference(candidate, cores, jobs):
    metadata = re.findall(rb'redis_git_sha1:([0-9a-f]{8})\r\nredis_git_dirty:([01])\r\n', candidate.read_bytes())
    assert len(set(metadata)) == 1, 'candidate INFO build metadata missing/ambiguous'
    sha, dirty = (x.decode() for x in metadata[0])
    cache = ROOT / 'build/strict6single/twobin'; source = cache / 'source'; objects = source / 'build'
    full = subprocess.check_output(['git', '-C', str(ROOT), 'rev-parse', BASE + '^{commit}'], text=True).strip()
    manifest = dict(commit=full, INFO_git_sha1=sha, INFO_git_dirty=dirty)
    stamp = cache / 'source-commit'
    if not stamp.exists() or not (source / 'Makefile').exists():
        source.mkdir(parents=True, exist_ok=True)
        archive = cache / 'source.tar'
        with archive.open('wb') as output:
            subprocess.run(['git', '-C', str(ROOT), 'archive', full], stdout=output, check=True)
        with tarfile.open(archive) as tar: tar.extractall(source, filter='data')
        archive.unlink(); stamp.write_text(full + '\n')
    assert stamp.read_text().strip() in (full, BASE), 'unexpected reference source commit'
    receipt = cache / 'build.json'
    if not receipt.exists() or json.loads(receipt.read_text()) != manifest:
        for variant in ('src', 'db0/src', 'strict/src', 'strict/db0/src'):
            (objects / variant / 'cmd/info_stats.o').unlink(missing_ok=True)
    # The primary build root of that tree builds both executables (tomokv-strict for the size table).
    command = ['taskset', '-c', cores, 'make', '-C', str(source), f'-j{jobs}',
               f'TOMO_INFO_GIT_SHA1={sha}', f'TOMO_INFO_GIT_DIRTY={dirty}', 'all']
    with (cache / 'build.log').open('w') as log:
        subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True, env={**os.environ, 'LC_ALL': 'C'})
    receipt.write_text(json.dumps(manifest, indent=2) + '\n')
    return objects / 'tomokv', manifest


def page_offsets(out):
    """Per default function: address mod 4096 on both sides (from the alignment inventory)."""
    rows = json.loads((out / 'alignment.json').read_text())
    deltas = collections.Counter()
    for r in rows:
        if r['pre'] and r['post'] and r['name'] not in ALLOWED:
            deltas[(int(r['post'], 16) - int(r['pre'], 16)) % 4096] += 1
    return {hex(k): v for k, v in sorted(deltas.items())}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True); p.add_argument('--output', required=True)
    p.add_argument('--cores', default='0-111'); p.add_argument('--jobs', type=int, default=48)
    p.add_argument('--build-only', action='store_true'); a = p.parse_args()
    candidate = Path(a.binary).resolve(); out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    pre, manifest = reference(candidate, a.cores, a.jobs)
    (out / 'reference.json').write_text(json.dumps(dict(manifest, binary=str(pre)), indent=2) + '\n')
    if a.build_only: return 0
    results = []
    for label, binary in (('candidate', candidate), ('negative-control', negative_control(candidate, out))):
        dest = out / label
        command = ['taskset', '-c', a.cores, sys.executable, str(ROOT / 'tests/strict_order_identity.py'),
                   '--pre', str(pre), '--post', str(binary), '--whole-default', '--output', str(dest)]
        with (out / (label + '.log')).open('w') as log:
            rc = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT).returncode
        summary = json.loads((dest / 'summary.json').read_text())
        differing = summary['differing_symbols']
        unexpected = [n for n in differing if n not in ALLOWED]
        misaligned = summary['alignment_changed']
        if label == 'candidate':
            status = 'PASS' if not unexpected and not misaligned else 'FAIL'
        else:
            status = 'PASS' if unexpected == ['tomokv_multidb_boot(unsigned int)'] else 'FAIL'
        row = dict(label=label, status=status, returncode=rc, differing_functions=differing,
                   unexpected=unexpected, alignment_mod64_changed=misaligned,
                   functions=summary['functions'], equal=summary['equal'],
                   strict_side=summary.get('strict_side', {}).get('post', {}),
                   page_offset_deltas=page_offsets(dest) if label == 'candidate' else None)
        results.append(row)
        print(status, label, json.dumps({k: v for k, v in row.items() if k != 'strict_side'}), flush=True)
    (out / 'result.json').write_text(json.dumps(results, indent=2) + '\n')
    return 0 if all(r['status'] == 'PASS' for r in results) else 1


if __name__ == '__main__':
    raise SystemExit(main())
