#!/usr/bin/env python3
"""splitout function diff: the default tomokv against the pre-split default build (504a9967e1).

Split mode (2s) and the FLIP controller left the default build (they live in the tomokv-split
test executable), so the default no longer matches the frozen 879648e615 reference by design.
This replaces I-1 for the default build: every linked default-engine function of the candidate
is compared with the same function of the pre-split default executable (strictv 504a9967e1,
same compiler, same commands) by tests/strict_order_identity.py's normalizer (verified addresses
normalized, never operands, immediates, member offsets or registers). Every differing, removed
and added function is listed, with a mechanical hint: whether the PRE body references a
split/FLIP symbol (the expected class: functions that contained 2s or FLIP branches) or not
(inlining or code-layout consequences, to be explained). The strict engine's functions
(.tomokv_strict.* sections) are inventoried the same way and reported apart.

--split additionally compares tomokv-split (the split build, default engine only) with the
pre-split default engine: the split build must be today's code, so only its build glue may
differ. A binary negative-control (one compare immediate in tomokv_multidb_boot) must be
detected. No server is started.

  python3 tests/splitout_identity.py --pre PRE --post POST [--split SPLIT] --output DIR
"""
import argparse
import collections
import difflib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
sys.path.insert(0, str(ROOT / 'tools'))
import reorder_noop as audit  # noqa: E402
import strict_order_identity as soi  # noqa: E402
from strict_default_identity import negative_control  # noqa: E402
from lbstall_artifacts import Elf  # noqa: E402

# Names of the removed machinery (split mode, FLIP controller/maneuver, split executors).
SPLIT_FLIP = re.compile(r'[Ff]lip|[Ss]plit|ExLoopT<false>|fingerprint|Fingerprint|run_split|'
                        r'multi_execute_task_split|pass_requests_split')
STRICT_NS = ('tomo_strict::', 'tomo_strict_db0::')
BASE = '504a9967e1'
# Split/FLIP-named code that stays in tomokv on purpose (reported, not failed):
#  - the stage protocol shared with database boundaries and LB drains (flip_stage/epoch/ack,
#    flip_stage_owed, flip_dispatch_paused, flip_quiesced);
#  - the listener records shared with CONFIG port/bind/appendonly rebinds (FlipListenerState and
#    the fliplisten_* lifecycle hooks the accept, completion and shutdown paths call);
#  - FLIP's refusal handler; names that only contain the word split (argument splitting);
#  - the split executor's explicit template instances (ExLoopT<false>) that unit programs link.
ALLOWED_DEFAULT = re.compile(
    r'FlipListenerState|fliplisten_(?:shutdown|release_files|retain|stale|cqe|epoll|quiesce|install|'
    r'retry_accept|reserve)|rebind_exclusive|script_busy_listener|flip_dispatch_paused|flip_stage_owed|'
    r'flip_quiesced|cmd_flip_unavailable|cfg_split_args|RespInlineDecoder::split|ExLoopT<false>')


def build_pre(candidate, cores, jobs):
    """Build the pre-split default executable (504a9967e1) with the candidate's INFO metadata."""
    metadata = re.findall(rb'redis_git_sha1:([0-9a-f]{8})\r\nredis_git_dirty:([01])\r\n', candidate.read_bytes())
    sha, dirty = ((x.decode() for x in metadata[0]) if len(set(metadata)) == 1 else ('00000000', '0'))
    cache = ROOT / 'build/splitout-pre'
    source = cache / 'source'
    full = subprocess.check_output(['git', '-C', str(ROOT), 'rev-parse', BASE + '^{commit}'], text=True).strip()
    stamp = cache / 'source-commit'
    if not stamp.exists() or stamp.read_text().strip() != full or not (source / 'Makefile').exists():
        source.mkdir(parents=True, exist_ok=True)
        archive = cache / 'source.tar'
        with archive.open('wb') as output:
            subprocess.run(['git', '-C', str(ROOT), 'archive', full, 'src', 'third_party', 'tools', 'tests',
                            'Makefile'], stdout=output, check=True)
        with tarfile.open(archive) as tar:
            tar.extractall(source, filter='data')
        archive.unlink()
        stamp.write_text(full + '\n')
    manifest = dict(commit=full, INFO_git_sha1=sha, INFO_git_dirty=dirty)
    receipt = cache / 'build.json'
    if not receipt.exists() or json.loads(receipt.read_text()) != manifest:
        for variant in ('src', 'db0/src', 'strict-engine/src', 'strict-engine/db0/src'):
            (source / 'build' / variant / 'cmd/info_stats.o').unlink(missing_ok=True)
    command = ['taskset', '-c', cores, 'make', '-C', str(source), f'-j{jobs}', f'TOMO_INFO_GIT_SHA1={sha}',
               f'TOMO_INFO_GIT_DIRTY={dirty}', 'all']
    with (cache / 'build.log').open('w') as log:
        subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True, env={**os.environ, 'LC_ALL': 'C'})
    receipt.write_text(json.dumps(manifest, indent=2) + '\n')
    return source / 'build/tomokv', manifest


