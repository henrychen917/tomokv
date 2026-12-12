#!/usr/bin/env python3
"""Real Lua hook liveness, paired with an armed, bounded old-predicate negative-control."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
ARMED = 'ARMED rl12pub busy timeout: older Issued slot and buffered kill'


def build(source, commands, out, cores):
    # Use the same definitions and every object from this source snapshot. Only
    # replace the fixture TU; this is not a mixed-definition negative-control.
    fixture = (source/'tests/scriptbusy_unit.cc').read_text()
    anchor = '        running->spec->handler(server.shard(0), *running);'
    assert fixture.count(anchor) == 1
    fixture = fixture.replace(anchor, '''        if (behind) {
            check(killer.rob().at(killer.rob().flush_id()).state.load(std::memory_order_acquire) == OpState::Issued,
                  "timeout witness must have an unfinished older slot");
            check(killer.rpos() < killer.rlen(), "timeout witness must have buffered input");
            std::fprintf(stderr, "''' + ARMED + '''\\n");
        }
''' + anchor)
    fixture += '''
template tomo::IoLoop::DispatchResult tomo::IoLoop::parse_and_dispatch<false, 0, false>(tomo::Client*);
template tomo::IoLoop::DispatchResult tomo::IoLoop::parse_and_dispatch<true, 0, false>(tomo::Client*);
'''
    driver = out/'driver.cc'; driver.write_text(fixture)
    command = [arg for arg in commands[-1]
               if arg != 'build/strictorder-release/tests/core_concurrency_unit.o']
    binary = out/'scriptbusy-unit'
    command[command.index('-o') + 1] = str(binary)
    command += [str(driver), *['-Wl,--wrap=' + symbol for symbol in
        ('send', 'sendmsg', 'recv', 'epoll_wait', 'epoll_ctl', 'io_uring_submit',
         'io_uring_submit_and_get_events')]]
    with (out/'build.log').open('w') as log:
        subprocess.run(['taskset', '-c', cores, *command], cwd=source,
                       stdout=log, stderr=subprocess.STDOUT, check=True)
    (out/'build.json').write_text(json.dumps(dict(source=str(source), argv=command,
        driver_sha256=hashlib.sha256(driver.read_bytes()).hexdigest(),
        sha256=hashlib.sha256(binary.read_bytes()).hexdigest()), indent=2)+'\n')
    return binary


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', required=True)
    p.add_argument('--cores', default='0-7')
    p.add_argument('--build-cores', default='0-111')
    a = p.parse_args(); out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    # The preceding control builder owns and verifies this frozen image.
    control = ROOT/'build/rl12pub/negative-control-kill-release'
    receipt = json.loads((control/'build.json').read_text())
    assert hashlib.sha256(Path(receipt['binary']).read_bytes()).hexdigest() == receipt['sha256']
    candidate = ROOT/'build/split-units'
    subprocess.run(['make', '-C', str(candidate), 'TOMO_SPLIT_BUILD=1', 'TOMO_SPLIT_TREE=1',
                    'BUILD_ROOT=build', '-q', 'build/strictorder-unit'], check=True)
    rows = []
    for kind, source in [('candidate', candidate), ('negative-control', control/'source')]:
        trial = out/kind; trial.mkdir(exist_ok=True)
        binary = build(source, receipt['commands'], trial, a.build_cores)
        for mode in ('1s', 'read-local', 'reorder', 'combined', '2s'):
            for script in ('eval', 'function'):
                logfile = trial/(mode+'-'+script+'.log')
                with logfile.open('w') as log:
                    rc = subprocess.run(['taskset', '-c', a.cores, str(binary), mode, script, 'behind'],
                        stdout=log, stderr=subprocess.STDOUT,
                        env={**os.environ, 'LC_ALL':'C'}, timeout=8).returncode
                detail = logfile.read_text()
                ok = detail.splitlines().count(ARMED) == 1 and (
                    rc == -signal.SIGALRM if kind == 'negative-control' else
                    rc == 0 and 'PASS scriptbusy:' in detail)
                row = dict(kind=kind, mode=mode, script=script, returncode=rc,
                           status='PASS' if ok else 'FAIL', log=str(logfile), binary=str(binary))
                rows.append(row); print(json.dumps(row), flush=True)
                (out/'result.json').write_text(json.dumps(rows, indent=2)+'\n')
    return int(any(row['status'] != 'PASS' for row in rows))


if __name__ == '__main__': raise SystemExit(main())
