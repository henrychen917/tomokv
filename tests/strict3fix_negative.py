#!/usr/bin/env python3
"""strict3fix negative-controls: seeded-defect fixture images that must fail.

Each negative-control replaces only the translation units owning the seeded
defect, links a private image, and runs its witness rows. A detection requires
the witness's ARMED line, then the exact expected failure: a require() exit 1
with its message, or a TOMO_ASSERT abort (SIGABRT) naming the exact mapped site.
A witness reaching its PASS line, a timeout or any other crash is a FAIL.
Run after the release strictplumb fixtures are built. No server is started.
"""
import argparse
import concurrent.futures
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
from typing import NamedTuple

ROOT = Path(__file__).resolve().parents[1]
BASE = 'build/strictplumb/fixtures/release'
UNIT = 'tests/core_concurrency_unit.cc'
ATOMIC = 'tests/atomic_survivors_unit.cc'


class Abort(NamedTuple):
    condition: str
    diagnostic: str


# Source selectors, not runtime messages or hard-coded ids. The image's generated
# assertion map supplies the id; the separate fprintf diagnostics still print.
GATE = 'passed && "strict gate-before-install"'
CLASSIFIED = 'classified && "strict retirement requires Barrier or GatePassed"'
WATERMARK = 'x <= m && "strict retirement requires X <= M"'
# name: (defines, replaced sources, fixture, [(row, args, kind, expected)])
CASES = {
    'old-probe': (['TOMO_STRICT3FIX_OLD_BLOCKING_PROBE'], [ATOMIC], 'atomic-unit', [
        ('strict3fix-priority', ['1s', '1'], 'require',
         'blocked waiter MUST retain push priority over foreign LPOP'),
        ('strict3fix-stale-probe', ['1s', '1'], 'require',
         'newest-empty probe MUST NOT busy-loop on an old-cut element')]),
    # An NB write executes without G and without recording GatePassed. strict4gate F8: the
    # in-place install assertion is now the first detector of an in-place NB write.
    'bypass': (['TOMO_STRICT3FIX_NC_BYPASS'], [UNIT], 'unit', [
        ('strict3fix-nc-reserve', [], 'abort', Abort(GATE, 'strict gate-before-install: commit reserve')),
        ('strict3fix-nc-group', [], 'abort', Abort(GATE, 'strict gate-before-install: group candidate install')),
        ('strict3fix-nc-retire', [], 'abort', Abort(GATE, 'strict gate-before-install: in-place write'))]),
    # Install detectors removed: the drain's retirement check is the first detector.
    'bypass-retire': (['TOMO_STRICT3FIX_NC_BYPASS', 'TOMO_STRICT3FIX_NC_NO_INSTALL_ASSERT'],
                      [UNIT, 'src/core/order_watermark.cc'], 'unit', [
        ('strict3fix-nc-retire', [], 'abort', Abort(CLASSIFIED, 'strict retirement classification: '))]),
    # strict4gate F8: a Write published without NB classification records no GatePassed
    # (GatePassed is NB-only), so the drain's retirement check must abort.
    'unclassified': (['TOMO_STRICT4GATE_NC_UNCLASSIFIED'], ['src/core/order_watermark.cc'], 'unit', [
        ('strict4gate-nc-unclassified', [], 'abort', Abort(CLASSIFIED, 'strict retirement classification: '))]),
    # Install detectors removed: the group commit draw becomes the first detector.
    'bypass-draw': (['TOMO_STRICT3FIX_NC_BYPASS', 'TOMO_STRICT3FIX_NC_NO_INSTALL_ASSERT'],
                    [UNIT, 'src/core/order_watermark.cc'], 'unit', [
        ('strict3fix-nc-group-draw', [], 'abort', Abort(GATE, 'strict gate-before-install: group commit draw'))]),
    # Draw detectors removed: the plain candidate install becomes the first detector.
    'bypass-install': (['TOMO_STRICT3FIX_NC_BYPASS', 'TOMO_STRICT3FIX_NC_NO_DRAW_ASSERT'],
                       [UNIT, 'src/core/order_watermark.cc'], 'unit', [
        ('strict3fix-nc-plain', [], 'abort', Abort(GATE, 'strict gate-before-install: plain candidate install'))]),
    'retire-x': (['TOMO_STRICT3_NO_ACK_M'], ['src/core/strict_order.cc'], 'unit', [
        ('strict3fix-nc-retire-x', [], 'abort', Abort(WATERMARK, 'strict retirement watermark: '))]),
}


def assertion_site(sites, condition):
    matches = [site for site in sites
               if site['file:line'].rsplit(':', 1)[0] == 'src/core/order_watermark.cc'
               and ''.join(site['condition'].split()) == ''.join(condition.split())]
    assert len(matches) == 1, ('expected one assertion site', condition, matches)
    return matches[0]