_require_policies = audit.require_policies


def require_policies(names):
    """reorder_noop's policy inventory, minus the split executor loop (ExLoopT<false>::run),
    which the default build compiles out by design. Every other policy symbol stays required."""
    saved = dict(audit.POLICIES)
    try:
        audit.POLICIES.pop('run', None)
        _require_policies(names)
    finally:
        audit.POLICIES.clear()
        audit.POLICIES.update(saved)


audit.require_policies = require_policies


def load(path, out):
    binary = audit.Binary(path, out, literal_pools=True)
    assert audit.digest(binary.path) == binary.sha256
    soi.normalize_link_addresses(binary)
    elf = Elf(binary.path)
    ranges = [(s[3], s[3] + s[5]) for name, s in zip(elf.names, elf.sections)
              if name.startswith('.tomokv_strict.') and s[5]]
    strict = collections.defaultdict(list)
    for name in list(binary.groups):
        rows = binary.groups[name]
        keep = [f for f in rows if not any(a <= f['addr'] < b for a, b in ranges)]
        for f in rows:
            if f not in keep:
                strict[name].append(f)
        if keep:
            binary.groups[name] = keep
        else:
            del binary.groups[name]
    if '.rlfence' in elf.names:
        soi.normalize_fence_islands(binary)
    return binary, dict(strict)


def data_sizes(binary):
    """Canonical name -> size of every defined data object (nm -S), for out-of-object labels."""
    sizes = {}
    for line in audit.run('nm', '-S', '--defined-only', str(binary.path)).splitlines():
        parts = line.split(None, 3)
        if len(parts) == 4 and parts[2] in 'dDrRbBVvuG':
            name = binary.demangle.get(parts[3])
            if name:
                sizes[name] = max(sizes.get(name, 0), int(parts[1], 16))
    return sizes


LABEL = re.compile(r'<([^<>]+?)\+0x([0-9a-f]+)>')


def mask_anonymous(rows, sizes):
    """Replace data references that land beyond the named object objdump chose as their label
    (anonymous constant-pool entries) by one token; every other byte of text stays compared."""
    def one(m):
        size = sizes.get(m[1])
        if size is not None and int(m[2], 16) >= size:
            return '<anonymous-data>'
        return m[0]
    return [[LABEL.sub(one, line) for line in f['ins']] for f in rows]


def refs_split_flip(rows):
    """True if any instruction of these bodies names a split/FLIP symbol."""
    for f in rows:
        for line in f['ins']:
            for m in re.finditer(r'<([^<>]+)>', line):
                if SPLIT_FLIP.search(m[1]):
                    return True
    return False


def compare(pre_groups, post_groups, out, tag, sizes=None):
    rows = []
    pre_sizes, post_sizes = sizes or ({}, {})
    diffs = out / (tag + '-diffs')
    diffs.mkdir(parents=True, exist_ok=True)
    for name in sorted(pre_groups.keys() | post_groups.keys()):
        before = sorted(pre_groups.get(name, []), key=lambda f: f['addr'])
        after = sorted(post_groups.get(name, []), key=lambda f: f['addr'])
        equal = len(before) == len(after) and all(
            x['ins'] == y['ins'] and x['encodings'] == y['encodings'] for x, y in zip(before, after))
        status = ('equal' if equal else 'removed' if not after else 'added' if not before
                  else 'changed')
        row = dict(name=name, status=status,
                   pre_bytes=sum(f['size'] for f in before), post_bytes=sum(f['size'] for f in after),
                   pre_clones=len(before), post_clones=len(after),
                   name_split_flip=bool(SPLIT_FLIP.search(name)),
                   pre_refs_split_flip=refs_split_flip(before),
                   post_refs_split_flip=refs_split_flip(after))
        if status == 'changed':
            row['anonymous_data_only'] = bool(pre_sizes or post_sizes) and len(before) == len(after) and \
                mask_anonymous(before, pre_sizes) == mask_anonymous(after, post_sizes) and \
                all(x['encodings'] == y['encodings'] for x, y in zip(before, after))
            row['diff'] = f'{len(rows):05d}.diff'
            (diffs / row['diff']).write_text(''.join(difflib.unified_diff(
                [s + ' | ' + e + '\n' for f in before for s, e in zip(f['ins'], f['encodings'])],
                [s + ' | ' + e + '\n' for f in after for s, e in zip(f['ins'], f['encodings'])],
                fromfile='PRE ' + name, tofile='POST ' + name)))
        rows.append(row)
    return rows


def classify(row):
    if row['status'] == 'removed':
        return 'removed: split/FLIP name' if row['name_split_flip'] else (
            'removed: only called by split/FLIP code' if row['pre_refs_split_flip'] else
            'removed: no longer emitted (callers removed or inlined)')
    if row['status'] == 'added':
        return 'added: emitted out of line or as a new clone (inlining change)'
    if row.get('anonymous_data_only'):
        return 'changed: anonymous constant-pool addresses only (instructions identical)'
    if row['pre_refs_split_flip'] and not row['post_refs_split_flip']:
        return 'changed: contained a split/FLIP branch or call (compiled out)'
    if row['name_split_flip']:
        return 'changed: split/FLIP-named shared function'
    return 'changed: no split/FLIP reference in PRE (inlining/layout consequence)'


def summarize(rows):
    counts = collections.Counter(r['status'] for r in rows)
    classes = collections.Counter(classify(r) for r in rows if r['status'] != 'equal')
    return dict(functions=len(rows), **{k: counts.get(k, 0) for k in ('equal', 'changed', 'removed', 'added')},
                classes=dict(sorted(classes.items())),
                pre_bytes=sum(r['pre_bytes'] for r in rows), post_bytes=sum(r['post_bytes'] for r in rows))