def witness_ok(rc, text, row, diagnostic, assertion=None):
    armed = text.find('ARMED witness ')
    detected = text.find(diagnostic)
    if armed < 0 or detected <= armed or ('ARMED ' + row + ' PASS') in text:
        return False
    if assertion is None:
        return rc == 1
    # Match the id in the assertion line, not a number elsewhere in the log.
    failure = re.search(r'(?:^|: )' + re.escape(assertion) + r'$', text, re.MULTILINE)
    return rc == -6 and failure is not None and detected < failure.start()


def plan(target):
    return subprocess.check_output(['make', '-C', str(ROOT), '-f', 'tests/strictplumb_fixture.mk',
                                    '-Bn', 'FLAVOR=release', target], text=True).splitlines()


def recipe(target):
    return next(shlex.split(line) for line in reversed(plan(target))
                if line.startswith('g++ ') and '-o ' + target in line)


def run(args, log, timeout=600):
    with log.open('w') as f:
        f.write(shlex.join(args) + '\n'); f.flush()
        return subprocess.run(args, cwd=ROOT, env={**os.environ, 'LC_ALL': 'C'}, stdout=f,
                              stderr=subprocess.STDOUT, timeout=timeout).returncode


def cell(name, a):
    defines, sources, fixture, witnesses = CASES[name]
    dest = a.output / ('negative-control-' + name); dest.mkdir(parents=True, exist_ok=True)
    replacements, commands = {}, []
    for src in sources:
        original = BASE + '/' + src[:-3] + '.o'; cmd = recipe(original)
        target = dest / (Path(src).stem + '.o'); cmd[cmd.index('-o') + 1] = str(target)
        for define in defines: cmd.insert(1, '-D' + define)
        cmd = ['taskset', '-c', a.build_cores, *cmd]; commands.append(cmd)
        assert run(cmd, dest / (Path(src).stem + '-build.log')) == 0, ('build', name, src)
        replacements[original] = str(target)
    if fixture == 'atomic-unit':
        # atomic-unit links its own fixture object plus a private pass_requests object.
        link = recipe(BASE + '/atomic-unit')
    else:
        link = recipe(BASE + '/unit')
    link = [replacements.get(x, x) for x in link]
    binary = dest / fixture; link[link.index('-o') + 1] = str(binary)
    commands.append(link)
    assert run(['taskset', '-c', a.build_cores, *link], dest / 'link.log') == 0, ('link', name)
    # These mutants compile this tree with test-only defines; none changes an
    # assertion condition. Generate and retain a map beside each freshly linked ELF.
    assert_map = binary.with_name(binary.name + '.asserts.tsv')
    command = ['taskset', '-c', a.build_cores, sys.executable, str(ROOT / 'tools/assert_map.py'),
               '--root', str(ROOT), '--output', str(assert_map)]
    commands.append(command)
    assert run(command, dest / 'assert-map.log') == 0, ('assert map', name)
    with assert_map.open() as f:
        sites = list(csv.DictReader(f, delimiter='\t'))
    rows = []
    for row, args, kind, expected in witnesses:
        site = assertion_site(sites, expected.condition) if kind == 'abort' else None
        assertion = (f"tomokv:{site['id_decimal']}: site: Assertion `see tomokv.asserts' failed."
                     if site else None)
        diagnostic = expected.diagnostic if kind == 'abort' else expected
        command = ['taskset', '-c', a.cores, 'stdbuf', '-oL', str(binary), row, *args]
        log = dest / (row + '.witness.log')
        try:
            rc = run(command, log, 120)
        except subprocess.TimeoutExpired:
            rc = 124
        text = log.read_text()
        ok = witness_ok(rc, text, row, diagnostic, assertion)
        rows.append(dict(control=name, kind='negative-control', defines=defines, witness=row,
                         expected_failure=assertion or expected, diagnostic=diagnostic,
                         assertion_site=site, failure_kind=kind, returncode=rc,
                         status='PASS' if ok else 'FAIL', log=str(log), command=command))
        print(name, row, rows[-1]['status'], rc, flush=True)
    result = dict(control=name, defines=defines, sources=sources, recipes=commands,
                  binary=str(binary), sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
                  assertion_map=str(assert_map),
                  witnesses=rows)
    (dest / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='0-7'); p.add_argument('--build-cores', default='0-111')
    p.add_argument('--control', choices=CASES, action='append'); p.add_argument('--jobs', type=int, default=4)
    a = p.parse_args(); a.output = a.output.resolve(); a.output.mkdir(parents=True, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        results = list(pool.map(lambda name: cell(name, a), a.control or CASES))
    (a.output / 'result.json').write_text(json.dumps(results, indent=2) + '\n')
    return int(any(w['status'] != 'PASS' for r in results for w in r['witnesses']))


if __name__ == '__main__':
    raise SystemExit(main())