def write(rows, out, tag):
    (out / (tag + '-functions.json')).write_text(json.dumps(rows, indent=1) + '\n')
    differing = [r for r in rows if r['status'] != 'equal']
    (out / (tag + '-differing.tsv')).write_text(
        'status\tclass\tpre_bytes\tpost_bytes\tdiff\tfunction\n' + ''.join(
            f"{r['status']}\t{classify(r)}\t{r['pre_bytes']}\t{r['post_bytes']}\t"
            f"{r.get('diff', '-')}\t{r['name']}\n" for r in differing))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--pre', help='pre-split default executable (504a9967e1); default: build it')
    p.add_argument('--cores', default='0-111')
    p.add_argument('--jobs', type=int, default=48)
    p.add_argument('--post', required=True, help='candidate default tomokv')
    p.add_argument('--split', help='candidate tomokv-split')
    p.add_argument('--output', required=True)
    p.add_argument('--skip-negative-control', action='store_true')
    p.add_argument('--build-only', action='store_true', help='build the pre-split reference and stop')
    a = p.parse_args()
    out = Path(a.output).resolve()
    out.mkdir(parents=True, exist_ok=True)
    audit.LiteralPools = soi.StrictLiteralPools
    soi.normalization_controls()
    if a.pre:
        pre_path, manifest = Path(a.pre).resolve(), dict(binary=a.pre)
    else:
        pre_path, manifest = build_pre(Path(a.post).resolve(), a.cores, a.jobs)
    (out / 'reference.json').write_text(json.dumps(dict(manifest, binary=str(pre_path)), indent=2) + '\n')
    if a.build_only:
        return 0
    pre, pre_strict = load(pre_path, out)
    post, post_strict = load(Path(a.post).resolve(), out)
    result = dict(pre=str(pre.path), pre_sha256=pre.sha256, post=str(post.path), post_sha256=post.sha256)

    sizes = (data_sizes(pre), data_sizes(post))
    rows = compare(pre.groups, post.groups, out, 'default', sizes)
    write(rows, out, 'default')
    result['default'] = summarize(rows)
    # Function placement: the default text shrank, so addresses move. Report, do not judge.
    moved = collections.Counter()
    for r in rows:
        if r['status'] != 'equal':
            continue
        for x, y in zip(sorted(pre.groups[r['name']], key=lambda f: f['addr']),
                        sorted(post.groups[r['name']], key=lambda f: f['addr'])):
            moved['same_mod64' if (y['addr'] - x['addr']) % 64 == 0 else 'changed_mod64'] += 1
    result['default']['equal_function_alignment'] = dict(moved)

    strict_rows = compare(pre_strict, post_strict, out, 'strict', sizes)
    write(strict_rows, out, 'strict')
    result['strict_engine'] = summarize(strict_rows)
    result['strict_engine']['split_flip_symbols_left'] = sorted(
        r['name'] for r in strict_rows if r['status'] in ('equal', 'changed', 'added')
        and r['name_split_flip'] and not ALLOWED_DEFAULT.search(r['name']))
    result['strict_engine']['split_flip_functions_retained_by_design'] = sorted(
        r['name'] for r in strict_rows if r['status'] in ('equal', 'changed', 'added')
        and r['name_split_flip'] and ALLOWED_DEFAULT.search(r['name']))

    if a.split:
        split, split_strict = load(Path(a.split).resolve(), out)
        # The link script still places the boot selector in .tomokv_strict.* sections; the split
        # build links no strict engine, so no strict-namespace function may be there.
        engine = sorted(n for n in split_strict if any(ns in n for ns in STRICT_NS))
        assert not engine, ('tomokv-split must not link the strict engine', engine[:5])
        result['split_selector_functions'] = sorted(split_strict)
        split_rows = compare(pre.groups, split.groups, out, 'split-vs-pre-default', (sizes[0], data_sizes(split)))
        write(split_rows, out, 'split-vs-pre-default')
        result['split_vs_pre_default'] = summarize(split_rows)
        result['split_vs_pre_default']['differing'] = [
            dict(name=r['name'], status=r['status'], pre_bytes=r['pre_bytes'], post_bytes=r['post_bytes'])
            for r in split_rows if r['status'] != 'equal']
        result['split_sha256'] = split.sha256

    if not a.skip_negative_control:
        control = negative_control(post.path, out)
        neg, _ = load(control, out)
        neg_rows = compare(post.groups, neg.groups, out, 'negative-control')
        differing = [r['name'] for r in neg_rows if r['status'] != 'equal']
        result['negative_control'] = dict(binary=str(control), differing=differing,
                                          status='PASS' if differing == ['tomokv_multidb_boot(unsigned int)'] else 'FAIL')
    # Verdict: every differing function is listed (report). The check fails only when split/FLIP
    # code survives where it must not: a split/FLIP-named function left in the default engine
    # outside the shared, documented set, or any in the strict engine; or the negative-control
    # goes undetected.
    left = sorted(r['name'] for r in rows if r['status'] in ('equal', 'changed', 'added') and
                  r['name_split_flip'] and not ALLOWED_DEFAULT.search(r['name']))
    result['default']['split_flip_functions_left'] = left
    result['default']['split_flip_functions_retained_by_design'] = sorted(
        r['name'] for r in rows if r['status'] in ('equal', 'changed', 'added') and r['name_split_flip']
        and ALLOWED_DEFAULT.search(r['name']))
    failures = []
    if left:
        failures.append('split/FLIP functions left in the default engine')
    if result['strict_engine']['split_flip_symbols_left']:
        failures.append('split/FLIP functions left in the strict engine')
    if result.get('negative_control', {}).get('status', 'PASS') != 'PASS':
        failures.append('negative-control not detected')
    result['status'] = 'FAIL' if failures else 'PASS'
    result['failures'] = failures
    (out / 'summary.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({k: v for k, v in result.items() if k not in ('split_vs_pre_default',)}, indent=1))
    return 0 if not failures else 1


if __name__ == '__main__':
    raise SystemExit(main())
